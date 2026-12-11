#ifndef HTTP_COMPAT_H
#define HTTP_COMPAT_H

#include <cstddef>
#include <string>

#include <esp_idf_version.h>

#include "http.h"

/*
 * 78/esp-ml307 3.7+（ESP-IDF >= 6.1 按 main/idf_component.yml 解析到 3.8.x）
 * 把 Http 的返回值从 bool/int 改成了 std::expected，并删除了 GetLastError()。
 * 调用点保持原来的 bool/int 形态，失败原因按文本返回。
 */
namespace http_compat {

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)

inline void SetError(std::string* error, const NetworkError& value) {
    if (error != nullptr) {
        *error = value.ToString();
    }
}

inline bool Open(Http* http, const std::string& method, const std::string& url,
                 std::string* error = nullptr) {
    auto result = http->Open(method, url);
    if (!result) {
        SetError(error, result.error());
        return false;
    }
    return true;
}

inline int Read(Http* http, char* buffer, size_t size, std::string* error = nullptr) {
    auto result = http->Read(buffer, size);
    if (!result) {
        SetError(error, result.error());
        return -1;
    }
    return *result;
}

inline int Write(Http* http, const char* buffer, size_t size, std::string* error = nullptr) {
    auto result = http->Write(buffer, size);
    if (!result) {
        SetError(error, result.error());
        return -1;
    }
    return *result;
}

inline int StatusCode(Http* http, std::string* error = nullptr) {
    auto result = http->GetStatusCode();
    if (!result) {
        SetError(error, result.error());
        return -1;
    }
    return *result;
}

#else

inline void SetError(std::string* error, int code) {
    if (error != nullptr) {
        *error = std::to_string(code);
    }
}

inline bool Open(Http* http, const std::string& method, const std::string& url,
                 std::string* error = nullptr) {
    if (!http->Open(method, url)) {
        SetError(error, http->GetLastError());
        return false;
    }
    return true;
}

inline int Read(Http* http, char* buffer, size_t size, std::string* error = nullptr) {
    int result = http->Read(buffer, size);
    if (result < 0) {
        SetError(error, http->GetLastError());
    }
    return result;
}

inline int Write(Http* http, const char* buffer, size_t size, std::string* error = nullptr) {
    int result = http->Write(buffer, size);
    if (result < 0) {
        SetError(error, http->GetLastError());
    }
    return result;
}

inline int StatusCode(Http* http, std::string* error = nullptr) {
    (void)error;
    return http->GetStatusCode();
}

#endif

}  // namespace http_compat

#endif  // HTTP_COMPAT_H
