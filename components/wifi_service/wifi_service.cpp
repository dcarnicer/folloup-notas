#include "wifi_service.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "bootloader_random.h"
#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"

namespace wifi_service {
namespace {

constexpr const char* kTag = "WifiService";
constexpr const char* kNvsNamespace = "wifi";
constexpr const char* kSsidKey = "ssid";
constexpr const char* kPasswordKey = "password";
// Per-device WPA2 passphrase of the setup AP (from ingmiguel 957a647). No 0/O/1/l/i so it
// survives being read off e-paper and typed on a phone.
constexpr const char* kApPasswordKey = "ap_password";
constexpr char kApPasswordAlphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
constexpr size_t kApPasswordGroupLength = 5;
// notas-voz: several saved networks, most recently used first, as a JSON array. The two keys
// above keep the most recent one, which is all older firmware reads.
constexpr const char* kNetworksKey = "networks";
constexpr size_t kMaxSavedNetworks = 5;
constexpr const char* kApUrl = "http://192.168.4.1";
constexpr int kConnectTimeoutSec = 60;
// Grace period between answering the captive portal and the radio restart that follows
// a saved network. Without it esp_wifi_stop() races the httpd response and the phone
// never learns the request was accepted (the portal hangs on "Connecting...").
constexpr uint32_t kPortalConnectDelayMs = 2000;
// Consecutive automatic reconnect attempts before the loop gives up and waits for the
// user. Every attempt is a full radio stop/start/connect cycle, so out of range an
// unbounded loop churns the radio -- and the battery -- forever without ever succeeding.
constexpr int kMaxReconnectAttempts = 10;
// Safety net for a scan that never reports. esp_wifi_stop() and esp_wifi_connect() both
// abort a running scan without delivering WIFI_EVENT_SCAN_DONE, and without this the
// snapshot would latch at kRunning and silently swallow every later scan request.
constexpr int64_t kScanTimeoutUs = 12 * 1000 * 1000;
// esp_wifi_scan_start() is rejected with ESP_ERR_WIFI_STATE while the station is still
// tearing down an association, so give the driver a few short beats to settle.
constexpr int kScanStartAttempts = 5;
constexpr uint32_t kScanStartRetryDelayMs = 100;
constexpr size_t kMaxPortalPayloadLen = 512;
constexpr uint32_t kTransitionTaskStackWords = 8192;
constexpr UBaseType_t kTransitionQueueDepth = 4;
constexpr uint32_t kCallbackTaskStackWords = 6144;
constexpr size_t kMaxPendingCallbacks = 16;
constexpr const char* kPortalApiScanUri = "/api/scan";
constexpr const char* kPortalApiConfigureUri = "/api/configure";
constexpr const char* kPortalApiStatusUri = "/api/status";
constexpr const char* kPortalApiDisconnectUri = "/api/disconnect";
constexpr const char* kPortalApiForgetUri = "/api/forget";
constexpr const char* kPortalIndexJsUri = "/index.js";
constexpr const char* kPortalIndexCssUri = "/index.css";

// Captive-portal frontend, embedded from components/wifi_service/portal/ (built by the Vite app in
// //webserver; run `npm run build` there and copy dist/* into portal/). EMBED_FILES generates the
// _binary_<basename>_{start,end} symbols; the asm labels bind these declarations to them.
extern const uint8_t kIndexHtmlStart[] asm("_binary_index_html_start");
extern const uint8_t kIndexHtmlEnd[] asm("_binary_index_html_end");
extern const uint8_t kIndexJsStart[] asm("_binary_index_js_start");
extern const uint8_t kIndexJsEnd[] asm("_binary_index_js_end");
extern const uint8_t kIndexCssStart[] asm("_binary_index_css_start");
extern const uint8_t kIndexCssEnd[] asm("_binary_index_css_end");

enum class TransitionRequest : uint8_t {
    kStart,
    kStartStation,
    kEnterAccessPoint,
    kDisableAccessPoint,
    kDisconnectStation,
    kStopWifi,
    kStartScan,
};

struct Credentials {
    std::string ssid;
    std::string password;

    bool valid() const { return !ssid.empty(); }
};

bool s_initialized = false;
bool s_stack_initialized = false;
bool s_wifi_enabled = true;
bool s_connected = false;
bool s_access_point_mode = false;
bool s_suppress_disconnect_event = false;
bool s_connect_timer_active = false;
bool s_reconnecting = false;
// Consecutive failed automatic reconnects, and whether the loop has stood down. Reset by
// anything that counts as user intent (connect, scan, Wi-Fi toggle) or a successful
// association; see kMaxReconnectAttempts.
int s_reconnect_attempts = 0;
bool s_reconnect_suspended = false;
bool s_persist_active_credentials_on_success = false;
bool s_clear_saved_credentials_on_disconnect = true;
int s_rssi = 0;
std::string s_current_ssid;
std::string s_ip_address;
std::string s_ap_ssid;
// Written once in Init() before any AP starts; read-only afterwards.
std::string s_ap_password;
std::string s_ap_url = kApUrl;
// Saved networks, most recently used first (the built-in Kconfig network when NVS has none).
std::vector<Credentials> s_saved_networks;
Credentials s_active_credentials;
// s_active_credentials was chosen by the user (ConnectToNetwork), so attempts use it as is
// instead of picking the strongest saved network. Cleared once it connects or on other intent.
bool s_pinned_choice = false;
// Serializes read-modify-write updates of the saved list (NVS + s_saved_networks), which can
// come from the event task, the portal and the transition worker. Never taken while holding
// s_state_mutex.
std::mutex s_saved_networks_write_mutex;
ScanSnapshot s_scan_snapshot = {};
std::mutex s_state_mutex;
std::mutex s_callback_mutex;
std::deque<Event> s_pending_events;
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
ScanDeferProvider s_scan_defer_provider = nullptr;
void* s_scan_defer_context = nullptr;
constexpr int kScanDeferPollMs = 20;
constexpr int kScanDeferMaxMs = 4000;
// A scan queued by page entry is requested just before the screen-change refresh is, so
// the refresh may not have started yet when we first look. Give it this long to appear
// before deciding there is nothing to wait for.
constexpr int kScanDeferStartMs = 400;
// Let the panel finish settling after the refresh reports done before the radio goes on
// air, rather than starting the instant the last transaction completes.
constexpr int kScanDeferSettleMs = 150;
PortalRouteRegistrar s_portal_registrar = nullptr;
void* s_portal_registrar_context = nullptr;
QueueHandle_t s_transition_queue = nullptr;
TaskHandle_t s_transition_task = nullptr;
TaskHandle_t s_callback_task = nullptr;
esp_timer_handle_t s_connect_timer = nullptr;
esp_timer_handle_t s_scan_timeout_timer = nullptr;
esp_timer_handle_t s_deferred_transition_timer = nullptr;
TransitionRequest s_deferred_transition_request = TransitionRequest::kStartStation;
esp_netif_t* s_sta_netif = nullptr;
esp_netif_t* s_ap_netif = nullptr;
httpd_handle_t s_portal_server = nullptr;
esp_event_handler_instance_t s_wifi_event_handler = nullptr;
esp_event_handler_instance_t s_ip_event_handler = nullptr;

void CheckOrAbort(esp_err_t err, const char* operation)
{
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(kTag, "%s failed: %s", operation, esp_err_to_name(err));
        ESP_ERROR_CHECK(err);
    }
}

// The SoftAP beacon and RX buffers must come from internal DMA RAM.
void LogInternalHeap(const char* where)
{
    ESP_LOGI(kTag, "%s: internal DMA free=%u largest=%u min=%u", where,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)),
             static_cast<unsigned>(
                 heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)),
             static_cast<unsigned>(
                 heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)));
}

UiState BuildUiStateLocked()
{
    return UiState{
        .wifi_enabled = s_wifi_enabled,
        .connected = s_connected,
        .access_point_mode = s_access_point_mode,
        .reconnecting = s_reconnecting,
        .has_saved_credentials = !s_saved_networks.empty(),
        .ssid = s_current_ssid,
        .ip_address = s_ip_address,
        .ap_ssid = s_ap_ssid,
        .ap_url = s_ap_url,
        .rssi = s_rssi,
    };
}

void CallbackTask(void*)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        while (true) {
            Event event = {};
            EventHandler handler = nullptr;
            void* context = nullptr;
            {
                std::lock_guard<std::mutex> lock(s_callback_mutex);
                if (s_pending_events.empty()) {
                    break;
                }
                event = std::move(s_pending_events.front());
                s_pending_events.pop_front();
                handler = s_event_handler;
                context = s_event_context;
            }
            if (handler != nullptr) {
                handler(event, context);
            }
        }
    }
}

void Notify(State state, const std::string& detail = {})
{
    if (s_callback_task == nullptr) {
        return;
    }

    Event event = {};
    event.state = state;
    event.detail = detail;
    {
        std::lock_guard<std::mutex> state_lock(s_state_mutex);
        event.ui_state = BuildUiStateLocked();
    }

    {
        std::lock_guard<std::mutex> lock(s_callback_mutex);
        if (s_pending_events.size() >= kMaxPendingCallbacks) {
            s_pending_events.pop_front();
        }
        s_pending_events.push_back(std::move(event));
    }
    xTaskNotifyGive(s_callback_task);
}

std::string BuildApSsid()
{
    uint8_t mac[6] = {};
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));

    char ssid[64] = {};
    std::snprintf(ssid, sizeof(ssid), "%s-%02X%02X%02X",
                  CONFIG_FOLLOWUP_WIFI_AP_PREFIX,
                  mac[3],
                  mac[4],
                  mac[5]);
    return ssid;
}

std::string IpInfoToUrl(esp_netif_t* netif)
{
    if (netif == nullptr) {
        return kApUrl;
    }

    esp_netif_ip_info_t ip_info = {};
    if (esp_netif_get_ip_info(netif, &ip_info) != ESP_OK) {
        return kApUrl;
    }

    char url[32] = {};
    std::snprintf(url, sizeof(url), "http://%u.%u.%u.%u", IP2STR(&ip_info.ip));
    return url;
}

