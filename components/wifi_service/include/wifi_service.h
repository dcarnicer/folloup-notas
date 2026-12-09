#ifndef WIFI_SERVICE_H_
#define WIFI_SERVICE_H_

#include <string>
#include <vector>

#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_wifi_types.h"

namespace wifi_service {

enum class State {
    kIdle,
    kScanning,
    kScanCompleted,
    kScanFailed,
    kConnecting,
    kConnected,
    kDisconnected,
    kAccessPointMode,
};

enum class ScanState : uint8_t {
    kIdle = 0,
    kRunning,
    kComplete,
    kFailed,
};

struct ScannedNetwork {
    std::string ssid;
    int rssi = 0;
    wifi_auth_mode_t auth_mode = WIFI_AUTH_OPEN;
    // 2.4 GHz channel the AP beacons on; 0 when the driver did not report one.
    uint8_t primary = 0;

    bool IsOpen() const { return auth_mode == WIFI_AUTH_OPEN; }
};

struct ScanSnapshot {
    ScanState state = ScanState::kIdle;
    std::vector<ScannedNetwork> networks = {};
    esp_err_t last_error = ESP_OK;
};

struct UiState {
    bool wifi_enabled = true;
    bool connected = false;
    bool access_point_mode = false;
    bool reconnecting = false;
    bool has_saved_credentials = false;
    std::string ssid;
    std::string ip_address;
    std::string ap_ssid;
    std::string ap_url;
    int rssi = 0;
};

struct Event {
    State state = State::kIdle;
    std::string detail;
    UiState ui_state = {};
};

using EventHandler = void (*)(const Event& event, void* context);
using PortalRouteRegistrar = void (*)(httpd_handle_t server, void* context);

esp_err_t Init();
void Start();
void SetEventHandler(EventHandler handler, void* context);
void SetPortalRouteRegistrar(PortalRouteRegistrar registrar, void* context);

// Returns true while it is a bad moment to put the radio on air. A scan is the noisiest
// RF the device does -- channel hopping at TX power -- and an e-paper refresh drives the
// panel's charge pump hard, so overlapping them browns out the update. wifi_service has no
// business knowing about the display, so the owner supplies this.
using ScanDeferProvider = bool (*)(void* context);
void SetScanDeferProvider(ScanDeferProvider provider, void* context);
void SetWifiEnabled(bool enabled);
void SetAccessPointEnabled(bool enabled);
void EnterAccessPointMode();
// Queues the station connection. `start_delay_ms` defers the radio restart so a caller
// (the captive portal) can finish writing an HTTP response before the AP drops; the
// deferred start is cancelled if another radio transition (not a scan) is queued first.
bool ConnectToNetwork(const std::string& ssid, const std::string& password,
                      bool save_on_success = true, uint32_t start_delay_ms = 0);
// `clear_saved_credentials` forgets the network being disconnected (not the whole list).
bool DisconnectFromNetwork(bool clear_saved_credentials = true);
bool StartNetworkScan();
bool ClearSavedCredentials();
// Stops the Wi-Fi radio before esp_light_sleep_start(), so the light-sleep window
// (up to 30 minutes by default) doesn't leave it fully associated the whole time --
// esp_wifi_set_ps(WIFI_PS_NONE) means it otherwise never enters even modem sleep. A
// no-op if Wi-Fi is disabled or in AP setup mode (the latter already blocks light
// sleep from being entered at all -- see device_sleep_runtime's sleep-blocker check).
// RecoverAfterLightSleep() reconnects with the same station credentials on wake.
void PrepareForLightSleep();
void RecoverAfterLightSleep();

UiState GetUiState();
// WPA2 passphrase of the Followup-XXXXXX setup access point (shown on screen in AP mode).
// Empty only if a Kconfig override forces an open AP.
std::string AccessPointPassword();
ScanSnapshot GetScanSnapshot();
bool IsConnected();
bool IsAccessPointMode();
bool IsBusy();
bool HasSavedCredentials();
// notas-voz: up to five saved networks, most recently used first. Automatic connections
// (boot, reconnect, wake) join the strongest one in range; ConnectToNetwork adds to the list
// and, given an empty password for a saved network, reuses the saved one.
std::vector<std::string> GetSavedNetworks();
bool IsSavedNetwork(const std::string& ssid);
// Forgets one saved network; returns false when it was not saved. Forgetting the network in
// use moves to the strongest remaining one, or disconnects when none is left.
bool ForgetNetwork(const std::string& ssid);

const char* StateName(State state);

}  // namespace wifi_service

#endif  // WIFI_SERVICE_H_
