#include "ota_service.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "sdkconfig.h"

namespace ota_service {
namespace {

constexpr const char* kTag = "OtaService";
constexpr size_t kMaxVersionLength = 32;  // esp_app_desc_t::version
constexpr int kHttpTimeoutMs = 30000;
// GitHub release downloads redirect to a signed URL several hundred bytes long.
constexpr int kHttpBufferSize = 2048;
// The version check only does HTTPS, so its stack can live in PSRAM like the other network
// workers. The install writes flash, and a task whose stack is in PSRAM must not (the cache,
// and PSRAM with it, is off during a flash write), so it gets an internal stack; the TLS
// handshake needs a deep one.
constexpr uint32_t kCheckStackBytes = 8192;
constexpr uint32_t kInstallStackBytes = 8192;
constexpr int kProgressStepPercent = 10;
// Standalone: confirm a fresh image on the first Wi-Fi connection, or after this long up.
constexpr uint64_t kConfirmFallbackUs = 5ULL * 60 * 1000 * 1000;
constexpr TickType_t kRestartDelay = pdMS_TO_TICKS(3000);

// This project's partition table (partitions.csv): the only layout OTA may write to.
constexpr uint32_t kOta0Address = 0x20000;
constexpr uint32_t kOta1Address = 0x810000;
constexpr uint32_t kOtaSlotSize = 0x7F0000;

enum class Job : uint8_t {
    kCheck,
    kUpdate,
};

std::mutex s_mutex;
bool s_initialized = false;
Snapshot s_snapshot = {};
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
bool s_worker_running = false;
esp_timer_handle_t s_confirm_timer = nullptr;

void Notify()
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    Event event = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_event_handler;
        context = s_event_context;
        event.snapshot = s_snapshot;
    }
    if (handler != nullptr) {
        handler(event, context);
    }
}

void SetState(State state, const std::string& error_message = {})
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.state = state;
        s_snapshot.error_message = error_message;
    }
    Notify();
}

bool IsOurSlot(const esp_partition_t* partition)
{
    if (partition == nullptr || partition->type != ESP_PARTITION_TYPE_APP ||
        partition->size != kOtaSlotSize) {
        return false;
    }
    return (partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_0 &&
            partition->address == kOta0Address) ||
           (partition->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 &&
            partition->address == kOta1Address);
}

InstallMode DetectInstallMode()
{
    // bmorcelli/Launcher keeps itself in an app partition of subtype "test".
    if (esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST,
                                 nullptr) != nullptr) {
        return InstallMode::kLauncher;
    }
    const esp_partition_t* running = esp_ota_get_running_partition();
    const esp_partition_t* next = esp_ota_get_next_update_partition(nullptr);
    if (IsOurSlot(running) && IsOurSlot(next) && running != next) {
        return InstallMode::kStandalone;
    }
    return InstallMode::kUnsupported;
}

std::string UrlFor(const char* asset)
{
    std::string base = CONFIG_FOLLOWUP_OTA_URL_BASE;
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    return base + "/" + asset;
}

std::string Trim(const std::string& text)
{
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

struct ParsedVersion {
    bool ok = false;
    long parts[3] = {0, 0, 0};
    bool prerelease = false;
};

ParsedVersion ParseVersion(const std::string& text)
{
    ParsedVersion parsed = {};
    const char* cursor = text.c_str();
    if (*cursor == 'v' || *cursor == 'V') {
        ++cursor;
    }
    for (int index = 0; index < 3; ++index) {
        if (!std::isdigit(static_cast<unsigned char>(*cursor))) {
            return parsed;
        }
        char* end = nullptr;
        parsed.parts[index] = std::strtol(cursor, &end, 10);
        cursor = end;
        if (index < 2) {
            if (*cursor != '.') {
                return parsed;
            }
            ++cursor;
        }
    }
    if (*cursor != '\0' && *cursor != '-' && *cursor != '+') {
        return parsed;
    }
    parsed.prerelease = *cursor == '-';
    parsed.ok = true;
    return parsed;
}

esp_err_t VersionHttpEventHandler(esp_http_client_event_t* event)
{
    auto* body = static_cast<std::string*>(event->user_data);
    if (body == nullptr) {
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_REDIRECT) {
        body->clear();
    } else if (event->event_id == HTTP_EVENT_ON_DATA && event->data != nullptr &&
               event->data_len > 0 && esp_http_client_get_status_code(event->client) == 200) {
        const size_t room = 64 - std::min(body->size(), static_cast<size_t>(64));
        body->append(static_cast<const char*>(event->data),
                     std::min(room, static_cast<size_t>(event->data_len)));
    }
    return ESP_OK;
}

void RunCheck()
{
    SetState(State::kChecking);

    const std::string url = UrlFor(CONFIG_FOLLOWUP_OTA_VERSION_ASSET);
    std::string body;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.method = HTTP_METHOD_GET;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = kHttpBufferSize;
    config.buffer_size_tx = kHttpBufferSize;
    config.event_handler = &VersionHttpEventHandler;
    config.user_data = &body;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        SetState(State::kFailed, "HTTP client init failed");
        return;
    }
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    const std::string available = Trim(body);
    if (err != ESP_OK || status != 200 || available.empty() ||
        available.size() >= kMaxVersionLength || !ParseVersion(available).ok) {
        ESP_LOGW(kTag, "Version check failed: err=%s http=%d url=%s", esp_err_to_name(err),
                 status, url.c_str());
        SetState(State::kFailed, status == 404 ? "No release published" : "Version check failed");
        return;
    }

    std::string running;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.available_version = available;
        running = s_snapshot.running_version;
    }
    const bool update_available = CompareVersions(available, running) > 0;
    ESP_LOGI(kTag, "Version check: running=%s available=%s update=%d", running.c_str(),
             available.c_str(), update_available ? 1 : 0);
    SetState(update_available ? State::kUpdateAvailable : State::kUpToDate);
}