std::string DisconnectReasonToString(uint8_t reason)
{
    switch (static_cast<wifi_err_reason_t>(reason)) {
        case WIFI_REASON_AUTH_FAIL:
            return "AUTH FAILED";
        case WIFI_REASON_NO_AP_FOUND:
            return "AP NOT FOUND";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "HANDSHAKE TIMEOUT";
        case WIFI_REASON_ASSOC_FAIL:
            return "ASSOC FAILED";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "BEACON TIMEOUT";
        default:
            break;
    }

    char detail[24] = {};
    std::snprintf(detail, sizeof(detail), "REASON %d", reason);
    return detail;
}

void ConfigureAccessPointConfig(const std::string& ap_ssid, uint8_t channel,
                                wifi_config_t* config)
{
    if (config == nullptr) {
        return;
    }

    *config = {};
    strlcpy(reinterpret_cast<char*>(config->ap.ssid), ap_ssid.c_str(), sizeof(config->ap.ssid));
    config->ap.ssid_len = ap_ssid.size();
    // Follow the router's channel when known (channel != 0) so the AP does not hop
    // channels under a phone that is already associated during a portal-driven
    // reconnect. Standalone setup has no target to follow and stays on channel 1.
    config->ap.channel = channel != 0 ? channel : 1;
    config->ap.max_connection = 4;
    // The portal receives the user's API keys, so the setup AP is WPA2 with a per-device
    // passphrase (shown on screen when the AP starts) unless a Kconfig override says otherwise.
    const size_t password_len = s_ap_password.size();
    if (password_len >= 8 && password_len < sizeof(config->ap.password)) {
        strlcpy(reinterpret_cast<char*>(config->ap.password), s_ap_password.c_str(),
                sizeof(config->ap.password));
        config->ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        // WPA2 passphrases must be 8..63 chars; fall back to an open AP rather than
        // feeding the driver a config it rejects at esp_wifi_set_config().
        ESP_LOGW(kTag, "Setup AP password must be 8..63 chars; starting open AP");
        config->ap.authmode = WIFI_AUTH_OPEN;
    }
    config->ap.pmf_cfg.required = false;
}

// Best-known 2.4 GHz channel for an SSID from the last scan; 0 when unknown.
uint8_t ScannedChannelForSsid(const std::string& ssid)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    uint8_t channel = 0;
    int best_rssi = -1000;
    for (const ScannedNetwork& network : s_scan_snapshot.networks) {
        if (network.ssid == ssid && network.primary != 0 && network.rssi > best_rssi) {
            best_rssi = network.rssi;
            channel = network.primary;
        }
    }
    return channel;
}

void ConfigureStationConfig(const Credentials& credentials, wifi_config_t* config)
{
    if (config == nullptr) {
        return;
    }

    *config = {};
    // A 32-byte SSID fills the field with no NUL (the driver takes it that way); strlcpy
    // would drop its last character, as it did for 64-char hex passwords below.
    memcpy(config->sta.ssid, credentials.ssid.data(),
           std::min(credentials.ssid.size(), sizeof(config->sta.ssid)));
    // A 64-char password is a raw hex PSK and fills the field with no NUL; strlcpy would drop a char.
    memcpy(config->sta.password, credentials.password.data(),
           std::min(credentials.password.size(), sizeof(config->sta.password)));
    config->sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // notas-voz: with a mesh/multi-AP SSID the first WPA3-SAE auth to the strongest AP often times
    // out (seen 1-3 times per boot). With 0 retries the station moved straight to the next AP, even
    // one at -86 dBm, and uploads crawled at ~4 KB/s. Retry the best AP and ignore weak ones.
    config->sta.failure_retry_cnt = 3;
    config->sta.threshold.rssi = CONFIG_FOLLOWUP_WIFI_MIN_RSSI;
    config->sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config->sta.pmf_cfg.capable = true;
    config->sta.pmf_cfg.required = false;
}

bool LoadString(nvs_handle_t handle, const char* key, std::string* out)
{
    if (out == nullptr) {
        return false;
    }

    size_t size = 0;
    esp_err_t err = nvs_get_str(handle, key, nullptr, &size);
    if (err != ESP_OK || size <= 1) {
        out->clear();
        return false;
    }

    std::string value(size, '\0');
    err = nvs_get_str(handle, key, value.data(), &size);
    if (err != ESP_OK) {
        out->clear();
        return false;
    }
    if (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    *out = std::move(value);
    return true;
}

std::vector<Credentials> ParseNetworks(const std::string& json)
{
    std::vector<Credentials> networks;
    cJSON* root = cJSON_Parse(json.c_str());
    if (cJSON_IsArray(root)) {
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, root)
        {
            const cJSON* ssid = cJSON_GetObjectItemCaseSensitive(item, "ssid");
            const cJSON* password = cJSON_GetObjectItemCaseSensitive(item, "password");
            if (!cJSON_IsString(ssid) || ssid->valuestring == nullptr ||
                ssid->valuestring[0] == '\0') {
                continue;
            }
            networks.push_back({
                .ssid = ssid->valuestring,
                .password = cJSON_IsString(password) && password->valuestring != nullptr
                                ? password->valuestring
                                : "",
            });
            if (networks.size() == kMaxSavedNetworks) {
                break;
            }
        }
    }
    cJSON_Delete(root);
    return networks;
}

std::vector<Credentials> LoadNetworksFromNvs()
{
    std::vector<Credentials> networks;
    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return networks;
    }
    std::string json;
    if (LoadString(handle, kNetworksKey, &json)) {
        networks = ParseNetworks(json);
    } else {
        // Saved before multi-network support: a single network in the legacy keys. It is
        // rewritten in the new format the next time the list changes.
        Credentials legacy;
        LoadString(handle, kSsidKey, &legacy.ssid);
        LoadString(handle, kPasswordKey, &legacy.password);
        if (legacy.valid()) {
            networks.push_back(std::move(legacy));
        }
    }
    nvs_close(handle);
    return networks;
}

