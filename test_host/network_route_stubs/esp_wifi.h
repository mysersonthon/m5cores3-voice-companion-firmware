#ifndef TEST_STUB_ESP_WIFI_H_
#define TEST_STUB_ESP_WIFI_H_

#include <cstdint>

#include "esp_err.h"

struct wifi_ap_record_t {
    uint8_t ssid[33] = {};
};

esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t* ap_info);

#endif  // TEST_STUB_ESP_WIFI_H_
