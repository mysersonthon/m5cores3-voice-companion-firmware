#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "esp_wifi.h"
#include "network_route.h"
#include "ota.h"
#include "settings.h"
#include "wifi_manager.h"

namespace {

struct FakePlatformState {
    bool wifi_connected = false;
    bool ap_info_ok = false;
    std::string ap_info_ssid;
    std::string wifi_manager_ssid;
    int ap_info_calls = 0;

    std::string settings_ws_url;
    std::string last_settings_ns;
    std::string last_settings_key;

    int ota_check_calls = 0;
    std::function<NetworkResult<>()> on_ota_check;

    void Reset() {
        wifi_connected = false;
        ap_info_ok = false;
        ap_info_ssid.clear();
        wifi_manager_ssid.clear();
        ap_info_calls = 0;
        settings_ws_url.clear();
        last_settings_ns.clear();
        last_settings_key.clear();
        ota_check_calls = 0;
        on_ota_check = {};
    }
};

FakePlatformState g_fake;

}  // namespace

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t* ap_info) {
    ++g_fake.ap_info_calls;
    if (!g_fake.ap_info_ok || ap_info == nullptr) {
        return ESP_FAIL;
    }
    std::memset(ap_info->ssid, 0, sizeof(ap_info->ssid));
    const size_t n = std::min(g_fake.ap_info_ssid.size(), sizeof(ap_info->ssid) - 1);
    std::memcpy(ap_info->ssid, g_fake.ap_info_ssid.data(), n);
    return ESP_OK;
}

WifiManager& WifiManager::GetInstance() {
    static WifiManager instance;
    return instance;
}

bool WifiManager::IsConnected() const { return g_fake.wifi_connected; }
std::string WifiManager::GetSsid() const { return g_fake.wifi_manager_ssid; }

Settings::Settings(const std::string& ns, bool /*read_write*/) : ns_(ns) {
    g_fake.last_settings_ns = ns;
}

Settings::~Settings() = default;

std::string Settings::GetString(const std::string& key, const std::string& default_value) {
    g_fake.last_settings_key = key;
    if (ns_ == "websocket" && key == "url") {
        return g_fake.settings_ws_url;
    }
    return default_value;
}

Ota::Ota() = default;
Ota::~Ota() = default;

NetworkResult<> Ota::CheckVersion() {
    ++g_fake.ota_check_calls;
    if (g_fake.on_ota_check) {
        return g_fake.on_ota_check();
    }
    return {};
}