esp_err_t EraseKeyIfPresent(nvs_handle_t handle, const char* key)
{
    const esp_err_t err = nvs_erase_key(handle, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

bool WriteNetworksToNvs(const std::vector<Credentials>& networks)
{
    cJSON* root = cJSON_CreateArray();
    for (const Credentials& network : networks) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
        cJSON_AddStringToObject(item, "password", network.password.c_str());
        cJSON_AddItemToArray(root, item);
    }
    char* raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (raw == nullptr) {
        return false;
    }
    const std::string json(raw);
    cJSON_free(raw);

    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to open NVS for Wi-Fi networks: %s", esp_err_to_name(err));
        return false;
    }
    err = nvs_set_str(handle, kNetworksKey, json.c_str());
    if (err == ESP_OK && networks.empty()) {
        err = EraseKeyIfPresent(handle, kSsidKey);
        if (err == ESP_OK) {
            err = EraseKeyIfPresent(handle, kPasswordKey);
        }
    } else if (err == ESP_OK) {
        err = nvs_set_str(handle, kSsidKey, networks.front().ssid.c_str());
        if (err == ESP_OK) {
            err = nvs_set_str(handle, kPasswordKey, networks.front().password.c_str());
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to save Wi-Fi networks: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

std::string GenerateApPassword()
{
    // RF is not up yet, so esp_random() alone is only pseudo-random; borrow the
    // SAR ADC entropy source for the one-time generation.
    bootloader_random_enable();
    constexpr size_t kAlphabetSize = sizeof(kApPasswordAlphabet) - 1;
    constexpr uint32_t kUnbiasedLimit = (256 / kAlphabetSize) * kAlphabetSize;
    std::string password;
    while (password.size() < (2 * kApPasswordGroupLength) + 1) {
        if (password.size() == kApPasswordGroupLength) {
            password.push_back('-');
            continue;
        }
        const uint32_t byte = esp_random() & 0xFF;
        if (byte >= kUnbiasedLimit) {
            continue;
        }
        password.push_back(kApPasswordAlphabet[byte % kAlphabetSize]);
    }
    bootloader_random_disable();
    return password;
}

// A Kconfig password overrides; otherwise each device keeps its own random one in NVS.
// Forgetting networks only erases their own keys, so this survives "forget".
void LoadOrCreateApPassword()
{
    const std::string configured = CONFIG_FOLLOWUP_WIFI_AP_PASSWORD;
    if (!configured.empty()) {
        s_ap_password = configured;
        return;
    }

    nvs_handle_t handle = 0;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        s_ap_password = GenerateApPassword();
        ESP_LOGW(kTag, "Setup AP password could not be persisted");
        return;
    }
    std::string stored;
    if (!LoadString(handle, kApPasswordKey, &stored)) {
        stored = GenerateApPassword();
        if (nvs_set_str(handle, kApPasswordKey, stored.c_str()) == ESP_OK) {
            (void)nvs_commit(handle);
        }
        ESP_LOGI(kTag, "Generated a new setup AP password");
    }
    nvs_close(handle);
    s_ap_password = std::move(stored);
}

void ReloadSavedCredentials()
{
    std::lock_guard<std::mutex> write_lock(s_saved_networks_write_mutex);
    std::vector<Credentials> networks = LoadNetworksFromNvs();
    if (networks.empty()) {
        Credentials built_in = {
            .ssid = CONFIG_FOLLOWUP_WIFI_STA_SSID,
            .password = CONFIG_FOLLOWUP_WIFI_STA_PASSWORD,
        };
        if (built_in.valid()) {
            networks.push_back(std::move(built_in));
        }
    }

    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_networks = std::move(networks);
    if (!s_active_credentials.valid() && !s_saved_networks.empty()) {
        s_active_credentials = s_saved_networks.front();
    }
}

// Adds or refreshes a network as the most recently used, dropping the oldest past the limit.
bool RememberNetwork(const Credentials& credentials)
{
    std::lock_guard<std::mutex> write_lock(s_saved_networks_write_mutex);
    std::vector<Credentials> networks;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        networks = s_saved_networks;
    }
    if (!networks.empty() && networks.front().ssid == credentials.ssid &&
        networks.front().password == credentials.password) {
        return true;
    }
    networks.erase(std::remove_if(networks.begin(), networks.end(),
                                  [&](const Credentials& network) {
                                      return network.ssid == credentials.ssid;
                                  }),
                   networks.end());
    networks.insert(networks.begin(), credentials);
    if (networks.size() > kMaxSavedNetworks) {
        ESP_LOGI(kTag, "Saved Wi-Fi list full; forgetting the oldest, %s",
                 networks.back().ssid.c_str());
        networks.resize(kMaxSavedNetworks);
    }
    if (!WriteNetworksToNvs(networks)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_networks = std::move(networks);
    ESP_LOGI(kTag, "Saved Wi-Fi network %s (%u saved)", credentials.ssid.c_str(),
             static_cast<unsigned>(s_saved_networks.size()));
    return true;
}

esp_err_t RemoveSavedNetwork(const std::string& ssid)
{
    std::lock_guard<std::mutex> write_lock(s_saved_networks_write_mutex);
    std::vector<Credentials> networks;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        networks = s_saved_networks;
    }
    const auto removed = std::remove_if(networks.begin(), networks.end(),
                                        [&](const Credentials& network) {
                                            return network.ssid == ssid;
                                        });
    if (removed == networks.end()) {
        return ESP_ERR_NOT_FOUND;
    }
    networks.erase(removed, networks.end());
    if (!WriteNetworksToNvs(networks)) {
        return ESP_FAIL;
    }

    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_networks = std::move(networks);
    return ESP_OK;
}

bool ClearCredentialsFromNvs()
{
    std::lock_guard<std::mutex> write_lock(s_saved_networks_write_mutex);
    if (!WriteNetworksToNvs({})) {
        return false;
    }
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_saved_networks.clear();
    return true;
}

Credentials ResolveStationCredentialsLocked()
{
    if (s_active_credentials.valid()) {
        return s_active_credentials;
    }
    return s_saved_networks.empty() ? Credentials{} : s_saved_networks.front();
}

// The blocking scan below does post WIFI_EVENT_SCAN_DONE. If HandleScanDoneEvent read the
// records first (esp_wifi_scan_get_ap_records hands them over and frees the driver's list), the
// selection found an empty list and fell back to the last network used even with others in range
// (09/12: the phone hotspot was off and two saved networks at -41 dBm were ignored). While this is
// in the future, HandleScanDoneEvent leaves the records alone; the grace covers a late event.
std::atomic<int64_t> s_selection_scan_until_us{0};
constexpr int64_t kSelectionScanEventGraceUs = 2 * 1000 * 1000;

bool IsSelectionScanEvent()
{
    return esp_timer_get_time() < s_selection_scan_until_us.load(std::memory_order_relaxed);
}

// Scans once and returns the saved network heard with the strongest signal, or `fallback`
// (the most recently used) when none is in range. Runs on the transition worker after
// esp_wifi_start() and before esp_wifi_connect(), so no user scan can overlap it; its
// SCAN_DONE is kept away from HandleScanDoneEvent and the user-facing scan snapshot.
Credentials ChooseStrongestSavedNetwork(const std::vector<Credentials>& saved,
                                        const Credentials& fallback)
{
    wifi_scan_config_t scan_config = {};
    s_selection_scan_until_us.store(INT64_MAX, std::memory_order_relaxed);
    const esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        s_selection_scan_until_us.store(0, std::memory_order_relaxed);
        ESP_LOGW(kTag, "Saved-network scan failed: %s; trying %s", esp_err_to_name(err),
                 fallback.ssid.c_str());
        return fallback;
    }

    uint16_t count = 0;
    (void)esp_wifi_scan_get_ap_num(&count);
    std::vector<wifi_ap_record_t> records(count);
    if (count > 0 && esp_wifi_scan_get_ap_records(&count, records.data()) != ESP_OK) {
        (void)esp_wifi_clear_ap_list();
        count = 0;
    }
    s_selection_scan_until_us.store(esp_timer_get_time() + kSelectionScanEventGraceUs,
                                    std::memory_order_relaxed);

    const Credentials* best = nullptr;
    int best_rssi = -1000;
    for (uint16_t index = 0; index < count; ++index) {
        const std::string ssid(reinterpret_cast<const char*>(records[index].ssid));
        for (const Credentials& network : saved) {
            if (network.ssid == ssid && records[index].rssi > best_rssi) {
                best = &network;
                best_rssi = records[index].rssi;
            }
        }
    }
    if (best == nullptr) {
        ESP_LOGI(kTag, "No saved Wi-Fi network in range (%u saved); trying %s",
                 static_cast<unsigned>(saved.size()), fallback.ssid.c_str());
        return fallback;
    }
    ESP_LOGI(kTag, "Strongest saved Wi-Fi network: %s at %d dBm (%u saved)", best->ssid.c_str(),
             best_rssi, static_cast<unsigned>(saved.size()));
    return *best;
}

void UpdateAccessPointIdentity()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_ap_ssid = BuildApSsid();
    s_ap_url = kApUrl;
}

void StopCaptiveDns();  // defined below, near the captive-portal handlers

void StopConfigPortal()
{
    StopCaptiveDns();
    if (s_portal_server == nullptr) {
        return;
    }
    httpd_stop(s_portal_server);
    s_portal_server = nullptr;
}

std::string UrlDecode(const std::string& value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') {
            decoded.push_back(' ');
            continue;
        }
        if (value[i] == '%' && i + 2 < value.size()) {
            char hex[3] = {value[i + 1], value[i + 2], '\0'};
            char* end = nullptr;
            long parsed = std::strtol(hex, &end, 16);
            if (end != nullptr && *end == '\0') {
                decoded.push_back(static_cast<char>(parsed));
                i += 2;
                continue;
            }
        }
        decoded.push_back(value[i]);
    }
    return decoded;
}

const char* AuthModeToString(wifi_auth_mode_t auth_mode)
{
    switch (auth_mode) {
        case WIFI_AUTH_OPEN:
            return "OPEN";
        case WIFI_AUTH_WEP:
            return "WEP";
        case WIFI_AUTH_WPA_PSK:
            return "WPA-PSK";
        case WIFI_AUTH_WPA2_PSK:
            return "WPA2-PSK";
        case WIFI_AUTH_WPA_WPA2_PSK:
            return "WPA/WPA2-PSK";
        case WIFI_AUTH_WPA3_PSK:
            return "WPA3-PSK";
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return "WPA2/WPA3-PSK";
        default:
            return "UNKNOWN";
    }
}

std::string ReadRequestBody(httpd_req_t* request)
{
    if (request == nullptr || request->content_len <= 0) {
        return {};
    }

    std::string body(static_cast<size_t>(request->content_len), '\0');
    size_t offset = 0;
    while (offset < body.size()) {
        const int received = httpd_req_recv(request, body.data() + offset, body.size() - offset);
        if (received <= 0) {
            return {};
        }
        offset += static_cast<size_t>(received);
    }
    return body;
}

std::string JsonString(cJSON* root)
{
    if (root == nullptr) {
        return "{}";
    }
    char* raw = cJSON_PrintUnformatted(root);
    if (raw == nullptr) {
        return "{}";
    }
    std::string json(raw);
    cJSON_free(raw);
    return json;
}

esp_err_t SendJsonResponse(httpd_req_t* request, int status_code, cJSON* root)
{
    if (request == nullptr) {
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        return ESP_FAIL;
    }

    const std::string payload = JsonString(root);
    if (root != nullptr) {
        cJSON_Delete(root);
    }

    switch (status_code) {
        case 200:
            httpd_resp_set_status(request, HTTPD_200);
            break;
        case 400:
            httpd_resp_set_status(request, HTTPD_400);
            break;
        default:
            httpd_resp_set_status(request, HTTPD_500);
            break;
    }
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    return httpd_resp_send(request, payload.c_str(), payload.size());
}

cJSON* BuildStatusJson(const UiState& ui_state, const ScanSnapshot* scan_snapshot,
                       bool include_networks, const char* message, bool success)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", success);
    cJSON_AddStringToObject(root, "message", message != nullptr ? message : "");
    cJSON_AddBoolToObject(root, "wifi_enabled", ui_state.wifi_enabled);
    cJSON_AddBoolToObject(root, "connected", ui_state.connected);
    cJSON_AddBoolToObject(root, "access_point_mode", ui_state.access_point_mode);
    cJSON_AddBoolToObject(root, "has_saved_credentials", ui_state.has_saved_credentials);
    cJSON_AddStringToObject(root, "ssid", ui_state.ssid.c_str());
    cJSON_AddNumberToObject(root, "rssi", ui_state.rssi);
    cJSON_AddStringToObject(root, "ip_address", ui_state.ip_address.c_str());
    cJSON_AddStringToObject(root, "ap_ssid", ui_state.ap_ssid.c_str());
    cJSON_AddStringToObject(root, "ap_url", ui_state.ap_url.c_str());
    if (scan_snapshot != nullptr) {
        cJSON_AddBoolToObject(root, "scan_in_progress",
                              scan_snapshot->state == ScanState::kRunning);
    }

    // notas-voz: the saved networks, most recently used first (names only, never passwords).
    const std::vector<std::string> saved = GetSavedNetworks();
    cJSON* saved_networks = cJSON_AddArrayToObject(root, "saved_networks");
    for (const std::string& ssid : saved) {
        cJSON_AddItemToArray(saved_networks, cJSON_CreateString(ssid.c_str()));
    }

    if (include_networks) {
        cJSON* networks = cJSON_AddArrayToObject(root, "networks");
        if (scan_snapshot != nullptr) {
            for (const ScannedNetwork& network : scan_snapshot->networks) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddBoolToObject(item, "saved",
                                      std::find(saved.begin(), saved.end(), network.ssid) !=
                                          saved.end());
                cJSON_AddStringToObject(item, "ssid", network.ssid.c_str());
                cJSON_AddNumberToObject(item, "rssi", network.rssi);
                cJSON_AddNumberToObject(item, "encryption_type",
                                        static_cast<int>(network.auth_mode));
                cJSON_AddBoolToObject(item, "is_open", network.IsOpen());
                cJSON_AddStringToObject(item, "security", AuthModeToString(network.auth_mode));
                cJSON_AddItemToArray(networks, item);
            }
        }
    }

    return root;
}

esp_err_t RegisterRoute(httpd_handle_t server, const httpd_uri_t* handler)
{
    if (server == nullptr || handler == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = httpd_register_uri_handler(server, handler);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register Wi-Fi route %s [%d]: %s",
                 handler->uri != nullptr ? handler->uri : "<null>",
                 static_cast<int>(handler->method),
                 esp_err_to_name(err));
    }
    return err;
}

