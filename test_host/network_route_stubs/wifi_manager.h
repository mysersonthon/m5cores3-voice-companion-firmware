#ifndef TEST_STUB_WIFI_MANAGER_H_
#define TEST_STUB_WIFI_MANAGER_H_

#include <string>

class WifiManager {
public:
    static WifiManager& GetInstance();
    bool IsConnected() const;
    std::string GetSsid() const;
};

#endif  // TEST_STUB_WIFI_MANAGER_H_
