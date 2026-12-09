#pragma once

#include <cstdint>
#include <string>

#include "esp_err.h"

// Firmware updates from the fork's GitHub Releases (adapted from ingmiguel 68920c7, in the
// manner of CrossPoint's "Check for updates"). Only a standalone install (the app in this
// project's own ota_0/ota_1 slots) can install; under bmorcelli/Launcher the next "update"
// partition could be another firmware's slot, so there it only checks and points at Launcher.
namespace ota_service {

enum class State : uint8_t {
    kIdle = 0,
    kChecking,
    kUpToDate,
    kUpdateAvailable,
    kDownloading,
    kInstalled,
    kFailed,
};

enum class InstallMode : uint8_t {
    kStandalone = 0,  // this project's partition table: installs and rolls back itself
    kLauncher,        // under bmorcelli/Launcher: check only, install from Launcher
    kUnsupported,     // any other layout: check only
};

struct Snapshot {
    State state = State::kIdle;
    InstallMode install_mode = InstallMode::kUnsupported;
    std::string running_version = {};
    std::string available_version = {};
    int progress_percent = 0;
    // True when the running image was just installed by OTA and is not yet confirmed.
    bool pending_verify = false;
    std::string error_message = {};
};

struct Event {
    Snapshot snapshot = {};
};

using EventHandler = void (*)(const Event& event, void* context);

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);
Snapshot GetSnapshot();
bool IsBusy();
InstallMode GetInstallMode();

// Standalone: a freshly installed image is confirmed (rollback cancelled) on the first Wi-Fi
// connection or after five minutes of uptime, whichever comes first. Under Launcher it is
// confirmed at Init, as before.
void SetNetworkConnected(bool connected);

// Fetches the release's version file and compares it with the running version. Manual only.
bool CheckForUpdate();
// Downloads the release announced by the last check, verifies it and reboots into it.
// Refused unless the install is standalone.
bool StartUpdate();

// Semantic comparison of "X.Y.Z[-suffix][+build]" strings: >0 when `a` is newer than `b`.
// A version with a suffix (a dev or rc build) is older than the same X.Y.Z without one;
// anything unparsable is older than everything parsable.
int CompareVersions(const std::string& a, const std::string& b);

const char* StateName(State state);
const char* InstallModeName(InstallMode mode);

}  // namespace ota_service