// --- Captive portal --------------------------------------------------------------------------
// A minimal DNS server answers every query with the AP IP (192.168.4.1), and an httpd 404 handler
// 302-redirects any unrecognised request (OS connectivity probes, unknown hosts) to the portal.
// Together these make phones/laptops auto-pop the "Sign in to network" browser on join, instead of
// the user having to type the IP.

constexpr uint16_t kCaptiveDnsPort = 53;
constexpr const char* kApRedirectUrl = "http://192.168.4.1/";

TaskHandle_t s_dns_task = nullptr;
int s_dns_socket = -1;
std::atomic<bool> s_dns_stop{false};

void CaptiveDnsTask(void*)
{
    uint8_t rx[512];
    uint8_t tx[512];
    while (!s_dns_stop.load(std::memory_order_relaxed)) {
        sockaddr_in client = {};
        socklen_t client_len = sizeof(client);
        const int len = recvfrom(s_dns_socket, rx, sizeof(rx), 0,
                                 reinterpret_cast<sockaddr*>(&client), &client_len);
        if (len < 12) {
            continue;  // recv timeout (SO_RCVTIMEO) or a malformed/too-short query
        }

        // Walk the first question's QNAME so we know where to append the answer record.
        int question_end = 12;
        while (question_end < len && rx[question_end] != 0) {
            question_end += rx[question_end] + 1;
        }
        question_end += 1 + 4;  // terminating zero label + QTYPE + QCLASS
        if (question_end > len || question_end + 16 > static_cast<int>(sizeof(tx))) {
            continue;
        }

        memcpy(tx, rx, question_end);  // reuse the request header + question
        tx[2] = 0x81;                  // QR=1, opcode=0, RD=1
        tx[3] = 0x80;                  // RA=1, RCODE=0
        tx[6] = 0x00;
        tx[7] = 0x01;  // ANCOUNT = 1
        tx[8] = 0x00;
        tx[9] = 0x00;  // NSCOUNT = 0
        tx[10] = 0x00;
        tx[11] = 0x00;  // ARCOUNT = 0

        int p = question_end;
        tx[p++] = 0xC0;  // NAME = pointer...
        tx[p++] = 0x0C;  // ...to offset 12 (the question name)
        tx[p++] = 0x00;
        tx[p++] = 0x01;  // TYPE A
        tx[p++] = 0x00;
        tx[p++] = 0x01;  // CLASS IN
        tx[p++] = 0x00;
        tx[p++] = 0x00;
        tx[p++] = 0x00;
        tx[p++] = 0x3C;  // TTL = 60s
        tx[p++] = 0x00;
        tx[p++] = 0x04;  // RDLENGTH = 4
        tx[p++] = 192;
        tx[p++] = 168;
        tx[p++] = 4;
        tx[p++] = 1;  // RDATA = 192.168.4.1

        sendto(s_dns_socket, tx, p, 0, reinterpret_cast<sockaddr*>(&client), client_len);
    }

    if (s_dns_socket >= 0) {
        close(s_dns_socket);
        s_dns_socket = -1;
    }
    s_dns_task = nullptr;
    vTaskDelete(nullptr);
}

void StartCaptiveDns()
{
    if (s_dns_task != nullptr) {
        return;
    }
    s_dns_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_socket < 0) {
        ESP_LOGW(kTag, "Captive DNS socket create failed");
        return;
    }
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kCaptiveDnsPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_dns_socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ESP_LOGW(kTag, "Captive DNS bind failed");
        close(s_dns_socket);
        s_dns_socket = -1;
        return;
    }
    timeval tv = {};
    tv.tv_sec = 1;  // wake periodically so the stop flag is observed promptly
    setsockopt(s_dns_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    s_dns_stop.store(false, std::memory_order_relaxed);
    if (xTaskCreate(CaptiveDnsTask, "captive_dns", 3072, nullptr, 5, &s_dns_task) != pdPASS) {
        ESP_LOGW(kTag, "Captive DNS task create failed");
        close(s_dns_socket);
        s_dns_socket = -1;
        s_dns_task = nullptr;
    }
}

void StopCaptiveDns()
{
    // The task observes the flag on its next recv timeout (~1s), closes the socket, and self-deletes.
    s_dns_stop.store(true, std::memory_order_relaxed);
}

esp_err_t HandleCaptivePortalRedirect(httpd_req_t* request, httpd_err_code_t)
{
    httpd_resp_set_status(request, "302 Found");
    httpd_resp_set_hdr(request, "Location", kApRedirectUrl);
    return httpd_resp_send(request, "", 0);
}

esp_err_t SendEmbeddedAsset(httpd_req_t* request, const uint8_t* start, const uint8_t* end,
                            const char* content_type)
{
    httpd_resp_set_status(request, HTTPD_200);
    httpd_resp_set_type(request, content_type);
    const ssize_t length = end - start;
    return httpd_resp_send(request, reinterpret_cast<const char*>(start),
                           length > 0 ? length : 0);
}

esp_err_t HandlePortalRoot(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, kIndexHtmlStart, kIndexHtmlEnd, "text/html; charset=utf-8");
}

esp_err_t HandlePortalIndexJs(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, kIndexJsStart, kIndexJsEnd,
                             "application/javascript; charset=utf-8");
}

esp_err_t HandlePortalIndexCss(httpd_req_t* request)
{
    return SendEmbeddedAsset(request, kIndexCssStart, kIndexCssEnd, "text/css; charset=utf-8");
}

esp_err_t HandlePortalStatus(httpd_req_t* request)
{
    const UiState ui_state = GetUiState();
    const ScanSnapshot snapshot = GetScanSnapshot();
    return SendJsonResponse(request, 200,
                            BuildStatusJson(ui_state, &snapshot, true,
                                            ui_state.connected ? "Connected" : "Not connected",
                                            true));
}

// The portal's first request of a scan carries `fresh=1`: it starts a new scan unless one is
// running, instead of answering with the last finished one (notas-voz: the Scan button
// otherwise never scanned again, so a network switched on later, such as a phone hotspot,
// never showed up). The polls that follow omit it and read the result.
bool PortalScanRequestsFresh(httpd_req_t* request)
{
    char query[32] = {};
    char value[8] = {};
    return httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
           httpd_query_key_value(query, "fresh", value, sizeof(value)) == ESP_OK &&
           std::strcmp(value, "1") == 0;
}

esp_err_t HandlePortalScan(httpd_req_t* request)
{
    const UiState ui_state = GetUiState();
    const ScanSnapshot snapshot = GetScanSnapshot();
    if (snapshot.state != ScanState::kRunning && PortalScanRequestsFresh(request)) {
        if (!StartNetworkScan()) {
            return SendJsonResponse(request, 500,
                                    BuildStatusJson(ui_state, nullptr, true, "Scan failed", false));
        }
        const UiState running_ui_state = GetUiState();
        const ScanSnapshot running_snapshot = GetScanSnapshot();
        return SendJsonResponse(request, 200,
                                BuildStatusJson(running_ui_state, &running_snapshot, true,
                                                "Scanning for networks", true));
    }
    if (snapshot.state == ScanState::kRunning) {
        return SendJsonResponse(request, 200,
                                BuildStatusJson(ui_state, &snapshot, true,
                                                "Scanning for networks", true));
    }
    if (snapshot.state == ScanState::kComplete) {
        return SendJsonResponse(request, 200,
                                BuildStatusJson(ui_state, &snapshot, true,
                                                "Network scan complete", true));
    }
    if (!StartNetworkScan()) {
        return SendJsonResponse(request, 500,
                                BuildStatusJson(ui_state, nullptr, true,
                                                "Scan failed", false));
    }
    const UiState running_ui_state = GetUiState();
    const ScanSnapshot running_snapshot = GetScanSnapshot();
    return SendJsonResponse(request, 200,
                            BuildStatusJson(running_ui_state, &running_snapshot, true,
                                            "Scanning for networks", true));
}

esp_err_t HandlePortalConfigure(httpd_req_t* request)
{
    if (request == nullptr ||
        request->content_len <= 0 ||
        request->content_len > static_cast<int>(kMaxPortalPayloadLen)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Invalid Wi-Fi configuration payload");
        return SendJsonResponse(request, 400, root);
    }

    const std::string body = ReadRequestBody(request);
    std::string ssid;
    std::string password;
    if (!body.empty() && body.front() == '{') {
        cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
        if (root == nullptr) {
            cJSON* error = cJSON_CreateObject();
            cJSON_AddBoolToObject(error, "success", false);
            cJSON_AddStringToObject(error, "message", "Invalid JSON body");
            return SendJsonResponse(request, 400, error);
        }
        cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(root, "ssid");
        cJSON* password_item = cJSON_GetObjectItemCaseSensitive(root, "password");
        if (cJSON_IsString(ssid_item) && ssid_item->valuestring != nullptr) {
            ssid = ssid_item->valuestring;
        }
        if (cJSON_IsString(password_item) && password_item->valuestring != nullptr) {
            password = password_item->valuestring;
        }
        cJSON_Delete(root);
    } else {
        char ssid_buffer[65] = {};
        char password_buffer[65] = {};
        if (httpd_query_key_value(body.c_str(), "ssid", ssid_buffer, sizeof(ssid_buffer)) ==
            ESP_OK) {
            ssid = UrlDecode(ssid_buffer);
        }
        httpd_query_key_value(body.c_str(), "password", password_buffer,
                              sizeof(password_buffer));
        password = UrlDecode(password_buffer);
    }

    if (ssid.empty()) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "SSID required");
        return SendJsonResponse(request, 400, root);
    }

    if (!ConnectToNetwork(ssid, password, true, kPortalConnectDelayMs)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Failed to start Wi-Fi connection");
        return SendJsonResponse(request, 500, root);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    const std::string message =
        "Connecting to " + ssid +
        ". Wi-Fi is restarting; wait ~30-60 s and reload this page if it stops responding.";
    cJSON_AddStringToObject(root, "message", message.c_str());
    cJSON_AddStringToObject(root, "ssid", ssid.c_str());
    return SendJsonResponse(request, 200, root);
}

