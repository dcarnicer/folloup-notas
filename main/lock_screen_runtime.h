#ifndef LOCK_SCREEN_RUNTIME_H_
#define LOCK_SCREEN_RUNTIME_H_

#include "display_service.h"
#include "esp_err.h"

namespace lock_screen_runtime {

esp_err_t Init();
bool IsActive();
esp_err_t Show();
esp_err_t Hide();
esp_err_t Toggle();
// notas-voz: swaps the weekday line for "Asleep. Press BOOT to wake" (refreshes if shown).
esp_err_t SetSleepHint(bool visible);
bool IsSleepHintVisible();
esp_err_t RequestRefresh(
    display_service::RefreshMode refresh_mode = display_service::RefreshMode::kPartial);
esp_err_t SyncClockState(bool request_refresh_if_active);

}  // namespace lock_screen_runtime

#endif  // LOCK_SCREEN_RUNTIME_H_
