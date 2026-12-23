#ifndef _NETWORK_ROUTE_H_
#define _NETWORK_ROUTE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

enum class NetworkRouteKind {
    kLan,
    kPublic,
    kFallbackPublic,
};

struct NetworkRouteInfo {
    NetworkRouteKind kind = NetworkRouteKind::kFallbackPublic;
    std::string ssid;
    std::string ota_url;
    std::string base_url;
    bool wifi_connected = false;
    bool is_https = true;

    bool is_lan() const { return kind == NetworkRouteKind::kLan; }

    const char* mode_name() const {
        switch (kind) {
            case NetworkRouteKind::kLan:
                return "LAN";
            case NetworkRouteKind::kPublic:
                return "Public";
            case NetworkRouteKind::kFallbackPublic:
            default:
                return "FallbackPublic";
        }
    }
};

class NetworkRoute {
public:
    static constexpr const char* kLanSsid = "YOUR_LAN_WIFI_SSID";

    static NetworkRouteInfo Resolve();
    static bool IsSecureUrl(std::string_view url);
    static bool IsWebsocketUrlMatchingRoute(std::string_view ws_url, const NetworkRouteInfo& route);

    static uint64_t CurrentEpoch();
    static void MarkOtaRefreshed(const NetworkRouteInfo& route,
                                 std::optional<uint64_t> expected_epoch = std::nullopt);
    static void InvalidateOtaRefresh();
    static bool NeedsOtaRefresh(const NetworkRouteInfo& route);
    static bool EnsureOtaConfigForCurrentRoute(NetworkRouteInfo* out_route = nullptr);
};

#endif  // _NETWORK_ROUTE_H_
