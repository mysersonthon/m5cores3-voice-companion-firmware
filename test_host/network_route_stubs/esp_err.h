#ifndef TEST_STUB_ESP_ERR_H_
#define TEST_STUB_ESP_ERR_H_

using esp_err_t = int;
inline constexpr esp_err_t ESP_OK = 0;
inline constexpr esp_err_t ESP_FAIL = -1;

#endif  // TEST_STUB_ESP_ERR_H_
