#ifndef OTA_PROMPT_RUNTIME_H_
#define OTA_PROMPT_RUNTIME_H_

// The user-facing side of ota_service: Settings → Updates starts a check, and its outcome is
// shown as a toast or, for a standalone install with a newer release, an "Install / Later" card.
// Under Launcher it only says which version is available and points at Launcher.
namespace ota_prompt_runtime {

void Init();
// Settings → Updates (and the console's `ota check`).
void RequestCheckFromUser();
// The card's "Install" action.
void StartInstall();

}  // namespace ota_prompt_runtime

#endif  // OTA_PROMPT_RUNTIME_H_