void ReportProgress(int percent)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.progress_percent = percent;
    }
    Notify();
}

void RunUpdate()
{
    std::string advertised;
    std::string running;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.progress_percent = 0;
        advertised = s_snapshot.available_version;
        running = s_snapshot.running_version;
    }
    // Checked again right before writing: under Launcher the next "update" partition could be
    // another firmware's slot.
    if (DetectInstallMode() != InstallMode::kStandalone) {
        SetState(State::kFailed, "Install from Launcher");
        return;
    }
    SetState(State::kDownloading);

    const std::string url = UrlFor(CONFIG_FOLLOWUP_OTA_IMAGE_ASSET);
    esp_http_client_config_t http_config = {};
    http_config.url = url.c_str();
    http_config.crt_bundle_attach = esp_crt_bundle_attach;
    http_config.timeout_ms = kHttpTimeoutMs;
    http_config.buffer_size = kHttpBufferSize;
    http_config.buffer_size_tx = kHttpBufferSize;
    http_config.keep_alive_enable = true;

    esp_https_ota_config_t ota_config = {};
    ota_config.http_config = &http_config;

    esp_https_ota_handle_t handle = nullptr;
    esp_err_t err = esp_https_ota_begin(&ota_config, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "OTA begin failed: %s url=%s", esp_err_to_name(err), url.c_str());
        SetState(State::kFailed, "Download failed");
        return;
    }

    // Nothing is written before the image header has been read and checked: same project, the
    // version the check announced (the "latest" release can move in between), and newer than
    // what runs.
    esp_app_desc_t new_desc = {};
    err = esp_https_ota_get_img_desc(handle, &new_desc);
    const esp_app_desc_t* running_desc = esp_app_get_description();
    const std::string new_version(new_desc.version,
                                  strnlen(new_desc.version, sizeof(new_desc.version)));
    if (err != ESP_OK ||
        strncmp(new_desc.project_name, running_desc->project_name,
                sizeof(new_desc.project_name)) != 0 ||
        new_version != advertised || CompareVersions(new_version, running) <= 0) {
        ESP_LOGE(kTag, "OTA image rejected: err=%s project=%.*s version=%s advertised=%s",
                 esp_err_to_name(err), static_cast<int>(sizeof(new_desc.project_name)),
                 new_desc.project_name, new_version.c_str(), advertised.c_str());
        esp_https_ota_abort(handle);
        SetState(State::kFailed, "Wrong firmware image");
        return;
    }
    ESP_LOGI(kTag, "Installing firmware %s", new_version.c_str());

    const int image_size = esp_https_ota_get_image_size(handle);
    int last_reported = 0;
    while (true) {
        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }
        if (image_size > 0) {
            const int percent = static_cast<int>(
                (static_cast<int64_t>(esp_https_ota_get_image_len_read(handle)) * 100) /
                image_size);
            if (percent - last_reported >= kProgressStepPercent) {
                last_reported = percent - (percent % kProgressStepPercent);
                ReportProgress(last_reported);
            }
        }
    }

    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(handle)) {
        ESP_LOGE(kTag, "OTA download failed: %s", esp_err_to_name(err));
        esp_https_ota_abort(handle);
        SetState(State::kFailed, "Download failed");
        return;
    }

    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "OTA finish failed: %s", esp_err_to_name(err));
        SetState(State::kFailed, err == ESP_ERR_OTA_VALIDATE_FAILED ? "Image validation failed"
                                                                     : "Install failed");
        return;
    }

    ReportProgress(100);
    ESP_LOGI(kTag, "OTA installed; restarting");
    SetState(State::kInstalled);
    vTaskDelay(kRestartDelay);
    esp_restart();
}

void FinishWorker()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_worker_running = false;
}

void CheckTask(void*)
{
    RunCheck();
    FinishWorker();
    vTaskDeleteWithCaps(nullptr);
}

void InstallTask(void*)
{
    RunUpdate();
    FinishWorker();
    vTaskDelete(nullptr);
}

