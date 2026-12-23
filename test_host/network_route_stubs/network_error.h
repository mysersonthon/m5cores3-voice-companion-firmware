#ifndef TEST_STUB_NETWORK_ERROR_H_
#define TEST_STUB_NETWORK_ERROR_H_

#include <expected>
#include <string>

struct NetworkError {
    std::string message;
    std::string ToString() const { return message; }
};

template <typename T = void>
using NetworkResult = std::expected<T, NetworkError>;

#endif  // TEST_STUB_NETWORK_ERROR_H_