esp_err_t HandlePortalDisconnect(httpd_req_t* request)
{
    const bool was_connected = IsConnected();
    const UiState previous = GetUiState();
    if (!DisconnectFromNetwork(true)) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "success", false);
        cJSON_AddStringToObject(root, "message", "Failed to disconnect Wi-Fi");
        return SendJsonResponse(request, 500, root);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    const std::string message =
        previous.ssid.empty()
            ? "Not connected; saved networks kept"
            : (was_connected ? "Disconnected and forgot " : "Forgot ") + previous.ssid;
    cJSON_AddStringToObject(root, "message", message.c_str());
    return SendJsonResponse(request, 200, root);
}

// notas-voz: forgets one saved network ({"ssid": "..."}). Forgetting the network in use
// moves to the strongest remaining one, or disconnects when none is left.
esp_err_t HandlePortalForget(httpd_req_t* request)
{
    std::string ssid;
    if (request != nullptr && request->content_len > 0 &&
        request->content_len <= static_cast<int>(kMaxPortalPayloadLen)) {
        const std::string body = ReadRequestBody(request);
        cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
        const cJSON* ssid_item = cJSON_GetObjectItemCaseSensitive(root, "ssid");
        if (cJSON_IsString(ssid_item) && ssid_item->valuestring != nullptr) {
            ssid = ssid_item->valuestring;
        }
        cJSON_Delete(root);
    }

    const bool forgotten = !ssid.empty() && ForgetNetwork(ssid);
    const std::string message = ssid.empty() ? "SSID required"
                                : forgotten  ? "Forgot " + ssid
                                             : ssid + " is not saved";
    return SendJsonResponse(request, forgotten ? 200 : 400,
                            BuildStatusJson(GetUiState(), nullptr, false, message.c_str(),
                                            forgotten));
}

void StartConfigPortal()
{
    if (s_portal_server != nullptr) {
        return;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    // Root + WiFi API (scan/configure/status/disconnect) + portal assets (index.js/index.css) plus
    // the timezone_service and local_ai_service portal routes registered via the registrar below.
    config.max_uri_handlers = 24;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_portal_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start Wi-Fi backend: %s", esp_err_to_name(err));
        s_portal_server = nullptr;
        return;
    }

    httpd_uri_t root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = HandlePortalRoot,
        .user_ctx = nullptr,
    };
    httpd_uri_t scan = {
        .uri = kPortalApiScanUri,
        .method = HTTP_GET,
        .handler = HandlePortalScan,
        .user_ctx = nullptr,
    };
    httpd_uri_t configure = {
        .uri = kPortalApiConfigureUri,
        .method = HTTP_POST,
        .handler = HandlePortalConfigure,
        .user_ctx = nullptr,
    };
    httpd_uri_t status = {
        .uri = kPortalApiStatusUri,
        .method = HTTP_GET,
        .handler = HandlePortalStatus,
        .user_ctx = nullptr,
    };
    httpd_uri_t disconnect = {
        .uri = kPortalApiDisconnectUri,
        .method = HTTP_POST,
        .handler = HandlePortalDisconnect,
        .user_ctx = nullptr,
    };
    httpd_uri_t forget = {
        .uri = kPortalApiForgetUri,
        .method = HTTP_POST,
        .handler = HandlePortalForget,
        .user_ctx = nullptr,
    };
    httpd_uri_t index_js = {
        .uri = kPortalIndexJsUri,
        .method = HTTP_GET,
        .handler = HandlePortalIndexJs,
        .user_ctx = nullptr,
    };
    httpd_uri_t index_css = {
        .uri = kPortalIndexCssUri,
        .method = HTTP_GET,
        .handler = HandlePortalIndexCss,
        .user_ctx = nullptr,
    };

    if (RegisterRoute(s_portal_server, &root) != ESP_OK ||
        RegisterRoute(s_portal_server, &scan) != ESP_OK ||
        RegisterRoute(s_portal_server, &configure) != ESP_OK ||
        RegisterRoute(s_portal_server, &status) != ESP_OK ||
        RegisterRoute(s_portal_server, &disconnect) != ESP_OK ||
        RegisterRoute(s_portal_server, &forget) != ESP_OK ||
        RegisterRoute(s_portal_server, &index_js) != ESP_OK ||
        RegisterRoute(s_portal_server, &index_css) != ESP_OK) {
        StopConfigPortal();
        return;
    }

    // Make it a real captive portal: redirect any unrecognised request (OS connectivity probes,
    // unknown hosts resolved to us by the DNS server below) to the portal root.
    httpd_register_err_handler(s_portal_server, HTTPD_404_NOT_FOUND, HandleCaptivePortalRedirect);
    StartCaptiveDns();

    PortalRouteRegistrar registrar = nullptr;
    void* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        registrar = s_portal_registrar;
        context = s_portal_registrar_context;
    }
    if (registrar != nullptr) {
        registrar(s_portal_server, context);
    }

    ESP_LOGI(kTag, "Wi-Fi backend active at %s", GetUiState().ap_url.c_str());
}

void HandleWifiEvent(int32_t event_id, void* event_data);
void HandleIpEvent(int32_t event_id, void* event_data);
void StartStationAttempt(bool allow_ap_fallback);
void TransitionWorker(void*);

void OnWifiEvent(void* arg, esp_event_base_t base, int32_t event_id, void* event_data)
{
    (void)arg;
    (void)base;
    HandleWifiEvent(event_id, event_data);
}

void OnIpEvent(void* arg, esp_event_base_t base, int32_t event_id, void* event_data)
{
    (void)arg;
    (void)base;
    HandleIpEvent(event_id, event_data);
}

void OnWifiConnectTimeout(void* arg)
{
    (void)arg;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_ip_address.clear();
        s_rssi = 0;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
        err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kTag, "esp_wifi_disconnect after timeout failed: %s", esp_err_to_name(err));
    }

    ESP_LOGW(kTag, "Wi-Fi connect timeout");
    Notify(State::kDisconnected, "CONNECT TIMEOUT");
}

void InitializeStack()
{
    if (s_stack_initialized) {
        return;
    }

    CheckOrAbort(esp_netif_init(), "esp_netif_init");
    CheckOrAbort(esp_event_loop_create_default(), "esp_event_loop_create_default");

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t wifi_init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        OnWifiEvent, nullptr,
                                                        &s_wifi_event_handler));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        OnIpEvent, nullptr,
                                                        &s_ip_event_handler));
    UpdateAccessPointIdentity();
    s_stack_initialized = true;
}

bool QueueTransition(TransitionRequest request)
{
    // A new radio transition supersedes a pending deferred connect; a scan does not,
    // or opening the Wi-Fi page would silently drop the portal's connect request.
    if (s_deferred_transition_timer != nullptr && request != TransitionRequest::kStartScan) {
        (void)esp_timer_stop(s_deferred_transition_timer);
    }
    if (s_transition_queue == nullptr) {
        return false;
    }
    if (xQueueSend(s_transition_queue, &request, 0) != pdPASS) {
        ESP_LOGW(kTag, "Wi-Fi transition queue full");
        return false;
    }
    return true;
}

void OnDeferredTransitionTimer(void*)
{
    TransitionRequest request = TransitionRequest::kStartStation;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        request = s_deferred_transition_request;
    }
    (void)QueueTransition(request);
}

// Queues a transition to fire after `delay_ms`. Used where the caller must finish
// writing an HTTP response before the transition tears the radio down.
bool QueueTransitionAfterMs(TransitionRequest request, uint32_t delay_ms)
{
    if (s_deferred_transition_timer == nullptr) {
        return QueueTransition(request);
    }
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_deferred_transition_request = request;
    }
    // Restart the window so the newest request wins over an earlier pending one.
    (void)esp_timer_stop(s_deferred_transition_timer);
    const esp_err_t err =
        esp_timer_start_once(s_deferred_transition_timer, static_cast<uint64_t>(delay_ms) * 1000ULL);
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Deferred Wi-Fi transition scheduling failed: %s", esp_err_to_name(err));
        return QueueTransition(request);
    }
    ESP_LOGI(kTag, "Wi-Fi transition deferred %u ms", static_cast<unsigned>(delay_ms));
    return true;
}

// Ends a scan the driver will never report on, and returns whether there was one.
//
// esp_wifi_stop() and esp_wifi_connect() both abort a running scan silently -- no
// WIFI_EVENT_SCAN_DONE follows -- so every path that tears the station down has to
// resolve the scan itself. HandleScanDoneEvent used to be the only thing that could
// leave ScanState::kRunning, which is why an aborted scan wedged the service until
// reboot: StartNetworkScan's "already running" guard then dropped every later request.
bool ResolveInFlightScan(esp_err_t reason)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (s_scan_snapshot.state != ScanState::kRunning) {
            return false;
        }
        s_scan_snapshot.state = ScanState::kFailed;
        s_scan_snapshot.last_error = reason;
        s_scan_snapshot.networks.clear();
    }

    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
    }
    ESP_LOGW(kTag, "Network scan aborted: %s", esp_err_to_name(reason));
    Notify(State::kScanFailed, "SCAN_FAILED");
    return true;
}

void OnScanTimeout(void* arg)
{
    (void)arg;
    if (ResolveInFlightScan(ESP_ERR_TIMEOUT)) {
        ESP_LOGW(kTag, "Network scan timed out without a SCAN_DONE event");
    }
}

void StopWifiNow()
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    StopConfigPortal();
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_access_point_mode = false;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_rssi = 0;
    }

    if (s_stack_initialized) {
        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_ERROR_CHECK(err);
        }
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
    }
    Notify(State::kIdle);
}

void EnterAccessPointModeNow()
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    InitializeStack();
    UpdateAccessPointIdentity();
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");

    if (!GetUiState().wifi_enabled) {
        StopWifiNow();
        return;
    }

    ReloadSavedCredentials();

    Credentials credentials;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        credentials = ResolveStationCredentialsLocked();
    }
    if (credentials.valid()) {
        StartStationAttempt(false);
        return;
    }

    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_access_point_mode = true;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_rssi = 0;
        ap_ssid = s_ap_ssid;
    }

    wifi_config_t config = {};
    ConfigureAccessPointConfig(ap_ssid, 0, &config);

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    LogInternalHeap("Before AP start");
    ESP_ERROR_CHECK(esp_wifi_start());

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
        s_ap_url = IpInfoToUrl(s_ap_netif);
    }

    StartConfigPortal();
    Notify(State::kAccessPointMode, GetUiState().ap_ssid);
}

