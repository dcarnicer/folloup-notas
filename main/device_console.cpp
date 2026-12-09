#include "device_console.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include "button_service.h"
#include "device_sleep_runtime.h"
#include "display_service.h"
#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hal/usb_serial_jtag_ll.h"
#include "local_ai_service.h"
#include "note_service.h"
#include "recording_service.h"
#include "recording_archive_service.h"
#include "storage_service.h"
#include "ota_prompt_runtime.h"
#include "ota_service.h"
#include "esp_ota_ops.h"
#include "wifi_service.h"

namespace device_console {
namespace {
int Status(int, char**)
{
    const auto wifi = wifi_service::GetUiState();
    const auto sd = storage_service::GetSnapshot();
    const auto ai = local_ai_service::GetSnapshot();
    storage_service::StorageStats stats;
    storage_service::GetStorageStats(&stats);
    printf("uptime=%llds heap=%u min_heap=%u reset=%d\n",
           esp_timer_get_time() / 1000000, static_cast<unsigned>(esp_get_free_heap_size()),
           static_cast<unsigned>(esp_get_minimum_free_heap_size()), esp_reset_reason());
    printf("internal_free=%u internal_largest=%u psram_free=%u\n",
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
           static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
    printf("epoch=%lld\n", static_cast<long long>(std::time(nullptr)));
    printf("wifi=%d ssid=%s ip=%s ap=%s\n", wifi.connected, wifi.ssid.c_str(),
           wifi.ip_address.c_str(), wifi.ap_ssid.c_str());
    printf("sd_inserted=%d sd_mounted=%d total=%llu free=%llu error=%s\n",
           sd.inserted, sd.mounted, stats.total_bytes, stats.free_bytes,
           esp_err_to_name(sd.last_error));
    printf("transcription=%d llm=%d ai_status=%s ai_error=%s\n",
           ai.runtime.transcription_ready, ai.runtime.text_ready,
           ai.runtime.last_status_message.c_str(), ai.runtime.last_error_message.c_str());
    return 0;
}
int Format(int argc, char** argv)
{
    if (argc != 2 || std::strcmp(argv[1], "ERASE") != 0) {
        puts("Use sd-format ERASE to erase and format the microSD card as FAT32.");
        return 1;
    }
    const auto err = storage_service::RequestFormatSdCard();
    printf("SD format queued: %s\n", esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}
int Join(int argc, char** argv)
{
    if (argc < 2 || argc > 3) {
        puts("Usage: wifi-join \"SSID\" [\"password\"]");
        return 1;
    }
    const bool queued = wifi_service::ConnectToNetwork(argv[1], argc == 3 ? argv[2] : "", true);
    puts(queued ? "Wi-Fi connection queued; the network is added to the saved list once it connects"
                : "Could not queue Wi-Fi connection");
    return queued ? 0 : 1;
}
int Ota(int argc, char** argv)
{
    const std::string sub = argc >= 2 ? argv[1] : "status";
    if (sub == "check") {
        ota_prompt_runtime::RequestCheckFromUser();
        for (int i = 0; i < 80 && ota_service::IsBusy(); ++i) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    } else if (sub == "install") {
        const ota_service::Snapshot snapshot = ota_service::GetSnapshot();
        if (snapshot.install_mode != ota_service::InstallMode::kStandalone) {
            printf("Refused: %s install; update from Launcher or over USB\n",
                   ota_service::InstallModeName(snapshot.install_mode));
            return 1;
        }
        if (snapshot.state != ota_service::State::kUpdateAvailable) {
            puts("No newer release known; run `ota check` first");
            return 1;
        }
        ota_prompt_runtime::StartInstall();
        puts("Install started; the board restarts when it is done");
        return 0;
    } else if (sub != "status") {
        puts("Usage: ota [status|check|install]");
        return 1;
    }
    const ota_service::Snapshot snapshot = ota_service::GetSnapshot();
    const esp_partition_t* running = esp_ota_get_running_partition();
    printf("version=%s mode=%s partition=%s state=%s available=%s pending_verify=%d error=%s "
           "internal_largest=%u\n",
           snapshot.running_version.c_str(), ota_service::InstallModeName(snapshot.install_mode),
           running != nullptr ? running->label : "?", ota_service::StateName(snapshot.state),
           snapshot.available_version.empty() ? "-" : snapshot.available_version.c_str(),
           snapshot.pending_verify ? 1 : 0,
           snapshot.error_message.empty() ? "-" : snapshot.error_message.c_str(),
           static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
    return 0;
}
int ListNetworks(int, char**)
{
    const auto saved = wifi_service::GetSavedNetworks();
    const auto ui = wifi_service::GetUiState();
    if (saved.empty()) {
        puts("No saved Wi-Fi networks");
        return 0;
    }
    printf("Saved Wi-Fi networks (%u, most recently used first):\n",
           static_cast<unsigned>(saved.size()));
    for (const auto& ssid : saved) {
        printf("  %s%s\n", ssid.c_str(), ui.connected && ui.ssid == ssid ? "  (connected)" : "");
    }
    return 0;
}
int ForgetNetwork(int argc, char** argv)
{
    if (argc != 2) {
        puts("Usage: wifi-forget \"SSID\"");
        return 1;
    }
    const bool forgotten = wifi_service::ForgetNetwork(argv[1]);
    puts(forgotten ? "Forgotten" : "Not a saved network");
    return forgotten ? 0 : 1;
}
// Prints the panel framebuffer as "SS <offset> <base64>" lines (48 bytes each) between
// SCREENSHOT_START and SCREENSHOT_END, so log lines from other tasks that land in between
// can be told apart. scripts/folloup_serial.py turns it into a PNG.
int Screenshot(int, char**)
{
    const size_t size = display_service::RawFramebufferSize();
    auto* buffer = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
    if (buffer == nullptr) {
        puts("SCREENSHOT_ERR no memory");
        return 1;
    }
    const esp_err_t err = display_service::CopyRawFramebuffer(buffer, size);
    if (err != ESP_OK) {
        heap_caps_free(buffer);
        printf("SCREENSHOT_ERR %s\n", esp_err_to_name(err));
        return 1;
    }
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    constexpr size_t kChunk = 48;
    printf("SCREENSHOT_START:%dx%d:%u\n", 800, 480, static_cast<unsigned>(size));
    char line[96];
    for (size_t offset = 0; offset < size; offset += kChunk) {
        const size_t count = size - offset < kChunk ? size - offset : kChunk;
        size_t out = 0;
        for (size_t i = 0; i < count; i += 3) {
            const uint32_t b0 = buffer[offset + i];
            const uint32_t b1 = i + 1 < count ? buffer[offset + i + 1] : 0;
            const uint32_t b2 = i + 2 < count ? buffer[offset + i + 2] : 0;
            const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
            line[out++] = kAlphabet[(triple >> 18) & 0x3F];
            line[out++] = kAlphabet[(triple >> 12) & 0x3F];
            line[out++] = i + 1 < count ? kAlphabet[(triple >> 6) & 0x3F] : '=';
            line[out++] = i + 2 < count ? kAlphabet[triple & 0x3F] : '=';
        }
        line[out] = '\0';
        printf("SS %u %s\n", static_cast<unsigned>(offset), line);
    }
    puts("SCREENSHOT_END");
    heap_caps_free(buffer);
    return 0;
}
#if CONFIG_FOLLOWUP_SERIAL_TEST_HOOKS
int Key(int argc, char** argv)
{
    if (argc < 2 || argc > 4) {
        puts("Usage: key boot|fn|up|down [click|double|long [ms]]");
        return 1;
    }
    button_service::ButtonId button;
    if (std::strcmp(argv[1], "boot") == 0 || std::strcmp(argv[1], "action") == 0) {
        button = button_service::ButtonId::kAction;
    } else if (std::strcmp(argv[1], "fn") == 0 || std::strcmp(argv[1], "ok") == 0) {
        button = button_service::ButtonId::kFunction;
    } else if (std::strcmp(argv[1], "up") == 0) {
        button = button_service::ButtonId::kUp;
    } else if (std::strcmp(argv[1], "down") == 0) {
        button = button_service::ButtonId::kDown;
    } else {
        puts("KEY_ERR unknown button");
        return 1;
    }
    button_service::Gesture gesture = button_service::Gesture::kClick;
    if (argc >= 3) {
        if (std::strcmp(argv[2], "double") == 0) {
            gesture = button_service::Gesture::kDoubleClick;
        } else if (std::strcmp(argv[2], "long") == 0) {
            gesture = button_service::Gesture::kLongPress;
        } else if (std::strcmp(argv[2], "click") != 0) {
            puts("KEY_ERR unknown gesture");
            return 1;
        }
    }
    const uint32_t hold_ms = argc == 4 ? static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10)) : 0;
    const esp_err_t err = button_service::InjectGesture(button, gesture, hold_ms);
    printf(err == ESP_OK ? "KEY_OK\n" : "KEY_ERR %s\n", esp_err_to_name(err));
    return err == ESP_OK ? 0 : 1;
}
int Awake(int argc, char** argv)
{
    if (argc == 2 && (std::strcmp(argv[1], "on") == 0 || std::strcmp(argv[1], "off") == 0)) {
        device_sleep_runtime::SetTestHold(std::strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        puts("Usage: awake [on|off]");
        return 1;
    }
    printf("AWAKE %s\n", device_sleep_runtime::IsTestHold() ? "on" : "off");
    return 0;
}
#endif
int Check(int, char**)
{
    puts(local_ai_service::BeginAuthentication() ? "Server check queued" : "Check Wi-Fi/settings, or wait for the current check");
    return 0;
}
int AiTest(int, char**)
{
    const auto result = local_ai_service::GenerateText("Reply with exactly: Local AI is working.");
    printf("LLM test: success=%d http=%d text=%s error=%s\n", result.success,
           result.http_status, result.text.c_str(), result.error_message.c_str());
    return result.success ? 0 : 1;
}
int Capture(int, char**)
{
    if (recording_service::GetUiState().recording || recording_service::GetUiState().armed) {
        puts("A recording is already in progress.");
        return 1;
    }
    puts("Recording a five-second microphone test now.");
    const auto err = recording_service::RecordDebugClipToWav("/sdcard/microphone-test.wav", 0, 5000);
    if (err != ESP_OK) {
        printf("Capture failed: %s\n", esp_err_to_name(err));
        return 1;
    }
    const auto clip = recording_service::GetRecordedClip();
    if (!clip) return 1;
    const auto saved = recording_archive_service::SaveClip(*clip);
    const auto result = local_ai_service::Transcribe(*clip);
    if (result.success && saved.clip_saved)
        recording_archive_service::SaveTranscript(saved.recording_id, result.transcript);
    printf("Microphone test: saved=%d transcription=%d http=%d text=%s error=%s\n",
           saved.clip_saved, result.success, result.http_status, result.transcript.c_str(),
           result.error_message.c_str());
    recording_service::DiscardClip();
    return result.success ? 0 : 1;
}
int Notes(int argc, char** argv)
{
    const bool all = argc == 2 && std::strcmp(argv[1], "todas") == 0;
    if (argc > 2 || (argc == 2 && !all)) {
        puts("Usage: notas [todas]  (pending/unprocessed notes, or regenerate every note)");
        return 1;
    }
    const int queued = note_service::EnqueuePending(all);
    const auto status = note_service::GetStatus();
    printf("Queued %d note(s). Written=%d unprocessed=%d failed=%d last=%s error=%s\n", queued,
           status.written, status.unprocessed, status.failed, status.last_note_path.c_str(),
           status.last_error.c_str());
    return 0;
}
int Log(int argc, char** argv)
{
    if (argc != 3 || std::strlen(argv[2]) != 1 || argv[2][0] < '0' || argv[2][0] > '5') {
        puts("Usage: log TAG LEVEL (0=none, 1=error, 2=warn, 3=info, 4=debug, 5=verbose)");
        return 1;
    }
    esp_log_level_set(argv[1], static_cast<esp_log_level_t>(argv[2][0] - '0'));
    return 0;
}
}  // namespace

esp_err_t Init()
{
    esp_console_repl_t* repl = nullptr;
    esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    config.prompt = "folloup> ";
    config.max_cmdline_length = 256;
    config.task_stack_size = 16384;
    // A software reset keeps the USB Serial/JTAG peripheral's interrupt enables. Arduino's HWCDC
    // (used by bmorcelli/Launcher, which may have run just before this app) enables more of them than
    // ESP-IDF's handler clears, bus reset among them: with USB plugged in, that interrupt then fires
    // forever and the interrupt watchdog resets the board in a loop. Start from a clean state.
    usb_serial_jtag_ll_disable_intr_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
    usb_serial_jtag_ll_clr_intsts_mask(USB_SERIAL_JTAG_LL_INTR_MASK);
    const esp_console_dev_usb_serial_jtag_config_t hardware = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    esp_err_t err = esp_console_new_repl_usb_serial_jtag(&hardware, &config, &repl);
    if (err != ESP_OK) return err;
    esp_console_register_help_command();
    struct Command { const char* name; const char* help; int (*run)(int, char**); };
    const Command commands[] = {
        {"status", "Show Wi-Fi, SD card, local AI and heap status", Status},
        {"sd-format", "Erase the microSD card: sd-format ERASE", Format},
        {"wifi-join", "Connect to and save a Wi-Fi network (up to 5): wifi-join SSID [password]", Join},
        {"wifi-list", "List the saved Wi-Fi networks", ListNetworks},
        {"wifi-forget", "Forget a saved Wi-Fi network: wifi-forget SSID", ForgetNetwork},
        {"ai-check", "Check transcription and LLM servers", Check},
        {"ai-test", "Run a short LLM request", AiTest},
        {"notas", "Write Markdown notes for transcripts: notas [todas]", Notes},
        {"capture-test", "Record, save and transcribe five seconds from the microphone", Capture},
        {"log", "Set runtime logging: log TAG LEVEL (0-5)", Log},
        {"screenshot", "Print the screen as base64 (scripts/folloup_serial.py screenshot)", Screenshot},
        {"ota", "Firmware updates from the fork's releases: ota [status|check|install]", Ota},
#if CONFIG_FOLLOWUP_SERIAL_TEST_HOOKS
        {"key", "Test build: press a button: key boot|fn|up|down [click|double|long [ms]]", Key},
        {"awake", "Test build: keep the board out of auto-sleep: awake [on|off]", Awake},
#endif
    };
    for (const auto& item : commands) {
        esp_console_cmd_t command = {};
        command.command = item.name;
        command.help = item.help;
        command.func = item.run;
        ESP_ERROR_CHECK(esp_console_cmd_register(&command));
    }
    return esp_console_start_repl(repl);
}
}  // namespace device_console
