#include "deep_sleep_runtime.h"

#include <atomic>
#include <cstdint>

#include "button_service.h"
#include "device_sleep_runtime.h"
#include "device_sleep_service.h"
#include "display_service.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "imu_service.h"
#include "lock_screen_runtime.h"
#include "note_service.h"
#include "overlay_runtime.h"
#include "sdkconfig.h"
#include "storage_service.h"
#include "summary_service.h"
#include "transcription_service.h"
#include "ui_refresh_runtime.h"
#include "waveshare_board.h"
#include "waveshare_board_config.h"

namespace deep_sleep_runtime {
namespace {

constexpr const char* kTag = "DeepSleep";
constexpr TickType_t kPollInterval = pdMS_TO_TICKS(250);
// The display must stay idle this long before the panel is put to sleep: the UI refresh task
// hands a batch to the display task in a few ms, so a quiet window covers the hand-over.
constexpr int64_t kQuietWindowUs = 600 * 1000;
constexpr int64_t kReleaseWaitUs = 5 * 1000 * 1000;
constexpr uint32_t kTaskStackBytes = 4096;

#if CONFIG_FOLLOWUP_DEEP_SLEEP_ON_LOCK
constexpr bool kSleepOnLock = true;
#else
constexpr bool kSleepOnLock = false;
#endif
constexpr int64_t kIdleTimeoutUs =
    static_cast<int64_t>(CONFIG_FOLLOWUP_DEEP_SLEEP_IDLE_MINUTES) * 60LL * 1000LL * 1000LL;

TaskHandle_t s_task = nullptr;
std::atomic<int64_t> s_last_activity_us{0};

// Survives deep sleep and core resets (USB console open, watchdog), not power loss: shows on the
// next boot how long the last sleep lasted and what ended it.
constexpr uint32_t kRecordMagic = 0x534C5052;  // 'SLPR'
struct SleepRecord {
    uint32_t magic;
    uint32_t sleeps;
    uint32_t short_sleeps;  // woke within 30 s
    uint64_t entered_rtc_us;
    uint32_t last_slept_s;
    int32_t last_cause;
};
RTC_NOINIT_ATTR SleepRecord s_record;

void ReportLastSleep()
{
    if (s_record.magic != kRecordMagic) {
        s_record = {};
        s_record.magic = kRecordMagic;
    }
    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    if (s_record.entered_rtc_us != 0) {
        const uint64_t now = esp_clk_rtc_time();
        s_record.last_slept_s =
            now > s_record.entered_rtc_us ? static_cast<uint32_t>((now - s_record.entered_rtc_us) / 1000000ULL) : 0;
        s_record.last_cause = static_cast<int32_t>(cause);
        if (s_record.last_slept_s < 30) {
            ++s_record.short_sleeps;
        }
        s_record.entered_rtc_us = 0;
    }
    ESP_LOGI(kTag, "Boot: reset=%d wake=%d ext1=0x%llx | sleeps=%lu short=%lu last_slept=%lus last_cause=%ld",
             static_cast<int>(esp_reset_reason()), static_cast<int>(cause),
             static_cast<unsigned long long>(esp_sleep_get_ext1_wakeup_status()),
             static_cast<unsigned long>(s_record.sleeps), static_cast<unsigned long>(s_record.short_sleeps),
             static_cast<unsigned long>(s_record.last_slept_s), static_cast<long>(s_record.last_cause));
}

// What keeps the board awake, or nullptr. FolloUp's own auto-sleep blockers plus the network
// work that runs with no user input: transcription, summaries and the Markdown note worker.
const char* CurrentBlocker()
{
    const device_sleep_service::BlockerReason reason = device_sleep_runtime::CurrentBlocker();
    if (reason != device_sleep_service::BlockerReason::kNone &&
        reason != device_sleep_service::BlockerReason::kDisplayRefresh) {
        return device_sleep_service::BlockerReasonName(reason);
    }
    if (storage_service::IsUsbModeActive()) {
        return "usb_storage";
    }
    if (note_service::IsBusy()) {
        return "note_worker";
    }
    if (transcription_service::GetSnapshot().request_in_flight) {
        return "transcription";
    }
    if (summary_service::GetSnapshot().request.in_flight) {
        return "summary";
    }
    return nullptr;
}

bool DisplayQuiet()
{
    return !ui_refresh_runtime::HasPending() && display_service::IsIdle();
}

bool BootKeyDown()
{
    return gpio_get_level(WAVESHARE_BUTTON_ACTION_PIN) == 0;
}

[[noreturn]] void EnterDeepSleep()
{
    ESP_LOGW(kTag, "Entering deep sleep; BOOT/PWR wakes the board");
    (void)button_service::Suspend();
    if (imu_service::IsInitialized()) {
        const esp_err_t imu_err = imu_service::PowerDown();
        if (imu_err != ESP_OK) {
            ESP_LOGW(kTag, "IMU power-down failed: %s", esp_err_to_name(imu_err));
        }
    }
    const esp_err_t panel_err = display_service::PrepareForDeepSleep();
    if (panel_err != ESP_OK) {
        ESP_LOGW(kTag, "Panel sleep failed: %s", esp_err_to_name(panel_err));
    }
    waveshare_board::PrepareForDeepSleep();

    // Wake on BOOT/PWR (GPIO0, active low). ext1 hands the pad to the RTC domain, where the
    // digital pull-up does not apply: keep the RTC peripherals powered and pull it up there
    // (freeink-sdk PowerManager::armWakeOnPins). A deep-sleep reset does not re-sample the
    // strapping pins, so waking with GPIO0 low never lands in the ROM downloader.
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_ext1_wakeup(1ULL << WAVESHARE_BUTTON_ACTION_PIN, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    rtc_gpio_pulldown_dis(WAVESHARE_BUTTON_ACTION_PIN);
    rtc_gpio_pullup_en(WAVESHARE_BUTTON_ACTION_PIN);

    ++s_record.sleeps;
    s_record.entered_rtc_us = esp_clk_rtc_time();

    esp_sleep_config_gpio_isolate();
    gpio_deep_sleep_hold_en();
    vTaskDelay(pdMS_TO_TICKS(20));
    esp_deep_sleep_start();
    while (true) {
    }
}

// Both paths end with the lock screen up; this waits for the render and for BOOT to be free.
void SleepWhenReady(int64_t& quiet_since_us, int64_t& release_wait_since_us)
{
    const int64_t now = esp_timer_get_time();
    if (!DisplayQuiet()) {
        quiet_since_us = 0;
        return;
    }
    if (quiet_since_us == 0) {
        quiet_since_us = now;
        return;
    }
    if (now - quiet_since_us < kQuietWindowUs) {
        return;
    }
    if (BootKeyDown()) {
        // A held key would wake the board at once (any-low wake).
        if (release_wait_since_us == 0) {
            release_wait_since_us = now;
        } else if (now - release_wait_since_us > kReleaseWaitUs) {
            ESP_LOGW(kTag, "BOOT still held; sleep postponed");
            release_wait_since_us = 0;
        }
        return;
    }
    EnterDeepSleep();
}

void DeepSleepTask(void*)
{
    int64_t quiet_since_us = 0;
    int64_t release_wait_since_us = 0;
    const char* logged_blocker = nullptr;
    while (true) {
        vTaskDelay(kPollInterval);
        const int64_t now = esp_timer_get_time();
        const bool locked = lock_screen_runtime::IsActive();

        if (!locked) {
            quiet_since_us = 0;
            release_wait_since_us = 0;
            logged_blocker = nullptr;
            if (kIdleTimeoutUs <= 0 || now - s_last_activity_us.load() < kIdleTimeoutUs) {
                continue;
            }
            const char* blocker = CurrentBlocker();
            if (blocker != nullptr) {
                continue;
            }
            ESP_LOGI(kTag, "%d min without a button press: locking to sleep",
                     CONFIG_FOLLOWUP_DEEP_SLEEP_IDLE_MINUTES);
            s_last_activity_us.store(now);  // retry later if showing the lock screen fails
            (void)overlay_runtime::DismissSelectModal();
            (void)overlay_runtime::DismissKeyboard();
            (void)overlay_runtime::ClearToast();
            (void)lock_screen_runtime::SetSleepHint(true);
            // A sleeping display drops screen changes; draw the lock screen once on wake.
            (void)display_service::ResumeWithoutRefresh();
            const esp_err_t err = lock_screen_runtime::Show();
            if (err != ESP_OK) {
                ESP_LOGW(kTag, "Lock screen for sleep failed: %s", esp_err_to_name(err));
            }
            continue;
        }

        if (!kSleepOnLock && now - s_last_activity_us.load() < kIdleTimeoutUs) {
            continue;
        }

        const char* blocker = CurrentBlocker();
        if (blocker != nullptr) {
            if (blocker != logged_blocker) {
                ESP_LOGI(kTag, "Locked; sleep waits for: %s", blocker);
                logged_blocker = blocker;
            }
            quiet_since_us = 0;
            continue;
        }
        if (logged_blocker != nullptr) {
            ESP_LOGI(kTag, "Locked and idle now; going to sleep");
            logged_blocker = nullptr;
        }
        if (!lock_screen_runtime::IsSleepHintVisible()) {
            (void)lock_screen_runtime::SetSleepHint(true);
            quiet_since_us = 0;
            continue;
        }
        SleepWhenReady(quiet_since_us, release_wait_since_us);
    }
}

}  // namespace

esp_err_t Start()
{
    if (s_task != nullptr) {
        return ESP_OK;
    }
    s_last_activity_us.store(esp_timer_get_time());
    ReportLastSleep();

    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) {
        ESP_LOGI(kTag, "Woke from deep sleep by BOOT/PWR");
        // The waking press must not also lock or record once the buttons come up.
        if (BootKeyDown()) {
            device_sleep_runtime::ArmPowerButtonWakeGesture("deep-sleep wake");
        }
    }

    // Internal-RAM stack: esp_deep_sleep_start() runs from this task.
    if (xTaskCreatePinnedToCore(DeepSleepTask, "deep_sleep", kTaskStackBytes, nullptr,
                                followup_task_config::kPriorityAppSleep, &s_task,
                                followup_task_config::kAppCore) != pdPASS) {
        s_task = nullptr;
        ESP_LOGW(kTag, "Could not start the deep-sleep task");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(kTag, "Deep sleep: on lock=%d, after %d min idle", kSleepOnLock ? 1 : 0,
             CONFIG_FOLLOWUP_DEEP_SLEEP_IDLE_MINUTES);
    return ESP_OK;
}

void NotifyActivity()
{
    s_last_activity_us.store(esp_timer_get_time());
}

void PrepareLock()
{
    (void)lock_screen_runtime::SetSleepHint(kSleepOnLock && CurrentBlocker() == nullptr);
}

}  // namespace deep_sleep_runtime