void StartStationAttempt(bool allow_ap_fallback)
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    InitializeStack();
    ReloadSavedCredentials();

    if (!GetUiState().wifi_enabled) {
        StopWifiNow();
        return;
    }

    Credentials credentials;
    bool access_point_mode = false;
    bool pinned_choice = false;
    std::vector<Credentials> saved_networks;
    std::string ap_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        credentials = ResolveStationCredentialsLocked();
        access_point_mode = s_access_point_mode;
        pinned_choice = s_pinned_choice;
        saved_networks = s_saved_networks;
        ap_ssid = s_ap_ssid;
    }
    if (!credentials.valid()) {
        if (allow_ap_fallback) {
            ESP_LOGI(kTag, "No station credentials; entering AP setup mode");
            EnterAccessPointModeNow();
            return;
        }

        if (!access_point_mode) {
            StopConfigPortal();
        }
        CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_suppress_disconnect_event = true;
            s_connect_timer_active = false;
            s_reconnecting = false;
            s_connected = false;
            s_current_ssid.clear();
            s_ip_address.clear();
            s_rssi = 0;
        }

        esp_err_t err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_ERROR_CHECK(err);
        }
        ESP_ERROR_CHECK(esp_wifi_set_mode(access_point_mode ? WIFI_MODE_AP : WIFI_MODE_STA));
        if (access_point_mode) {
            wifi_config_t ap_config = {};
            ConfigureAccessPointConfig(ap_ssid, 0, &ap_config);
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
        }
        LogInternalHeap("Before Wi-Fi start");
        ESP_ERROR_CHECK(esp_wifi_start());

        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_suppress_disconnect_event = false;
            if (access_point_mode) {
                s_ap_url = IpInfoToUrl(s_ap_netif);
            }
        }

        if (access_point_mode) {
            StartConfigPortal();
            Notify(State::kAccessPointMode, ap_ssid);
        } else {
            Notify(State::kDisconnected, "NO_CREDENTIALS");
        }
        return;
    }

    if (!access_point_mode) {
        StopConfigPortal();
    }
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_active_credentials = credentials;
        s_current_ssid = credentials.ssid;
        s_ip_address.clear();
        s_rssi = 0;
    }

    wifi_config_t station_config = {};
    ConfigureStationConfig(credentials, &station_config);
    wifi_config_t ap_config = {};
    if (access_point_mode) {
        // Park the AP on the router's channel so phones already on the portal AP do not
        // get dropped by a channel hop when the station association lands.
        ConfigureAccessPointConfig(ap_ssid, ScannedChannelForSsid(credentials.ssid), &ap_config);
    }

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_ERROR_CHECK(err);
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(access_point_mode ? WIFI_MODE_APSTA : WIFI_MODE_STA));
    if (access_point_mode) {
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station_config));
    LogInternalHeap(access_point_mode ? "Before AP+STA start" : "Before STA start");
    ESP_ERROR_CHECK(esp_wifi_start());

    // notas-voz: with several saved networks, an automatic attempt (boot, reconnect, wake)
    // joins the strongest one in range. A network the user just chose is used as is, and
    // setup mode skips the scan so the AP does not leave its channel under the phone.
    if (!pinned_choice && !access_point_mode && saved_networks.size() > 1) {
        const Credentials chosen = ChooseStrongestSavedNetwork(saved_networks, credentials);
        if (chosen.ssid != credentials.ssid) {
            credentials = chosen;
            ConfigureStationConfig(credentials, &station_config);
            ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station_config));
        }
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_active_credentials = credentials;
        s_current_ssid = credentials.ssid;
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
        s_connect_timer_active = true;
        if (access_point_mode) {
            s_ap_url = IpInfoToUrl(s_ap_netif);
        }
    }

    if (access_point_mode) {
        StartConfigPortal();
    }
    Notify(State::kConnecting, credentials.ssid);
    ESP_ERROR_CHECK(esp_timer_start_once(s_connect_timer, kConnectTimeoutSec * 1000000ULL));
    ESP_ERROR_CHECK(esp_wifi_connect());
}

void DisconnectStationNow(bool clear_saved_credentials)
{
    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        // A user-initiated disconnect must not be undone by the reconnect loop. Standing
        // the loop down here is deterministic; s_suppress_disconnect_event alone is not,
        // since STA_DISCONNECTED is delivered asynchronously on the event loop task.
        s_reconnect_suspended = true;
        s_reconnect_attempts = 0;
    }

    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
        err != ESP_ERR_WIFI_CONN) {
        ESP_LOGW(kTag, "esp_wifi_disconnect failed: %s", esp_err_to_name(err));
    }

    std::string current_ssid;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        current_ssid = s_active_credentials.valid() ? s_active_credentials.ssid : s_current_ssid;
        s_connected = false;
        s_current_ssid.clear();
        s_ip_address.clear();
        s_rssi = 0;
        s_active_credentials = {};
        s_persist_active_credentials_on_success = false;
        s_pinned_choice = false;
        s_suppress_disconnect_event = false;
    }

    // notas-voz: "disconnect and clear" forgets this network only, not every saved one.
    if (clear_saved_credentials && !current_ssid.empty()) {
        (void)RemoveSavedNetwork(current_ssid);
    }
    Notify(State::kDisconnected, clear_saved_credentials ? "DISCONNECTED" : "DISCONNECTED_TEMP");
}

// Runs on the transition worker so a scan can never interleave with the stop/start/connect
// of a reconnect cycle. StartNetworkScan has already suspended the reconnect loop and put
// the snapshot in kRunning; this only does the radio work.
void StartNetworkScanNow()
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (s_scan_snapshot.state != ScanState::kRunning) {
            // Resolved while queued (watchdog, or a teardown that ran first) -- nobody is
            // waiting on this scan any more.
            ESP_LOGI(kTag, "Queued network scan is stale; skipping");
            return;
        }
    }

    InitializeStack();

    const UiState state = GetUiState();

    // Break out of an in-flight association, but only when there is not an established
    // one. esp_wifi_scan_start() is rejected with ESP_ERR_WIFI_STATE while the station is
    // *connecting* -- the state an out-of-range device with saved credentials sits in
    // permanently -- but scanning while *connected* is fine. Disconnecting regardless
    // dropped a live link every time the Wi-Fi page was opened, since entry always starts
    // a scan.
    esp_err_t err = ESP_OK;
    if (!state.connected) {
        err = esp_wifi_disconnect();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED &&
            err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(kTag, "esp_wifi_disconnect before scan failed: %s", esp_err_to_name(err));
        }
    }

    const wifi_mode_t desired_mode = state.access_point_mode ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    wifi_mode_t current_mode = WIFI_MODE_NULL;
    err = esp_wifi_get_mode(&current_mode);
    if (err != ESP_OK) {
        ResolveInFlightScan(err);
        return;
    }

    if (current_mode != desired_mode) {
        err = esp_wifi_stop();
        if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_STARTED) {
            ResolveInFlightScan(err);
            return;
        }
        err = esp_wifi_set_mode(desired_mode);
        if (err != ESP_OK) {
            ResolveInFlightScan(err);
            return;
        }
        if (desired_mode == WIFI_MODE_APSTA) {
            wifi_config_t ap_config = {};
            ConfigureAccessPointConfig(state.ap_ssid, ScannedChannelForSsid(state.ssid), &ap_config);
            err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
            if (err != ESP_OK) {
                ResolveInFlightScan(err);
                return;
            }
        }
    }

    err = esp_wifi_start();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ResolveInFlightScan(err);
        return;
    }

    wifi_scan_config_t scan_config = {};
    scan_config.ssid = nullptr;
    scan_config.bssid = nullptr;
    scan_config.channel = 0;
    scan_config.show_hidden = false;
    scan_config.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    scan_config.scan_time.active.min = 30;
    scan_config.scan_time.active.max = 80;
    scan_config.home_chan_dwell_time = 30;

    // Hold the scan off while the panel is mid-refresh; see ScanDeferProvider. Capped so a
    // stuck or very slow refresh delays the scan rather than losing it.
    {
        ScanDeferProvider defer_provider = nullptr;
        void* defer_context = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            defer_provider = s_scan_defer_provider;
            defer_context = s_scan_defer_context;
        }
        if (defer_provider != nullptr) {
            int polls = 0;
            // Phase 1: let a just-requested refresh actually begin.
            const int start_polls = kScanDeferStartMs / kScanDeferPollMs;
            while (polls < start_polls && !defer_provider(defer_context)) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferPollMs));
                ++polls;
            }
            // Phase 2: let it finish painting before the radio goes on air.
            const int max_polls = kScanDeferMaxMs / kScanDeferPollMs;
            while (polls < max_polls && defer_provider(defer_context)) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferPollMs));
                ++polls;
            }
            if (polls > 0) {
                vTaskDelay(pdMS_TO_TICKS(kScanDeferSettleMs));
                ESP_LOGI(kTag, "Scan deferred %d ms for the display",
                         polls * kScanDeferPollMs + kScanDeferSettleMs);
            }
        }
    }

    for (int attempt = 0; attempt < kScanStartAttempts; ++attempt) {
        err = esp_wifi_scan_start(&scan_config, false);
        if (err != ESP_ERR_WIFI_STATE) {
            break;
        }
        ESP_LOGI(kTag, "Scan start deferred; station still busy (attempt %d/%d)",
                 attempt + 1, kScanStartAttempts);
        vTaskDelay(pdMS_TO_TICKS(kScanStartRetryDelayMs));
    }

    if (err != ESP_OK) {
        ResolveInFlightScan(err);
        return;
    }

    ESP_LOGI(kTag, "Network scan started");
}

