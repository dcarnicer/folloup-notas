#include "ota_prompt_runtime.h"

#include <atomic>
#include <string>

#include "esp_log.h"
#include "overlay_runtime.h"
#include "ota_service.h"
#include "project_assets.h"
#include "wifi_service.h"

namespace ota_prompt_runtime {
namespace {

constexpr const char* kTag = "OtaPrompt";
constexpr uint32_t kResultToastMs = 5000;

// Last state shown, so repeated progress events do not re-open the same card or toast.
std::atomic<ota_service::State> s_last_state{ota_service::State::kIdle};
// Set by StartInstall: a failure then replaces the "Updating firmware" card instead of a toast.
std::atomic<bool> s_installing{false};

epaper_ui::ToastState BuildToast(const std::string& text, EmbeddedIconId icon)
{
    epaper_ui::ToastState state = {};
    state.visible = true;
    state.body_text = text;
    state.leading_icon = project_assets::GetIcon(icon);
    return state;
}

void ShowToast(const std::string& text, EmbeddedIconId icon, uint32_t duration_ms)
{
    const esp_err_t err =
        overlay_runtime::ShowToastForDuration(BuildToast(text, icon), duration_ms);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "Toast failed: %s", esp_err_to_name(err));
    }
}

void HandleOtaEvent(const ota_service::Event& event, void*)
{
    const ota_service::Snapshot& snapshot = event.snapshot;
    const bool state_changed = s_last_state.exchange(snapshot.state) != snapshot.state;
    if (!state_changed) {
        return;
    }

    switch (snapshot.state) {
        case ota_service::State::kUpToDate:
            ShowToast("Firmware is up to date (" + snapshot.running_version + ")",
                      EmbeddedIconId::kCheck, kResultToastMs);
            break;
        case ota_service::State::kUpdateAvailable:
            if (snapshot.install_mode == ota_service::InstallMode::kStandalone) {
                (void)overlay_runtime::ShowOtaModalConfirmInstall(
                    "Version " + snapshot.available_version + " is ready to install (running " +
                    snapshot.running_version + "). The device restarts when it is done.");
            } else if (snapshot.install_mode == ota_service::InstallMode::kLauncher) {
                ShowToast("Version " + snapshot.available_version +
                              " is available. Install it from Launcher.",
                          EmbeddedIconId::kCheck, kResultToastMs);
            } else {
                ShowToast("Version " + snapshot.available_version +
                              " is available. Flash it over USB.",
                          EmbeddedIconId::kCheck, kResultToastMs);
            }
            break;
        case ota_service::State::kDownloading:
            (void)overlay_runtime::ShowOtaModalInstalling();
            break;
        case ota_service::State::kFailed:
            // A failed install replaces the "Updating firmware" card; a failed check is a toast.
            if (s_installing.exchange(false)) {
                (void)overlay_runtime::ShowOtaModalFailed(snapshot.error_message);
            } else {
                ShowToast("Update check failed: " + snapshot.error_message,
                          EmbeddedIconId::kClose, kResultToastMs);
            }
            break;
        case ota_service::State::kChecking:
        case ota_service::State::kInstalled:
        case ota_service::State::kIdle:
        default:
            break;
    }
}

}  // namespace

void Init()
{
    ota_service::SetEventHandler(&HandleOtaEvent, nullptr);
}

void RequestCheckFromUser()
{
    if (ota_service::IsBusy()) {
        ShowToast("Already checking for updates", EmbeddedIconId::kWifiConfig, 2500);
        return;
    }
    if (!wifi_service::IsConnected()) {
        ShowToast("Connect Wi-Fi to check for updates", EmbeddedIconId::kClose, 3000);
        return;
    }
    // Forget the last result so the same outcome shows again when asked again.
    s_last_state = ota_service::State::kIdle;
    if (!ota_service::CheckForUpdate()) {
        ShowToast("Could not start the update check", EmbeddedIconId::kClose, 3000);
        return;
    }
    ShowToast("Checking for updates...", EmbeddedIconId::kWifiConfig, 0);
}

void StartInstall()
{
    s_installing = true;
    if (!ota_service::StartUpdate()) {
        s_installing = false;
        const ota_service::Snapshot snapshot = ota_service::GetSnapshot();
        if (snapshot.state != ota_service::State::kFailed) {
            ShowToast("Could not start the update", EmbeddedIconId::kClose, 3000);
        }
    }
}

}  // namespace ota_prompt_runtime
