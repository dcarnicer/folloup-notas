#include "app_shell.h"
#include "device_console.h"
#include "power_service.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "nvs_flash.h"

namespace {
// Under bmorcelli/Launcher the Launcher itself lives in an app partition of subtype "test", and
// the NVS partition is shared by Launcher and every installed firmware (Launcher keeps its boot
// key and its app list there). Erasing it would wipe all of that, so never erase when running
// under a launcher; run without persistent settings instead.
bool RunningUnderLauncher()
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_TEST,
                                    nullptr) != nullptr;
}
}  // namespace

extern "C" void app_main(void)
{
    // After a shutdown, only a held BOOT gets past here; a short press sleeps again.
    power_service::ContinueBootAfterShutdown();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        if (RunningUnderLauncher()) {
            ESP_LOGE("Main", "NVS unusable (%s) and shared with Launcher: not erasing it; "
                     "settings will not persist", esp_err_to_name(err));
            err = ESP_OK;
        } else {
            ESP_ERROR_CHECK(nvs_flash_erase());
            err = nvs_flash_init();
        }
    }
    ESP_ERROR_CHECK(err);

    app_shell::Run();
    const esp_err_t console_err = device_console::Init();
    if (console_err != ESP_OK) {
        ESP_LOGW("DeviceConsole", "USB diagnostics unavailable: %s", esp_err_to_name(console_err));
    }
}