void HandleTransitionRequest(TransitionRequest request)
{
    switch (request) {
        case TransitionRequest::kStartScan:
            StartNetworkScanNow();
            break;
        case TransitionRequest::kStart:
#if CONFIG_FOLLOWUP_WIFI_START_IN_AP_MODE
            EnterAccessPointModeNow();
#else
            StartStationAttempt(true);
#endif
            break;
        case TransitionRequest::kStartStation:
            StartStationAttempt(false);
            break;
        case TransitionRequest::kEnterAccessPoint:
            EnterAccessPointModeNow();
            break;
        case TransitionRequest::kDisableAccessPoint:
            StartStationAttempt(false);
            break;
        case TransitionRequest::kDisconnectStation:
            DisconnectStationNow(s_clear_saved_credentials_on_disconnect);
            break;
        case TransitionRequest::kStopWifi:
            StopWifiNow();
            break;
    }
}

void TransitionWorker(void*)
{
    TransitionRequest request = TransitionRequest::kStopWifi;
    while (true) {
        if (xQueueReceive(s_transition_queue, &request, portMAX_DELAY) == pdTRUE) {
            HandleTransitionRequest(request);
        }
    }
}

void HandleScanDoneEvent(void* event_data)
{
    if (IsSelectionScanEvent()) {
        ESP_LOGD(kTag, "SCAN_DONE of the saved-network scan; left to the selection");
        return;
    }
    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
    }

    auto* event = static_cast<wifi_event_sta_scan_done_t*>(event_data);
    uint16_t ap_count = 0;
    esp_err_t status = esp_wifi_scan_get_ap_num(&ap_count);
    if (status != ESP_OK) {
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            s_scan_snapshot.state = ScanState::kFailed;
            s_scan_snapshot.last_error = status;
            s_scan_snapshot.networks.clear();
        }
        Notify(State::kScanFailed, "SCAN_FAILED");
        return;
    }

    std::vector<wifi_ap_record_t> raw_records(ap_count);
    if (ap_count > 0) {
        uint16_t count_to_copy = ap_count;
        status = esp_wifi_scan_get_ap_records(&count_to_copy, raw_records.data());
        if (status != ESP_OK) {
            {
                std::lock_guard<std::mutex> lock(s_state_mutex);
                s_scan_snapshot.state = ScanState::kFailed;
                s_scan_snapshot.last_error = status;
                s_scan_snapshot.networks.clear();
            }
            Notify(State::kScanFailed, "SCAN_FAILED");
            return;
        }
        ap_count = count_to_copy;
    }

    std::vector<ScannedNetwork> networks;
    networks.reserve(ap_count);
    for (uint16_t index = 0; index < ap_count; ++index) {
        const wifi_ap_record_t& record = raw_records[index];
        if (record.ssid[0] == '\0') {
            continue;
        }
        ESP_LOGI(kTag, "Scan: ssid=%s ch=%u rssi=%d auth=%d pairwise=%d group=%d",
                 reinterpret_cast<const char*>(record.ssid), record.primary, record.rssi,
                 record.authmode, record.pairwise_cipher, record.group_cipher);
        networks.push_back({
            .ssid = std::string(reinterpret_cast<const char*>(record.ssid)),
            .rssi = record.rssi,
            .auth_mode = record.authmode,
            .primary = record.primary,
        });
    }

    const bool success = event != nullptr && event->status == 0;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_scan_snapshot.state = success ? ScanState::kComplete : ScanState::kFailed;
        s_scan_snapshot.last_error = success ? ESP_OK : ESP_FAIL;
        s_scan_snapshot.networks = std::move(networks);
    }
    Notify(success ? State::kScanCompleted : State::kScanFailed,
           success ? "NETWORK_SCAN_COMPLETE" : "SCAN_FAILED");
}

void HandleWifiEvent(int32_t event_id, void* event_data)
{
    if (event_id == WIFI_EVENT_SCAN_DONE) {
        HandleScanDoneEvent(event_data);
        return;
    }

    if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        auto* event = static_cast<wifi_event_sta_disconnected_t*>(event_data);
        bool suppress = false;
        bool should_reconnect = false;
        bool attempts_exhausted = false;
        int attempt = 0;
        std::string reconnect_ssid;
        {
            std::lock_guard<std::mutex> lock(s_state_mutex);
            suppress = s_suppress_disconnect_event;
            if (!suppress) {
                s_connected = false;
                s_ip_address.clear();
                s_rssi = 0;
                const Credentials credentials = ResolveStationCredentialsLocked();
                const bool eligible = s_wifi_enabled && credentials.valid() &&
                                      !s_reconnecting && !s_reconnect_suspended;
                if (eligible && s_reconnect_attempts >= kMaxReconnectAttempts) {
                    // Out of range the AP is simply not there, so retrying forever only
                    // burns the radio. Stand down and wait for user intent -- a connect,
                    // a scan, or a Wi-Fi toggle -- to re-arm the loop.
                    s_reconnect_suspended = true;
                    s_pinned_choice = false;
                    attempts_exhausted = true;
                } else if (eligible) {
                    ++s_reconnect_attempts;
                    should_reconnect = true;
                    s_reconnecting = true;
                }
                attempt = s_reconnect_attempts;
                reconnect_ssid = credentials.ssid;
            }
        }

        if (!suppress) {
            Notify(State::kDisconnected,
                   attempts_exhausted
                       ? "RECONNECT_EXHAUSTED"
                       : (event != nullptr ? DisconnectReasonToString(event->reason)
                                           : "DISCONNECTED"));
            if (attempts_exhausted) {
                ESP_LOGW(kTag,
                         "Wi-Fi reconnect gave up after %d attempts to ssid=%s; waiting "
                         "for a scan, connect or Wi-Fi toggle",
                         kMaxReconnectAttempts,
                         reconnect_ssid.empty() ? "<unknown>" : reconnect_ssid.c_str());
            } else if (should_reconnect) {
                ESP_LOGI(kTag,
                         "Wi-Fi disconnected (reason=%d); scheduling reconnect %d/%d to ssid=%s",
                         event != nullptr ? event->reason : -1,
                         attempt, kMaxReconnectAttempts,
                         reconnect_ssid.empty() ? "<unknown>" : reconnect_ssid.c_str());
                if (!QueueTransition(TransitionRequest::kStartStation)) {
                    std::lock_guard<std::mutex> lock(s_state_mutex);
                    s_reconnecting = false;
                    ESP_LOGW(kTag, "Wi-Fi reconnect queue request failed");
                }
            }
        }
    }
}

void HandleIpEvent(int32_t event_id, void* event_data)
{
    if (event_id != IP_EVENT_STA_GOT_IP || event_data == nullptr) {
        return;
    }

    auto* event = static_cast<ip_event_got_ip_t*>(event_data);
    char ip_address[32] = {};
    std::snprintf(ip_address, sizeof(ip_address), IPSTR, IP2STR(&event->ip_info.ip));

    int rssi = 0;
    wifi_ap_record_t ap_info = {};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    Credentials credentials_to_persist = {};
    bool persist_credentials = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
        s_connected = true;
        s_ip_address = ip_address;
        s_rssi = rssi;
        if (s_active_credentials.valid()) {
            // Save a network the user asked for, and move a saved one that just connected
            // to the front, so the most recently used is tried when none is heard.
            const bool saved = std::any_of(
                s_saved_networks.begin(), s_saved_networks.end(),
                [](const Credentials& network) { return network.ssid == s_active_credentials.ssid; });
            const bool most_recent = !s_saved_networks.empty() &&
                                     s_saved_networks.front().ssid == s_active_credentials.ssid &&
                                     s_saved_networks.front().password ==
                                         s_active_credentials.password;
            if (s_persist_active_credentials_on_success || (saved && !most_recent)) {
                credentials_to_persist = s_active_credentials;
                persist_credentials = true;
            }
        }
        s_persist_active_credentials_on_success = false;
        s_pinned_choice = false;
    }

    if (persist_credentials) {
        if (!RememberNetwork(credentials_to_persist)) {
            ESP_LOGW(kTag, "Connected but failed to persist Wi-Fi credentials");
        }
    }

    Notify(State::kConnected, ip_address);
}

}  // namespace

esp_err_t Init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_timer_create_args_t timer_args = {
        .callback = OnWifiConnectTimeout,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_connect_timer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_connect_timer));

    esp_timer_create_args_t scan_timer_args = {
        .callback = OnScanTimeout,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_scan_timer",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&scan_timer_args, &s_scan_timeout_timer));

    esp_timer_create_args_t deferred_transition_timer_args = {
        .callback = OnDeferredTransitionTimer,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "wifi_deferred_transition",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(
        esp_timer_create(&deferred_transition_timer_args, &s_deferred_transition_timer));

    s_transition_queue = xQueueCreate(kTransitionQueueDepth, sizeof(TransitionRequest));
    if (s_transition_queue == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(TransitionWorker,
                                "wifi_transition",
                                kTransitionTaskStackWords,
                                nullptr,
                                followup_task_config::kPriorityWifiTransition,
                                &s_transition_task,
                                followup_task_config::kSystemCore) != pdPASS) {
        s_transition_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(CallbackTask,
                                "wifi_callbacks",
                                kCallbackTaskStackWords,
                                nullptr,
                                followup_task_config::kPriorityWifiCallbacks,
                                &s_callback_task,
                                followup_task_config::kSystemCore) != pdPASS) {
        s_callback_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    ReloadSavedCredentials();
    LoadOrCreateApPassword();
    s_initialized = true;
    ESP_LOGI(kTag, "Wi-Fi service initialized");
    return ESP_OK;
}

void Start()
{
    if (!s_initialized && Init() != ESP_OK) {
        return;
    }
    QueueTransition(TransitionRequest::kStart);
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_callback_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

void SetScanDeferProvider(ScanDeferProvider provider, void* context)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_scan_defer_provider = provider;
    s_scan_defer_context = context;
}

void SetPortalRouteRegistrar(PortalRouteRegistrar registrar, void* context)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    s_portal_registrar = registrar;
    s_portal_registrar_context = context;
}

void SetWifiEnabled(bool enabled)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_wifi_enabled = enabled;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
        s_pinned_choice = false;
    }
    QueueTransition(enabled ? TransitionRequest::kStart : TransitionRequest::kStopWifi);
}

void SetAccessPointEnabled(bool enabled)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_access_point_mode = enabled;
        if (enabled) {
            s_wifi_enabled = true;
        }
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
    }
    QueueTransition(enabled ? TransitionRequest::kEnterAccessPoint
                            : TransitionRequest::kDisableAccessPoint);
}

