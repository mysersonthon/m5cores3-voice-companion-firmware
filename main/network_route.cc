#include "network_route.h"

#include <cstring>
#include <mutex>
#include <strings.h>

#include <esp_log.h>
#include <esp_wifi.h>
#include <wifi_manager.h>

#include "ota.h"
#include "settings.h"

#define TAG "NetworkRoute"

namespace {

constexpr const char* kLanBaseUrl = "http://192.168.1.100:16688";
constexpr const char* kLanOtaUrl = "http://192.168.1.100:16688/xiaozhi/ota/";
constexpr const char* kLanWsPrefixColon = "ws://192.168.1.100:";
constexpr const char* kLanWsPrefixSlash = "ws://192.168.1.100/";

constexpr const char* kPublicBaseUrl = "https://your-hub.example.com:8443";
constexpr const char* kPublicOtaUrl = "https://your-hub.example.com:8443/xiaozhi/ota/";
constexpr const char* kPublicWsBase = "wss://your-hub.example.com:8443";

std::mutex g_state_mutex;
std::mutex g_refresh_mutex;
bool g_ota_refreshed = false;
uint64_t g_route_epoch = 0;
NetworkRouteKind g_refreshed_kind = NetworkRouteKind::kFallbackPublic;
std::string g_refreshed_ssid;

bool StartsWithCaseInsensitive(std::string_view str, std::string_view prefix) {
    return str.size() >= prefix.size() && strncasecmp(str.data(), prefix.data(), prefix.size()) == 0;
}

std::string ReadCurrentWifiSsid(bool wifi_connected) {
    if (!wifi_connected) {
        return {};
    }

    wifi_ap_record_t ap_info{};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        const size_t len = strnlen(reinterpret_cast<const char*>(ap_info.ssid), sizeof(ap_info.ssid));
        if (len > 0) {
            return std::string(reinterpret_cast<const char*>(ap_info.ssid), len);
        }
    }
    return WifiManager::GetInstance().GetSsid();
}

}  // namespace

NetworkRouteInfo NetworkRoute::Resolve() {
    auto& wifi = WifiManager::GetInstance();
    const bool connected = wifi.IsConnected();
    const std::string ssid = ReadCurrentWifiSsid(connected);

    NetworkRouteInfo info;
    info.ssid = ssid;
    info.wifi_connected = connected;

    if (connected && ssid == kLanSsid) {
        info.kind = NetworkRouteKind::kLan;
        info.ota_url = kLanOtaUrl;
        info.base_url = kLanBaseUrl;
        info.is_https = false;
        return info;
    }

    if (connected && !ssid.empty()) {
        info.kind = NetworkRouteKind::kPublic;
        info.ota_url = kPublicOtaUrl;
        info.base_url = kPublicBaseUrl;
        info.is_https = true;
        return info;
    }

    info.kind = NetworkRouteKind::kFallbackPublic;
    info.ota_url = kPublicOtaUrl;
    info.base_url = kPublicBaseUrl;
    info.is_https = true;
    ESP_LOGW(TAG, "SSID unavailable (connected=%d, ssid='%s'); using public HTTPS safety fallback",
             connected ? 1 : 0, ssid.c_str());
    return info;
}

bool NetworkRoute::IsSecureUrl(std::string_view url) {
    return StartsWithCaseInsensitive(url, "https://") || StartsWithCaseInsensitive(url, "wss://");
}

bool NetworkRoute::IsWebsocketUrlMatchingRoute(std::string_view ws_url, const NetworkRouteInfo& route) {
    if (ws_url.empty()) {
        return false;
    }
    if (route.is_lan()) {
        return StartsWithCaseInsensitive(ws_url, kLanWsPrefixColon) ||
               StartsWithCaseInsensitive(ws_url, kLanWsPrefixSlash);
    }
    if (!StartsWithCaseInsensitive(ws_url, kPublicWsBase)) {
        return false;
    }
    const size_t prefix_len = std::strlen(kPublicWsBase);
    return ws_url.size() == prefix_len || ws_url[prefix_len] == '/';
}

uint64_t NetworkRoute::CurrentEpoch() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return g_route_epoch;
}

void NetworkRoute::MarkOtaRefreshed(const NetworkRouteInfo& route,
                                    std::optional<uint64_t> expected_epoch) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (expected_epoch.has_value() && *expected_epoch != g_route_epoch) {
        ESP_LOGW(TAG, "Ignoring stale OTA refresh mark (expected_epoch=%llu, current_epoch=%llu)",
                 static_cast<unsigned long long>(*expected_epoch),
                 static_cast<unsigned long long>(g_route_epoch));
        return;
    }
    g_ota_refreshed = true;
    g_refreshed_kind = route.kind;
    g_refreshed_ssid = route.ssid;
}

void NetworkRoute::InvalidateOtaRefresh() {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    ++g_route_epoch;
    g_ota_refreshed = false;
    g_refreshed_ssid.clear();
}

bool NetworkRoute::NeedsOtaRefresh(const NetworkRouteInfo& route) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    return !g_ota_refreshed || g_refreshed_kind != route.kind || g_refreshed_ssid != route.ssid;
}

bool NetworkRoute::EnsureOtaConfigForCurrentRoute(NetworkRouteInfo* out_route) {
    auto read_ws_url = []() -> std::string {
        Settings settings("websocket", false);
        return settings.GetString("url");
    };

    NetworkRouteInfo route = Resolve();
    std::string ws_url = read_ws_url();
    if (!NeedsOtaRefresh(route) && IsWebsocketUrlMatchingRoute(ws_url, route)) {
        if (out_route != nullptr) {
            *out_route = route;
        }
        return true;
    }

    std::lock_guard<std::mutex> refresh_lock(g_refresh_mutex);
    for (int attempt = 0; attempt < 2; ++attempt) {
        route = Resolve();
        ws_url = read_ws_url();
        if (!NeedsOtaRefresh(route) && IsWebsocketUrlMatchingRoute(ws_url, route)) {
            if (out_route != nullptr) {
                *out_route = route;
            }
            return true;
        }

        ESP_LOGI(TAG, "Refreshing OTA/WS route config (route=%s, ssid=%s, cached_ws=%s)",
                 route.mode_name(), route.ssid.empty() ? "<empty>" : route.ssid.c_str(),
                 ws_url.empty() ? "<empty>" : ws_url.c_str());

        Ota ota;
        auto res = ota.CheckVersion();
        const NetworkRouteInfo post_route = Resolve();
        ws_url = read_ws_url();
        if (out_route != nullptr) {
            *out_route = post_route;
        }

        if (post_route.kind != route.kind || post_route.ssid != route.ssid) {
            ESP_LOGW(TAG, "Route changed during OTA refresh (%s/%s -> %s/%s); retrying",
                     route.mode_name(), route.ssid.empty() ? "<empty>" : route.ssid.c_str(),
                     post_route.mode_name(), post_route.ssid.empty() ? "<empty>" : post_route.ssid.c_str());
            continue;
        }

        if (!res) {
            ESP_LOGW(TAG, "Route OTA refresh failed: %s", res.error().ToString().c_str());
            return false;
        }
        return IsWebsocketUrlMatchingRoute(ws_url, post_route);
    }

    return false;
}