namespace {

void ResetAll() {
    g_fake.Reset();
    NetworkRoute::InvalidateOtaRefresh();
}

void TestIsSecureUrl() {
    assert(NetworkRoute::IsSecureUrl("https://example.com"));
    assert(NetworkRoute::IsSecureUrl("HTTPS://example.com:8443/ota/"));
    assert(NetworkRoute::IsSecureUrl("wss://example.com:8443/ws"));
    assert(NetworkRoute::IsSecureUrl("WsS://example.com/ws"));

    assert(!NetworkRoute::IsSecureUrl(""));
    assert(!NetworkRoute::IsSecureUrl("http://192.168.1.100:16688/xiaozhi/ota/"));
    assert(!NetworkRoute::IsSecureUrl("ws://192.168.1.100:16688/xiaozhi/v1/"));
    assert(!NetworkRoute::IsSecureUrl("https:no-slashes"));
    assert(!NetworkRoute::IsSecureUrl("https:/single-slash"));
    assert(!NetworkRoute::IsSecureUrl("ftp://example.com/file"));
}

void TestIsWebsocketUrlMatchingRoute() {
    NetworkRouteInfo lan;
    lan.kind = NetworkRouteKind::kLan;
    assert(lan.is_lan());
    assert(std::string(lan.mode_name()) == "LAN");

    assert(NetworkRoute::IsWebsocketUrlMatchingRoute("ws://192.168.1.100:16688/xiaozhi/v1/", lan));
    assert(NetworkRoute::IsWebsocketUrlMatchingRoute("WS://192.168.1.100:8000", lan));
    assert(NetworkRoute::IsWebsocketUrlMatchingRoute("ws://192.168.1.100/xiaozhi/v1/", lan));
    assert(!NetworkRoute::IsWebsocketUrlMatchingRoute("", lan));
    assert(!NetworkRoute::IsWebsocketUrlMatchingRoute("ws://192.168.1.100", lan));
    assert(!NetworkRoute::IsWebsocketUrlMatchingRoute("ws://192.168.1.101:16688/", lan));
    assert(!NetworkRoute::IsWebsocketUrlMatchingRoute(
        "wss://your-hub.example.com:8443/xiaozhi/v1/", lan));

    const std::string kPublicWs = "wss://your-hub.example.com:8443";
    for (auto kind : {NetworkRouteKind::kPublic, NetworkRouteKind::kFallbackPublic}) {
        NetworkRouteInfo pub;
        pub.kind = kind;
        assert(!pub.is_lan());
        assert(NetworkRoute::IsWebsocketUrlMatchingRoute(kPublicWs, pub));
        assert(NetworkRoute::IsWebsocketUrlMatchingRoute(kPublicWs + "/xiaozhi/v1/", pub));
        assert(NetworkRoute::IsWebsocketUrlMatchingRoute(
            "WSS://your-hub.example.com:8443/", pub));

        assert(!NetworkRoute::IsWebsocketUrlMatchingRoute("", pub));
        assert(!NetworkRoute::IsWebsocketUrlMatchingRoute("ws://192.168.1.100:16688/", pub));
        assert(!NetworkRoute::IsWebsocketUrlMatchingRoute(kPublicWs + "0/xiaozhi/v1/", pub));
        assert(!NetworkRoute::IsWebsocketUrlMatchingRoute(kPublicWs + ".evil.com/ws", pub));
    }
}

void TestResolveRoutes() {
    // Disconnected must safely fall back to Public HTTPS without querying ap_info.
    ResetAll();
    g_fake.wifi_connected = false;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    auto info = NetworkRoute::Resolve();
    assert(info.kind == NetworkRouteKind::kFallbackPublic);
    assert(info.is_https);
    assert(!info.wifi_connected);
    assert(g_fake.ap_info_calls == 0);
    assert(std::string(info.mode_name()) == "FallbackPublic");
    assert(NetworkRoute::IsSecureUrl(info.ota_url));

    // Connected + LAN SSID via ap_info takes precedence over stale WifiManager SSID.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    g_fake.wifi_manager_ssid = "SomeOtherHotspot";
    info = NetworkRoute::Resolve();
    assert(info.kind == NetworkRouteKind::kLan);
    assert(info.is_lan());
    assert(!info.is_https);
    assert(info.ssid == NetworkRoute::kLanSsid);
    assert(std::string(info.mode_name()) == "LAN");
    assert(!NetworkRoute::IsSecureUrl(info.ota_url));

    // Connected + ap_info failure falls back to WifiManager::GetSsid().
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = false;
    g_fake.wifi_manager_ssid = NetworkRoute::kLanSsid;
    info = NetworkRoute::Resolve();
    assert(info.kind == NetworkRouteKind::kLan);
    assert(info.ssid == NetworkRoute::kLanSsid);

    // Connected + non-LAN SSID routes to Public HTTPS.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = "CoffeeShop-5G";
    info = NetworkRoute::Resolve();
    assert(info.kind == NetworkRouteKind::kPublic);
    assert(info.is_https);
    assert(info.ssid == "CoffeeShop-5G");
    assert(std::string(info.mode_name()) == "Public");
    assert(NetworkRoute::IsSecureUrl(info.ota_url));

    // Connected + empty SSID falls back to FallbackPublic HTTPS.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid.clear();
    g_fake.wifi_manager_ssid.clear();
    info = NetworkRoute::Resolve();
    assert(info.kind == NetworkRouteKind::kFallbackPublic);
    assert(info.is_https);
}

void TestEpochAndRefreshState() {
    ResetAll();
    const uint64_t e0 = NetworkRoute::CurrentEpoch();
    NetworkRoute::InvalidateOtaRefresh();
    const uint64_t e1 = NetworkRoute::CurrentEpoch();
    assert(e1 == e0 + 1);

    NetworkRouteInfo lan{NetworkRouteKind::kLan, NetworkRoute::kLanSsid, "", "", true, false};
    NetworkRouteInfo pub{NetworkRouteKind::kPublic, "CafeA", "", "", true, true};
    NetworkRouteInfo pub_b{NetworkRouteKind::kPublic, "CafeB", "", "", true, true};

    assert(NetworkRoute::NeedsOtaRefresh(lan));

    // Stale epoch mark must be ignored.
    NetworkRoute::MarkOtaRefreshed(lan, e0);
    assert(NetworkRoute::NeedsOtaRefresh(lan));

    // Current epoch mark succeeds and clears NeedsOtaRefresh only for matching (kind, ssid).
    NetworkRoute::MarkOtaRefreshed(lan, e1);
    assert(!NetworkRoute::NeedsOtaRefresh(lan));
    assert(NetworkRoute::NeedsOtaRefresh(pub));

    // Switching SSID under same kind requires refresh.
    NetworkRoute::MarkOtaRefreshed(pub);
    assert(!NetworkRoute::NeedsOtaRefresh(pub));
    assert(NetworkRoute::NeedsOtaRefresh(pub_b));
    assert(NetworkRoute::NeedsOtaRefresh(lan));

    // Invalidate clears refreshed mark and advances epoch.
    NetworkRoute::InvalidateOtaRefresh();
    assert(NetworkRoute::CurrentEpoch() == e1 + 1);
    assert(NetworkRoute::NeedsOtaRefresh(pub));
}

void TestEnsureOtaConfigForCurrentRoute() {
    const std::string kLanWs = "ws://192.168.1.100:16688/xiaozhi/v1/";
    const std::string kPubWs = "wss://your-hub.example.com:8443/xiaozhi/v1/";

    // 1. Cache hit skips Ota::CheckVersion() completely.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    g_fake.settings_ws_url = kLanWs;
    NetworkRouteInfo out{};
    NetworkRoute::MarkOtaRefreshed(NetworkRoute::Resolve());
    assert(NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 0);
    assert(out.kind == NetworkRouteKind::kLan);

    // 2. Stale WS URL forces refresh even if marked refreshed.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    g_fake.settings_ws_url = kPubWs;
    NetworkRoute::MarkOtaRefreshed(NetworkRoute::Resolve());
    g_fake.on_ota_check = [&]() -> NetworkResult<> {
        g_fake.settings_ws_url = kLanWs;
        return {};
    };
    assert(NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 1);
    assert(g_fake.last_settings_ns == "websocket");
    assert(g_fake.last_settings_key == "url");

    // 3. Refresh returns ok but WS URL still mismatches current route -> returns false.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = "Hotspot";
    g_fake.settings_ws_url = kLanWs;
    g_fake.on_ota_check = [&]() -> NetworkResult<> { return {}; };
    assert(!NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 1);

    // 4. Refresh fails -> returns false even if WS URL already matches.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = "Hotspot";
    g_fake.settings_ws_url = kPubWs;
    g_fake.on_ota_check = [&]() -> NetworkResult<> {
        return std::unexpected(NetworkError{"timeout"});
    };
    assert(!NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 1);

    // 5. Route change mid-refresh triggers retry and succeeds on 2nd attempt.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    g_fake.settings_ws_url = kLanWs;
    g_fake.on_ota_check = [&]() -> NetworkResult<> {
        if (g_fake.ota_check_calls == 1) {
            g_fake.ap_info_ssid = "Hotspot";
            return {};
        }
        g_fake.settings_ws_url = kPubWs;
        return {};
    };
    assert(NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 2);
    assert(out.kind == NetworkRouteKind::kPublic);

    // 6. Persistent route flapping stops after 2 attempts and returns false.
    ResetAll();
    g_fake.wifi_connected = true;
    g_fake.ap_info_ok = true;
    g_fake.ap_info_ssid = NetworkRoute::kLanSsid;
    g_fake.on_ota_check = [&]() -> NetworkResult<> {
        g_fake.ap_info_ssid =
            (g_fake.ota_check_calls % 2 == 1) ? "Hotspot" : NetworkRoute::kLanSsid;
        return {};
    };
    assert(!NetworkRoute::EnsureOtaConfigForCurrentRoute(&out));
    assert(g_fake.ota_check_calls == 2);
}

}  // namespace

int main() {
    TestIsSecureUrl();
    TestIsWebsocketUrlMatchingRoute();
    TestResolveRoutes();
    TestEpochAndRefreshState();
    TestEnsureOtaConfigForCurrentRoute();
    std::printf("test_m5_network_route: ALL PASSED\n");
    return 0;
}