void EnterAccessPointMode()
{
    SetAccessPointEnabled(true);
}

bool ConnectToNetwork(const std::string& ssid, const std::string& password, bool save_on_success,
                      uint32_t start_delay_ms)
{
    if (ssid.empty() || ssid.size() >= 65 || password.size() >= 65) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        // An empty password for a saved network means "use the saved one", so a known
        // network can be joined from the device or the console without retyping it.
        std::string effective_password = password;
        if (effective_password.empty()) {
            for (const Credentials& network : s_saved_networks) {
                if (network.ssid == ssid) {
                    effective_password = network.password;
                    break;
                }
            }
        }
        s_wifi_enabled = true;
        s_active_credentials = {.ssid = ssid, .password = effective_password};
        s_pinned_choice = true;
        s_persist_active_credentials_on_success = save_on_success;
        s_current_ssid = ssid;
        s_reconnect_attempts = 0;
        s_reconnect_suspended = false;
    }

    // The captive portal passes a delay so its HTTP response reaches the phone before
    // the transition's esp_wifi_stop() drops the AP it is riding on.
    return start_delay_ms > 0 ? QueueTransitionAfterMs(TransitionRequest::kStartStation,
                                                      start_delay_ms)
                              : QueueTransition(TransitionRequest::kStartStation);
}

bool DisconnectFromNetwork(bool clear_saved_credentials)
{
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_clear_saved_credentials_on_disconnect = clear_saved_credentials;
    }
    return QueueTransition(TransitionRequest::kDisconnectStation);
}

bool StartNetworkScan()
{
    InitializeStack();
    bool preempt_connection = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_wifi_enabled) {
            return false;
        }
        if (s_scan_snapshot.state == ScanState::kRunning) {
            // Already scanning; that scan is the answer to this request.
            return true;
        }

        // Preempt the reconnect loop only when we are NOT associated. A scan runs fine
        // against a live connection -- esp_wifi_scan_start is rejected for "connecting",
        // not "connected" -- and the Wi-Fi page starts a scan on every entry, so standing
        // the loop down unconditionally tore down a perfectly good link just for opening
        // the page. When we are mid-connect the loop does have to stand down, because
        // esp_wifi_connect aborts a running scan without ever delivering SCAN_DONE. It
        // stays down until the user connects or toggles Wi-Fi; associating re-arms it.
        preempt_connection = !s_connected;
        if (preempt_connection) {
            s_reconnect_suspended = true;
            s_reconnecting = false;
        }
        s_scan_snapshot.state = ScanState::kRunning;
        s_scan_snapshot.last_error = ESP_OK;
        s_scan_snapshot.networks.clear();
    }

    // Only drop the pending connect deadline when the scan is going to tear the
    // association down; an established link keeps its timer state untouched.
    if (preempt_connection) {
        CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connect_timer_active = false;
    }

    if (s_scan_timeout_timer != nullptr) {
        CheckOrAbort(esp_timer_stop(s_scan_timeout_timer), "esp_timer_stop");
        const esp_err_t timer_err = esp_timer_start_once(s_scan_timeout_timer, kScanTimeoutUs);
        if (timer_err != ESP_OK) {
            ESP_LOGW(kTag, "Scan watchdog arm failed: %s", esp_err_to_name(timer_err));
        }
    }

    if (!QueueTransition(TransitionRequest::kStartScan)) {
        ResolveInFlightScan(ESP_ERR_NO_MEM);
        return false;
    }

    Notify(State::kScanning, "NETWORK_SCAN");
    return true;
}

bool ClearSavedCredentials()
{
    return ClearCredentialsFromNvs();
}

void PrepareForLightSleep()
{
    if (!s_initialized || !s_stack_initialized) {
        return;
    }

    bool wifi_enabled = false;
    bool access_point_mode = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        wifi_enabled = s_wifi_enabled;
        access_point_mode = s_access_point_mode;
    }

    // AP setup mode is already a sleep blocker (device_sleep_runtime never lets light
    // sleep start while it's active), so this should never see access_point_mode ==
    // true -- skip defensively rather than tear down the setup portal if it somehow does.
    if (!wifi_enabled || access_point_mode) {
        return;
    }

    ResolveInFlightScan(ESP_ERR_INVALID_STATE);
    CheckOrAbort(esp_timer_stop(s_connect_timer), "esp_timer_stop");
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = true;
        s_connect_timer_active = false;
        s_reconnecting = false;
        s_connected = false;
        s_ip_address.clear();
        s_rssi = 0;
    }

    const esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(kTag, "esp_wifi_stop before light sleep failed: %s", esp_err_to_name(err));
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_suppress_disconnect_event = false;
    }
    ESP_LOGI(kTag, "Wi-Fi stopped for light sleep");
}

void RecoverAfterLightSleep()
{
    if (!s_initialized) {
        return;
    }

    bool wifi_enabled = false;
    bool connected = false;
    bool access_point_mode = false;
    bool reconnecting = false;
    bool has_credentials = false;
    bool reconnect_suspended = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        wifi_enabled = s_wifi_enabled;
        connected = s_connected;
        access_point_mode = s_access_point_mode;
        reconnecting = s_reconnecting;
        reconnect_suspended = s_reconnect_suspended;
        has_credentials = ResolveStationCredentialsLocked().valid();
    }

    if (!wifi_enabled) {
        ESP_LOGI(kTag, "Skipping Wi-Fi recovery after light sleep; Wi-Fi disabled");
        return;
    }

    if (reconnect_suspended && !access_point_mode) {
        // The reconnect loop has already stood down and is waiting for user intent.
        // Recovering here would restart it behind the user's back, and would do so once
        // per wake without ever counting against the attempt budget.
        ESP_LOGI(kTag, "Skipping Wi-Fi recovery after light sleep; reconnect stood down");
        return;
    }

    if (access_point_mode) {
        wifi_mode_t current_mode = WIFI_MODE_NULL;
        const esp_err_t mode_err = esp_wifi_get_mode(&current_mode);
        if (mode_err == ESP_OK &&
            (current_mode == WIFI_MODE_AP || current_mode == WIFI_MODE_APSTA)) {
            ESP_LOGI(kTag, "Wi-Fi AP mode still active after light sleep");
            return;
        }

        ESP_LOGI(kTag, "Recovering Wi-Fi AP mode after light sleep");
        (void)QueueTransition(TransitionRequest::kEnterAccessPoint);
        return;
    }

    bool link_healthy = connected;
    if (connected) {
        wifi_ap_record_t ap_info = {};
        const esp_err_t ap_err = esp_wifi_sta_get_ap_info(&ap_info);
        link_healthy = ap_err == ESP_OK;
        if (!link_healthy) {
            ESP_LOGW(kTag,
                     "Wi-Fi link check after light sleep failed: %s",
                     esp_err_to_name(ap_err));
        }
    }

    if ((connected && link_healthy) || reconnecting || !has_credentials) {
        ESP_LOGI(kTag,
                 "Wi-Fi recovery after light sleep not needed: connected=%d link_healthy=%d reconnecting=%d has_credentials=%d",
                 connected ? 1 : 0,
                 link_healthy ? 1 : 0,
                 reconnecting ? 1 : 0,
                 has_credentials ? 1 : 0);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_connected = false;
        s_reconnecting = true;
        s_ip_address.clear();
        s_rssi = 0;
    }

    ESP_LOGI(kTag, "Recovering Wi-Fi station after light sleep");
    if (!QueueTransition(TransitionRequest::kStartStation)) {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_reconnecting = false;
        ESP_LOGW(kTag, "Wi-Fi recovery queue request failed after light sleep");
    }
}

UiState GetUiState()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return BuildUiStateLocked();
}

std::string AccessPointPassword()
{
    return s_ap_password;
}

ScanSnapshot GetScanSnapshot()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_scan_snapshot;
}

bool IsConnected()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_connected;
}

bool IsAccessPointMode()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_access_point_mode;
}

bool IsBusy()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return s_connect_timer_active || s_reconnecting || s_scan_snapshot.state == ScanState::kRunning;
}

bool HasSavedCredentials()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return !s_saved_networks.empty();
}

std::vector<std::string> GetSavedNetworks()
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    std::vector<std::string> ssids;
    ssids.reserve(s_saved_networks.size());
    for (const Credentials& network : s_saved_networks) {
        ssids.push_back(network.ssid);
    }
    return ssids;
}

bool IsSavedNetwork(const std::string& ssid)
{
    std::lock_guard<std::mutex> lock(s_state_mutex);
    return std::any_of(s_saved_networks.begin(), s_saved_networks.end(),
                       [&](const Credentials& network) { return network.ssid == ssid; });
}

bool ForgetNetwork(const std::string& ssid)
{
    if (RemoveSavedNetwork(ssid) != ESP_OK) {
        return false;
    }
    ESP_LOGI(kTag, "Forgot Wi-Fi network %s", ssid.c_str());

    bool was_current = false;
    bool others_saved = false;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        was_current = s_active_credentials.ssid == ssid || s_current_ssid == ssid;
        others_saved = !s_saved_networks.empty();
        if (was_current) {
            s_active_credentials = {};
            s_pinned_choice = false;
            s_persist_active_credentials_on_success = false;
            s_reconnect_attempts = 0;
            s_reconnect_suspended = false;
            s_clear_saved_credentials_on_disconnect = false;
        }
    }
    if (was_current) {
        // Move to the strongest remaining network, or drop the link when none is left.
        (void)QueueTransition(others_saved ? TransitionRequest::kStartStation
                                           : TransitionRequest::kDisconnectStation);
    }
    return true;
}

const char* StateName(State state)
{
    switch (state) {
        case State::kIdle:
            return "idle";
        case State::kScanning:
            return "scanning";
        case State::kScanCompleted:
            return "scan_completed";
        case State::kScanFailed:
            return "scan_failed";
        case State::kConnecting:
            return "connecting";
        case State::kConnected:
            return "connected";
        case State::kDisconnected:
            return "disconnected";
        case State::kAccessPointMode:
            return "access_point";
        default:
            return "unknown";
    }
}

}  // namespace wifi_service