bool StartWorker(Job job)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_initialized || s_worker_running) {
            return false;
        }
        if (job == Job::kUpdate && (s_snapshot.state != State::kUpdateAvailable ||
                                    s_snapshot.install_mode != InstallMode::kStandalone)) {
            return false;
        }
        s_worker_running = true;
    }

    BaseType_t created = pdFAIL;
    if (job == Job::kCheck) {
        created = xTaskCreatePinnedToCoreWithCaps(CheckTask, "ota_check", kCheckStackBytes,
                                                  nullptr, followup_task_config::kPriorityLocalAi,
                                                  nullptr, followup_task_config::kSystemCore,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    } else {
        created = xTaskCreatePinnedToCore(InstallTask, "ota_update", kInstallStackBytes, nullptr,
                                          followup_task_config::kPriorityLocalAi, nullptr,
                                          followup_task_config::kSystemCore);
    }
    if (created != pdPASS) {
        ESP_LOGE(kTag, "Failed to start the OTA %s worker (internal largest block %u)",
                 job == Job::kCheck ? "check" : "install",
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        FinishWorker();
        if (job == Job::kUpdate) {
            SetState(State::kFailed, "Not enough memory; restart and try again");
        }
        return false;
    }
    return true;
}

void ConfirmRunningImage(const char* reason)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_snapshot.pending_verify) {
            return;
        }
        s_snapshot.pending_verify = false;
    }
    if (s_confirm_timer != nullptr) {
        (void)esp_timer_stop(s_confirm_timer);
    }
    const esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGI(kTag, "Confirmed the running firmware (%s): %s", reason, esp_err_to_name(err));
}

void ConfirmTimerCallback(void*)
{
    ConfirmRunningImage("five minutes up");
}

}  // namespace

esp_err_t Init()
{
    bool confirm_now = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_initialized) {
            return ESP_OK;
        }

        const esp_app_desc_t* desc = esp_app_get_description();
        s_snapshot.running_version = desc->version;
        s_snapshot.install_mode = DetectInstallMode();

        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
        s_snapshot.pending_verify = running != nullptr &&
                                    esp_ota_get_state_partition(running, &ota_state) == ESP_OK &&
                                    ota_state == ESP_OTA_IMG_PENDING_VERIFY;

        if (s_snapshot.pending_verify) {
            if (s_snapshot.install_mode == InstallMode::kStandalone) {
                esp_timer_create_args_t timer_args = {};
                timer_args.callback = &ConfirmTimerCallback;
                timer_args.name = "ota_confirm";
                if (esp_timer_create(&timer_args, &s_confirm_timer) == ESP_OK) {
                    (void)esp_timer_start_once(s_confirm_timer, kConfirmFallbackUs);
                } else {
                    confirm_now = true;
                }
            } else {
                // Under Launcher nothing here installed the image; keep confirming at boot.
                confirm_now = true;
            }
        }

        s_initialized = true;
        ESP_LOGI(kTag, "Running firmware %s (%s, %s) pending_verify=%d", desc->version,
                 running != nullptr ? running->label : "?",
                 InstallModeName(s_snapshot.install_mode), s_snapshot.pending_verify ? 1 : 0);
    }
    if (confirm_now) {
        ConfirmRunningImage("boot");
    }
    return ESP_OK;
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

Snapshot GetSnapshot()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot;
}

bool IsBusy()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_worker_running;
}

InstallMode GetInstallMode()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot.install_mode;
}

void SetNetworkConnected(bool connected)
{
    if (connected) {
        ConfirmRunningImage("Wi-Fi connected");
    }
}

bool CheckForUpdate()
{
    return StartWorker(Job::kCheck);
}

bool StartUpdate()
{
    return StartWorker(Job::kUpdate);
}

int CompareVersions(const std::string& a, const std::string& b)
{
    const ParsedVersion left = ParseVersion(a);
    const ParsedVersion right = ParseVersion(b);
    if (!left.ok || !right.ok) {
        return (left.ok ? 1 : 0) - (right.ok ? 1 : 0);
    }
    for (int index = 0; index < 3; ++index) {
        if (left.parts[index] != right.parts[index]) {
            return left.parts[index] > right.parts[index] ? 1 : -1;
        }
    }
    if (left.prerelease != right.prerelease) {
        return left.prerelease ? -1 : 1;
    }
    return 0;
}

const char* StateName(State state)
{
    switch (state) {
        case State::kIdle:
            return "idle";
        case State::kChecking:
            return "checking";
        case State::kUpToDate:
            return "up_to_date";
        case State::kUpdateAvailable:
            return "update_available";
        case State::kDownloading:
            return "downloading";
        case State::kInstalled:
            return "installed";
        case State::kFailed:
            return "failed";
    }
    return "unknown";
}

const char* InstallModeName(InstallMode mode)
{
    switch (mode) {
        case InstallMode::kStandalone:
            return "standalone";
        case InstallMode::kLauncher:
            return "launcher";
        case InstallMode::kUnsupported:
            return "unsupported";
    }
    return "unknown";
}

}  // namespace ota_service
