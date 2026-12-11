#ifndef NET_COMPAT_H
#define NET_COMPAT_H

#include <string>

#include <esp_idf_version.h>

#include "mqtt.h"
#include "udp.h"
#include "web_socket.h"

/*
 * 78/esp-ml307 3.7+（ESP-IDF >= 6.1 按 main/idf_component.yml 解析到 3.8.x）
 * 把 Mqtt/Udp/WebSocket 的 Connect 返回值改成 std::expected，并删除了
 * GetLastError()。调用点保持原来的 bool 形态，失败原因按文本返回。
 */
namespace net_compat {

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 1, 0)

inline void SetError(std::string* error, const NetworkError& value) {
    if (error != nullptr) {
        *error = value.ToString();
    }
}

inline bool MqttConnect(Mqtt* mqtt, const std::string& host, int port,
                        const std::string& client_id, const std::string& username,
                        const std::string& password, std::string* error = nullptr) {
    auto result = mqtt->Connect(host, port, client_id, username, password);
    if (!result) {
        SetError(error, result.error());
        return false;
    }
    return true;
}

inline bool UdpConnect(Udp* udp, const std::string& host, int port,
                       std::string* error = nullptr) {
    auto result = udp->Connect(host, port);
    if (!result) {
        SetError(error, result.error());
        return false;
    }
    return true;
}

inline bool WebSocketConnect(WebSocket* websocket, const char* uri,
                             std::string* error = nullptr) {
    auto result = websocket->Connect(uri);
    if (!result) {
        SetError(error, result.error());
        return false;
    }
    return true;
}

#else

inline void SetError(std::string* error, int code) {
    if (error != nullptr) {
        *error = std::to_string(code);
    }
}

inline bool MqttConnect(Mqtt* mqtt, const std::string& host, int port,
                        const std::string& client_id, const std::string& username,
                        const std::string& password, std::string* error = nullptr) {
    if (!mqtt->Connect(host, port, client_id, username, password)) {
        SetError(error, mqtt->GetLastError());
        return false;
    }
    return true;
}

inline bool UdpConnect(Udp* udp, const std::string& host, int port,
                       std::string* error = nullptr) {
    if (!udp->Connect(host, port)) {
        SetError(error, udp->GetLastError());
        return false;
    }
    return true;
}

inline bool WebSocketConnect(WebSocket* websocket, const char* uri,
                             std::string* error = nullptr) {
    if (!websocket->Connect(uri)) {
        SetError(error, websocket->GetLastError());
        return false;
    }
    return true;
}

#endif

}  // namespace net_compat

#endif  // NET_COMPAT_H
