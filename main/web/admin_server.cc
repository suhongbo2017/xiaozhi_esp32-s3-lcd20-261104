#include "admin_server.h"

#include "audio_codec.h"
#include "application.h"
#include "device/gpio_control.h"
#include "mcp_server.h"
#include "asset_ota.h"
#include "ui/qr_page.h"
#include "web/log_buffer.h"
#include "ui/standby_service.h"
#include "ui/user_image.h"
#include "board.h"
#include "display.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "music/music_api_client.h"
#include "settings.h"
#include "system_info.h"

#include <cJSON.h>
#include <esp_http_server.h>
#include <led_strip.h>
#include <driver/gpio.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp_log.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cstring>
#include <string>
#include <mutex>

#define TAG "AdminServer"

namespace {

httpd_handle_t g_server = nullptr;
/* Start()/Stop() 会被不同任务调用（wifi 事件、按键任务、配网任务），串行化避免重复 httpd_start。 */
std::mutex g_server_mutex;

/* 堆紧张时的兜底响应：handler 里绝不把 NULL 交给 httpd_resp_send/strlen，
 * 也绝不让 bad_alloc/std::length_error 逃出 httpd 任务（逃出去就是 abort -> panic 重启）。 */
esp_err_t SendOutOfMemory(httpd_req_t* req) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
}

/* IDF 5.5 的 httpd_err_code_t 没有 503，这里手工置状态行。 */
esp_err_t SendServerBusy(httpd_req_t* req) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"out_of_memory\"}");
}

/* 网页内容已拆到 main/web/ui/{index.html,style.css,app.js}，由 CMake EMBED_FILES 打包 */

const char* LedModeToString(int mode) {
    switch (mode) {
        case 1: return "off";
        case 2: return "color";
        default: return "on";
    }
}

int HexToRgb(const std::string& hex, uint8_t* r, uint8_t* g, uint8_t* b) {
    if (hex.size() != 7 || hex[0] != '#') {
        return 0;
    }
    unsigned int v = 0;
    if (sscanf(hex.c_str() + 1, "%06x", &v) != 1) {
        return 0;
    }
    *r = (v >> 16) & 0xFF;
    *g = (v >> 8) & 0xFF;
    *b = v & 0xFF;
    return 1;
}

/* std::string / cJSON 分配失败时不能把异常抛给 httpd 任务：退化成空串，由 HandleStatus 回 500。 */
std::string BuildStatusJsonImpl();

std::string BuildStatusJson() {
    try {
        return BuildStatusJsonImpl();
    } catch (...) {
        return {};
    }
}

std::string BuildStatusJsonImpl() {
    auto& board = Board::GetInstance();
    Settings ui("ui", false);
    Settings music("music", false);

    auto* display = board.GetDisplay();
    std::string theme = "dark";
    if (display != nullptr && display->GetTheme() != nullptr) {
        theme = display->GetTheme()->name();
    }
    int brightness = 80;
    if (auto* bl = board.GetBacklight()) {
        brightness = bl->brightness();
    }
    int volume = 70;
    if (auto* codec = board.GetAudioCodec()) {
        volume = codec->output_volume();
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return {};
    }
    cJSON_AddStringToObject(root, "board", BOARD_NAME);
    cJSON_AddStringToObject(root, "version", SystemInfo::GetUserAgent().c_str());
    cJSON_AddStringToObject(root, "mac", SystemInfo::GetMacAddress().c_str());
    cJSON_AddStringToObject(root, "theme", theme.c_str());
    cJSON_AddNumberToObject(root, "brightness", brightness);
    cJSON_AddNumberToObject(root, "volume", volume);
    cJSON_AddNumberToObject(root, "duck", music.GetInt("duck_volume_percent", CONFIG_MUSIC_DUCK_VOLUME_PERCENT));
    cJSON_AddStringToObject(root, "api", music.GetString("api_url", CONFIG_MUSIC_API_URL).c_str());
    cJSON_AddBoolToObject(root, "led_supported", false);
    static const char* reset_names[] = {"unknown", "power_on", "ext", "sw", "panic", "int_wdt",
                                        "task_wdt", "wdt", "deepsleep", "brownout", "sdio"};
    const int rr = (int)esp_reset_reason();
    cJSON_AddStringToObject(root, "last_reset",
                            (rr >= 0 && rr <= 10) ? reset_names[rr] : "unknown");   /* 板载 WS2812 已从功能中移除 */
    auto& app = Application::GetInstance();
    cJSON_AddNumberToObject(root, "wake_enabled", app.WakeWordEnabled() ? 1 : 0);
    cJSON_AddNumberToObject(root, "wake_threshold", (int)(app.WakeWordThreshold() * 100 + 0.5f));

    /* 生效中的唤醒词：NVS 优先，未设置时回退到 Kconfig 默认值（与 CustomWakeWord 一致） */
    Settings wake_settings("wake", false);
    std::string wake_pinyin = wake_settings.GetString("pinyin");
    std::string wake_display = wake_settings.GetString("display");
#ifdef CONFIG_CUSTOM_WAKE_WORD
    if (wake_pinyin.empty()) {
        wake_pinyin = CONFIG_CUSTOM_WAKE_WORD;
    }
    if (wake_display.empty()) {
        wake_display = CONFIG_CUSTOM_WAKE_WORD_DISPLAY;
    }
#endif
    cJSON_AddStringToObject(root, "wake_pinyin", wake_pinyin.c_str());
    cJSON_AddStringToObject(root, "wake_display", wake_display.c_str());

    const WakeWordRegistrationInfo registration = app.WakeWordRegistration();
    const char* registration_state = registration.state == 1   ? "registered"
                                     : registration.state == 2 ? "failed"
                                                               : "uninitialized";
    cJSON_AddStringToObject(root, "wake_registration_state", registration_state);
    cJSON_AddNumberToObject(root, "wake_registration_error", registration.error);
    cJSON_AddStringToObject(root, "wake_registration_error_name",
                            esp_err_to_name(static_cast<esp_err_t>(registration.error)));
    cJSON_AddStringToObject(root, "wake_registered_command", registration.command.c_str());

    std::string wake_words;
    for (auto& w : app.GetWakeWords()) {
        if (!wake_words.empty()) {
            wake_words += " / ";
        }
        wake_words += w;
    }
    cJSON_AddStringToObject(root, "wake_words", wake_words.c_str());

    auto& standby = StandbyService::GetInstance();
    cJSON_AddNumberToObject(root, "standby", standby.enabled() ? 1 : 0);
    cJSON_AddStringToObject(root, "standby_city", standby.city().c_str());
    cJSON_AddStringToObject(root, "standby_symbols", standby.symbols().c_str());
    char* out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == nullptr) {
        return {};   /* 打印失败（heap 不够）：交给 HandleStatus 回 500，不再假装成功 */
    }
    std::string json = out;
    cJSON_free(out);
    return json;
}


/* ---------------- 外观资源包（字体/表情）安全热更新 ----------------
 * 不在运行中直接改写 assets（会与 LVGL 读取冲突导致崩溃/变砖），
 * 改为：下载到 ota_1 暂存 -> 重启 -> 启动早期由 AssetOta::ApplyIfPending() 写入。
 */

esp_err_t HandleAssetsApply(httpd_req_t* req) {
    char buf[512];
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"empty\"}");
        return ESP_FAIL;
    }
    buf[len] = 0;
    cJSON* root = cJSON_Parse(buf);
    if (root == nullptr) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad json\"}");
        return ESP_FAIL;
    }
    auto* url_item = cJSON_GetObjectItem(root, "url");
    std::string url = cJSON_IsString(url_item) ? url_item->valuestring : "";
    cJSON_Delete(root);
    if (url.size() < 10) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad url\"}");
        return ESP_FAIL;
    }
    if (!AssetOta::StageFromUrl(url)) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"stage_failed\"}");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"reboot\":true}");
    /* 让响应先发出去，再重启 */
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return ESP_OK;
}


/* ---------------- 用户图片（开机图 / 待机背景） ----------------
 * GET  /api/image?kind=boot|bg        回读原始 JPEG（网页预览用）
 * POST /api/image?kind=boot|bg        直接上传 JPEG 字节（网页用 canvas 缩放到 240x320）
 * POST /api/image?kind=boot|bg&clear=1 清除
 */
/* 调试用：往聊天区塞几条示例消息，方便在不动嘴的情况下检查气泡样式 */
esp_err_t HandleChatTest(httpd_req_t* req) {
    auto display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no display\"}");
        return ESP_FAIL;
    }
    display->SetChatMessage("system", "样式预览 · 微信风格气泡");
    display->SetChatMessage("user", "今天天气怎么样？帮我看看纳指涨了没有");
    display->SetChatMessage("assistant", "上海今天多云，12 度，湿度 54%。纳指 24089，涨 6.51%，标普 7237，涨 4.73%。");
    display->SetChatMessage("user", "好的谢谢");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

/* ---------------- 唤醒词配置（M3） ----------------
 * 校验全部通过后才写 NVS；失败返回 400/500 JSON 且不重启；成功后先发响应，
 * 再由独立任务延迟重启。
 */

/* nvs_set_str() 文档：字符串最大长度（含结尾 '\0'）为 4000 字节。 */
constexpr size_t kMaxNvsStringBytes = 4000 - 1;
constexpr size_t kMaxWakeDisplayBytes = 32;
constexpr size_t kMaxSettingsBodyBytes = 4096;

bool IsLowerAscii(char c) {
    return c >= 'a' && c <= 'z';
}

/* ^[a-z]+( [a-z]+)*$，并限制在 NVS 字符串上限内（ASCII，1 字符 = 1 字节）。 */
bool ValidWakePinyin(const std::string& value) {
    if (value.empty() || value.size() > kMaxNvsStringBytes) {
        return false;
    }
    bool expect_letter = true;
    for (size_t i = 0; i < value.size(); i++) {
        const char c = value[i];
        if (expect_letter) {
            if (!IsLowerAscii(c)) {
                return false;
            }
            expect_letter = false;
        } else if (c == ' ') {
            if (i + 1 >= value.size()) {
                return false;
            }
            expect_letter = true;
        } else if (!IsLowerAscii(c)) {
            return false;
        }
    }
    return !expect_letter;
}

/* 严格 UTF-8：拒绝非法首字节、缺失/错误的续字节、过长编码、代理区与超出 U+10FFFF。 */
bool ValidUtf8(const std::string& value) {
    size_t i = 0;
    while (i < value.size()) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t extra;
        uint32_t codepoint;
        uint32_t minimum;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            codepoint = c & 0x1Fu;
            minimum = 0x80;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            codepoint = c & 0x0Fu;
            minimum = 0x800;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            codepoint = c & 0x07u;
            minimum = 0x10000;
        } else {
            return false;
        }
        if (i + extra >= value.size()) {
            return false;
        }
        for (size_t k = 1; k <= extra; k++) {
            const unsigned char cc = static_cast<unsigned char>(value[i + k]);
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (cc & 0x3Fu);
        }
        if (codepoint < minimum || codepoint > 0x10FFFF ||
            (codepoint >= 0xD800 && codepoint <= 0xDFFF)) {
            return false;
        }
        i += extra + 1;
    }
    return true;
}

bool ParseWakeThresholdPercent(const cJSON* item, int* out, std::string* message) {
    if (!cJSON_IsNumber(item)) {
        *message = "wake_threshold must be an integer percent (1-99)";
        return false;
    }
    const double raw = item->valuedouble;
    if (raw < 1.0 || raw > 99.0 || raw != static_cast<double>(static_cast<int>(raw))) {
        char buf[96];
        snprintf(buf, sizeof(buf), "wake_threshold must be an integer percent in [1,99], got %g", raw);
        *message = buf;
        return false;
    }
    *out = static_cast<int>(raw);
    return true;
}

esp_err_t SendWakeError(httpd_req_t* req, const char* status, const char* code,
                        const std::string& message) {
    cJSON* resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", false);
    cJSON_AddStringToObject(resp, "error", code);
    cJSON_AddStringToObject(resp, "message", message.c_str());
    char* out = cJSON_PrintUnformatted(resp);
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    const esp_err_t err = httpd_resp_sendstr(req, out != nullptr ? out : "{\"ok\":false}");
    cJSON_free(out);
    cJSON_Delete(resp);
    return err;
}

esp_err_t WriteWakeConfig(const std::string& pinyin, const std::string& display, int threshold_pct) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open("wake", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(handle, "pinyin", pinyin.c_str());
    if (err == ESP_OK) {
        err = nvs_set_str(handle, "display", display.c_str());
    }
    if (err == ESP_OK) {
        err = nvs_set_i32(handle, "threshold", threshold_pct);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

void DelayedRebootTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

/* 响应已发出后才调用：把重启挪出 httpd 任务，避免提前掐断响应。 */
void ScheduleReboot() {
    if (xTaskCreate(DelayedRebootTask, "wake_reboot", 2048, nullptr, 5, nullptr) != pdPASS) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
}

esp_err_t HandleReboot(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"reboot\":true}");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return ESP_OK;
}

esp_err_t HandleImageGet(httpd_req_t* req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
    }
    char kind_str[16] = {0};
    if (httpd_query_key_value(query, "kind", kind_str, sizeof(kind_str)) != ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no kind\"}");
        return ESP_FAIL;
    }
    auto kind = strcmp(kind_str, "bg") == 0     ? UserImage::kBackground
                : strcmp(kind_str, "chat") == 0 ? UserImage::kChatBackground
                                                : UserImage::kBoot;
    auto& img = UserImage::GetInstance();
    const uint32_t len = img.length(kind);
    if (len == 0) {
        httpd_resp_send_404(req);
        return ESP_FAIL;
    }
    auto* buf = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
        buf = static_cast<uint8_t*>(malloc(len));
    }
    if (buf == nullptr) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    const size_t got = img.Read(kind, buf, len);
    if (got == 0) {
        free(buf);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, reinterpret_cast<const char*>(buf), got);
    free(buf);
    return err;
}

esp_err_t HandleImagePost(httpd_req_t* req) {
    char query[128] = {0};
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
    }
    char kind_str[16] = {0};
    char clear_str[8] = {0};
    if (httpd_query_key_value(query, "kind", kind_str, sizeof(kind_str)) != ESP_OK) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no kind\"}");
        return ESP_FAIL;
    }
    auto kind = strcmp(kind_str, "bg") == 0     ? UserImage::kBackground
                : strcmp(kind_str, "chat") == 0 ? UserImage::kChatBackground
                                                : UserImage::kBoot;
    auto& img = UserImage::GetInstance();

    if (httpd_query_key_value(query, "clear", clear_str, sizeof(clear_str)) == ESP_OK &&
        clear_str[0] == '1') {
        img.Clear(kind);
        if (kind == UserImage::kBackground) {
            StandbyService::GetInstance().ReloadBackground();
        } else if (kind == UserImage::kChatBackground) {
            if (auto* d = Board::GetInstance().GetDisplay()) {
                d->ApplyChatStyle();
            }
        }
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":true,\"cleared\":true}");
        return ESP_OK;
    }

    const int total = req->content_len;
    if (total < 64 || total > 400 * 1024) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad size\"}");
        return ESP_FAIL;
    }
    if (!img.BeginWrite(kind)) {
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"erase failed\"}");
        return ESP_FAIL;
    }
    auto* chunk = static_cast<uint8_t*>(heap_caps_malloc(8192, MALLOC_CAP_SPIRAM));
    if (chunk == nullptr) {
        chunk = static_cast<uint8_t*>(malloc(8192));
    }
    if (chunk == nullptr) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int received = 0;
    bool ok = true;
    while (received < total) {
        int want = total - received;
        if (want > 8192) {
            want = 8192;
        }
        int n = httpd_req_recv(req, reinterpret_cast<char*>(chunk), want);
        if (n <= 0) {
            ok = false;
            break;
        }
        if (!img.WriteChunk(chunk, n)) {
            ok = false;
            break;
        }
        received += n;
    }
    free(chunk);

    if (!ok || !img.EndWrite(0, 0)) {
        img.Clear(kind);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"image_too_large_or_invalid\"}");
        return ESP_FAIL;
    }
    if (kind == UserImage::kBackground) {
        StandbyService::GetInstance().ReloadBackground();
    } else if (kind == UserImage::kChatBackground) {
        if (auto* d = Board::GetInstance().GetDisplay()) {
            d->ApplyChatStyle();
        }
    }
    ESP_LOGI(TAG, "image uploaded: kind=%s %d bytes", kind_str, received);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}


/* ---------------- 用户自定义 GPIO 开关 ----------------
 * GET  /api/gpio  -> {"devices":[{name,gpio,active_high,initial_on,on}], "reserved":[...]}
 * POST /api/gpio  {"devices":[{name,gpio,active_high,initial_on}]}  保存配置
 * POST /api/gpio  {"name":"打印机灯光","state":"on|off|toggle"}      即时控制
 */
/* 诊断：最近日志（纯文本），USB 串口失效时用网页取 */
esp_err_t HandleLog(httpd_req_t* req) {
    char query[64] = {0};
    int n = 120;
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        char val[16] = {0};
        if (httpd_query_key_value(query, "n", val, sizeof(val)) == ESP_OK) {
            n = atoi(val);
        }
    }
    if (n <= 0 || n > 500) {
        n = 120;
    }
    std::string text;
    try {
        text = LogBuffer::Tail(n);
    } catch (...) {   /* Tail 已自己吞掉 bad_alloc，这里只是兜底：异常不许出 httpd 任务 */
        return SendServerBusy(req);
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, text.c_str(), text.size());
}

/* 诊断：当前注册给大模型的 MCP 工具列表 */
esp_err_t HandleMcpTools(httpd_req_t* req) {
    cJSON* root = nullptr;
    char* out = nullptr;
    try {
        root = cJSON_CreateObject();
        if (root == nullptr) {
            return SendOutOfMemory(req);
        }
        cJSON* arr = cJSON_AddArrayToObject(root, "tools");
        if (arr == nullptr) {
            cJSON_Delete(root);
            return SendOutOfMemory(req);
        }
        for (const auto& name : McpServer::GetInstance().GetToolNames()) {
            cJSON* item = cJSON_CreateString(name.c_str());
            if (item == nullptr) {
                cJSON_Delete(root);
                return SendOutOfMemory(req);
            }
            cJSON_AddItemToArray(arr, item);
        }
        cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
        out = cJSON_PrintUnformatted(root);
        if (out == nullptr) {
            cJSON_Delete(root);
            return SendOutOfMemory(req);
        }
        httpd_resp_set_type(req, "application/json");
        const esp_err_t err = httpd_resp_sendstr(req, out);
        cJSON_free(out);
        out = nullptr;
        cJSON_Delete(root);
        return err;
    } catch (...) {
        if (out != nullptr) {
            cJSON_free(out);
        }
        cJSON_Delete(root);
        return SendServerBusy(req);
    }
}

/* 把管理页地址以二维码形式显示到设备屏幕
 * POST /api/qr?seconds=60
 */
esp_err_t HandleQr(httpd_req_t* req) {
    char query[64] = {0};
    int seconds = 60;
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        char val[16] = {0};
        if (httpd_query_key_value(query, "seconds", val, sizeof(val)) == ESP_OK) {
            seconds = atoi(val);
        }
    }
    auto* display = Board::GetInstance().GetDisplay();
    bool ok = QrPage::GetInstance().Show(display, "", seconds);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", ok);
    if (!ok) {
        cJSON_AddStringToObject(root, "error", "no_ip");
    }
    char* out = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out != nullptr ? out : "{}");
    cJSON_free(out);
    cJSON_Delete(root);
    return ESP_OK;
}

/* 诊断：在指定引脚上"发一帧全 0"（把 WS2812 熄掉），用于定位真正的 LED 数据脚。
 * POST /api/led/clear?pin=48
 * 安全性：只创建临时 RMT 设备发一帧，然后删除；不动任何其它外设。
 */
esp_err_t HandleLedClear(httpd_req_t* req) {
    char query[64] = {0};
    int pin = 48;
    if (httpd_req_get_url_query_len(req) > 0) {
        httpd_req_get_url_query_str(req, query, sizeof(query));
        char val[16] = {0};
        if (httpd_query_key_value(query, "pin", val, sizeof(val)) == ESP_OK) {
            pin = atoi(val);
        }
    }
    led_strip_config_t cfg = {};
    cfg.strip_gpio_num = static_cast<gpio_num_t>(pin);
    cfg.max_leds = 1;
    cfg.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    cfg.led_model = LED_MODEL_WS2812;
    led_strip_rmt_config_t rmt = {};
    rmt.resolution_hz = 10 * 1000 * 1000;
    led_strip_handle_t strip = nullptr;
    esp_err_t err = led_strip_new_rmt_device(&cfg, &rmt, &strip);
    esp_err_t clr = ESP_FAIL;
    if (err == ESP_OK && strip != nullptr) {
        clr = led_strip_clear(strip);   /* memset 0 + refresh（阻塞等发完） */
        led_strip_del(strip);
    }
    /* 发完把脚释放（48 号之后再钉低，这里统一复位即可） */
    gpio_reset_pin(static_cast<gpio_num_t>(pin));
    ESP_LOGW(TAG, "led clear probe: GPIO%d new=%s clear=%s", pin, esp_err_to_name(err),
             esp_err_to_name(clr));
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", clr == ESP_OK);
    cJSON_AddNumberToObject(root, "pin", pin);
    char* out = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, out != nullptr ? out : "{}");
    cJSON_free(out);
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t HandleGpio(httpd_req_t* req) {
    auto& gpio = GpioControl::GetInstance();
    cJSON* root = nullptr;   /* 异常展开时要能回收：catch 里统一 cJSON_Delete */
    try {
        httpd_resp_set_type(req, "application/json");

        if (req->method == HTTP_GET) {
            root = cJSON_CreateObject();
            if (root == nullptr) {
                return SendOutOfMemory(req);
            }
            cJSON* arr = cJSON_AddArrayToObject(root, "devices");
            if (arr == nullptr) {
                cJSON_Delete(root);
                return SendOutOfMemory(req);
            }
            for (const auto& d : gpio.Devices()) {
                cJSON* item = cJSON_CreateObject();
                if (item == nullptr) {
                    cJSON_Delete(root);
                    return SendOutOfMemory(req);
                }
                cJSON_AddStringToObject(item, "name", d.name.c_str());
                cJSON_AddNumberToObject(item, "gpio", d.gpio);
                cJSON_AddBoolToObject(item, "active_high", d.active_high);
                cJSON_AddBoolToObject(item, "initial_on", d.initial_on);
                bool on = false;
                gpio.GetState(d.name, &on);
                cJSON_AddBoolToObject(item, "on", on);
                cJSON_AddItemToArray(arr, item);
            }
            auto* reserved = cJSON_AddArrayToObject(root, "reserved");
            auto* used = cJSON_AddArrayToObject(root, "used");
            auto* avail = cJSON_AddArrayToObject(root, "available");
            if (reserved == nullptr || used == nullptr || avail == nullptr) {
                cJSON_Delete(root);
                return SendOutOfMemory(req);
            }
            for (const auto& entry : Board::GetInstance().ReservedGpios()) {
                cJSON_AddItemToArray(reserved, cJSON_CreateNumber(entry.first));
            }
            /* 说明栏：所有已占用引脚 + 原因 */
            for (const auto& u : gpio.UsedPins()) {
                cJSON* item = cJSON_CreateObject();
                if (item == nullptr) {
                    cJSON_Delete(root);
                    return SendOutOfMemory(req);
                }
                cJSON_AddNumberToObject(item, "gpio", u.gpio);
                cJSON_AddStringToObject(item, "reason", u.reason.c_str());
                cJSON_AddItemToArray(used, item);
            }
            /* 下拉框：当前还能选的引脚 */
            for (int pin : gpio.AvailablePins()) {
                cJSON_AddItemToArray(avail, cJSON_CreateNumber(pin));
            }
            char* out = cJSON_PrintUnformatted(root);
            if (out == nullptr) {
                cJSON_Delete(root);
                return SendOutOfMemory(req);
            }
            const esp_err_t send_err = httpd_resp_sendstr(req, out);
            cJSON_free(out);
            cJSON_Delete(root);
            return send_err;
        }

        char buf[1024];
        int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
        if (len <= 0) {
            httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"empty\"}");
            return ESP_FAIL;
        }
        buf[len] = 0;
        root = cJSON_Parse(buf);
        if (root == nullptr) {
            httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"bad json\"}");
            return ESP_FAIL;
        }

        /* 即时控制：{"name":..,"state":..} */
        auto* ctl_name = cJSON_GetObjectItem(root, "name");
        auto* ctl_state = cJSON_GetObjectItem(root, "state");
        if (cJSON_IsString(ctl_name) && cJSON_IsString(ctl_state)) {
            std::string msg;
            const bool ok = gpio.SetByState(ctl_name->valuestring, ctl_state->valuestring, &msg);
            cJSON_Delete(root);
            root = nullptr;
            cJSON* resp = cJSON_CreateObject();
            if (resp == nullptr) {
                return SendOutOfMemory(req);
            }
            cJSON_AddBoolToObject(resp, "ok", ok);
            cJSON_AddStringToObject(resp, "message", msg.c_str());
            char* out = cJSON_PrintUnformatted(resp);
            if (out == nullptr) {
                cJSON_Delete(resp);
                return SendOutOfMemory(req);
            }
            const esp_err_t send_err = httpd_resp_sendstr(req, out);
            cJSON_free(out);
            cJSON_Delete(resp);
            return send_err;
        }

        /* 保存配置 */
        auto* devices = cJSON_GetObjectItem(root, "devices");
        std::vector<GpioSwitchConfig> cfgs;
        if (cJSON_IsArray(devices)) {
            const int n = cJSON_GetArraySize(devices);
            for (int i = 0; i < n; i++) {
                const cJSON* it = cJSON_GetArrayItem(devices, i);
                const cJSON* name = cJSON_GetObjectItem(it, "name");
                const cJSON* pin = cJSON_GetObjectItem(it, "gpio");
                if (!cJSON_IsString(name) || !cJSON_IsNumber(pin)) {
                    continue;
                }
                if (name->valuestring[0] == 0) {
                    continue;
                }
                GpioSwitchConfig cfg;
                cfg.name = name->valuestring;
                cfg.gpio = pin->valueint;
                const cJSON* ah = cJSON_GetObjectItem(it, "active_high");
                const cJSON* io = cJSON_GetObjectItem(it, "initial_on");
                cfg.active_high = cJSON_IsBool(ah) ? cJSON_IsTrue(ah) : true;
                cfg.initial_on = cJSON_IsBool(io) ? cJSON_IsTrue(io) : false;
                cfgs.push_back(cfg);
            }
        }
        cJSON_Delete(root);
        root = nullptr;

        std::string error;
        const bool ok = gpio.Save(cfgs, &error);
        cJSON* resp = cJSON_CreateObject();
        if (resp == nullptr) {
            return SendOutOfMemory(req);
        }
        cJSON_AddBoolToObject(resp, "ok", ok);
        if (!ok) {
            cJSON_AddStringToObject(resp, "error", error.c_str());
        }
        char* out = cJSON_PrintUnformatted(resp);
        if (out == nullptr) {
            cJSON_Delete(resp);
            return SendOutOfMemory(req);
        }
        const esp_err_t send_err = httpd_resp_sendstr(req, out);
        cJSON_free(out);
        cJSON_Delete(resp);
        return send_err;
    } catch (...) {
        cJSON_Delete(root);
        return SendServerBusy(req);
    }
}

/* 内嵌的网页文件（CMake 里通过 EMBED_FILES 打包，运行时直接从 flash 发送） */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");
extern const uint8_t style_css_start[]  asm("_binary_style_css_start");
extern const uint8_t style_css_end[]    asm("_binary_style_css_end");
extern const uint8_t app_js_start[]     asm("_binary_app_js_start");
extern const uint8_t app_js_end[]       asm("_binary_app_js_end");

esp_err_t HandleRoot(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, reinterpret_cast<const char*>(index_html_start),
                            index_html_end - index_html_start - 1);
}

esp_err_t HandleStyle(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/css; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    return httpd_resp_send(req, reinterpret_cast<const char*>(style_css_start),
                            style_css_end - style_css_start - 1);
}

esp_err_t HandleAppJs(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=3600");
    return httpd_resp_send(req, reinterpret_cast<const char*>(app_js_start),
                            app_js_end - app_js_start - 1);
}

esp_err_t HandleStatus(httpd_req_t* req) {
    std::string json;
    try {
        json = BuildStatusJson();
    } catch (...) {
        return SendServerBusy(req);
    }
    if (json.empty()) {
        return SendOutOfMemory(req);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.size());
}

void ApplyTheme(const std::string& name) {
    auto* display = Board::GetInstance().GetDisplay();
    if (display == nullptr) {
        return;
    }
    auto* theme = LvglThemeManager::GetInstance().GetTheme(name);
    if (theme != nullptr) {
        display->SetTheme(theme);
        Settings("ui", true).SetString("theme", name);
        ESP_LOGI(TAG, "theme -> %s", name.c_str());
    }
}

esp_err_t HandleSettings(httpd_req_t* req) {
    if (req->content_len == 0) {
        return SendWakeError(req, "400 Bad Request", "empty_body", "request body is empty");
    }
    if (req->content_len >= kMaxSettingsBodyBytes) {
        return SendWakeError(req, "413 Payload Too Large", "body_too_large",
                             "settings body exceeds 4095 bytes");
    }
    std::vector<char> buf(req->content_len + 1);
    size_t received = 0;
    while (received < req->content_len) {
        const int n = httpd_req_recv(req, buf.data() + received, req->content_len - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            return SendWakeError(req, "400 Bad Request", "bad_request", "failed to read request body");
        }
        received += static_cast<size_t>(n);
    }
    buf[received] = '\0';
    cJSON* root = cJSON_Parse(buf.data());
    if (root == nullptr) {
        return SendWakeError(req, "400 Bad Request", "bad_json", "request body is not valid JSON");
    }

    auto& board = Board::GetInstance();

    auto* wake_pinyin = cJSON_GetObjectItem(root, "wake_pinyin");
    auto* wake_display = cJSON_GetObjectItem(root, "wake_display");
    auto* wake_threshold = cJSON_GetObjectItem(root, "wake_threshold");
    auto* wake_enabled = cJSON_GetObjectItem(root, "wake_enabled");

    /* 唤醒词全量配置：网页「保存并重启」会同时带三个字段。 */
    const bool full_wake_config = wake_pinyin != nullptr || wake_display != nullptr;
    std::string wake_pinyin_text;
    std::string wake_display_text;
    int wake_threshold_pct = 0;

    /* 先全部校验；任何一项不合法都直接 400，不写 NVS、不重启。 */
    if (full_wake_config) {
        if (!cJSON_IsString(wake_pinyin)) {
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_pinyin",
                                 "wake_pinyin is required and must be a string");
        }
        wake_pinyin_text = wake_pinyin->valuestring;
        if (!ValidWakePinyin(wake_pinyin_text)) {
            char message[192];
            snprintf(message, sizeof(message),
                     "wake_pinyin must match ^[a-z]+( [a-z]+)*$: lowercase ASCII letters separated by "
                     "single spaces, 1-%u bytes (got %u bytes)",
                     static_cast<unsigned>(kMaxNvsStringBytes),
                     static_cast<unsigned>(wake_pinyin_text.size()));
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_pinyin", message);
        }

        if (!cJSON_IsString(wake_display)) {
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_display",
                                 "wake_display is required and must be a string");
        }
        wake_display_text = wake_display->valuestring;
        if (!ValidUtf8(wake_display_text)) {
            char message[128];
            snprintf(message, sizeof(message), "wake_display must be valid UTF-8 (got %u bytes)",
                     static_cast<unsigned>(wake_display_text.size()));
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_display", message);
        }
        if (wake_display_text.empty() || wake_display_text.size() > kMaxWakeDisplayBytes) {
            char message[128];
            snprintf(message, sizeof(message), "wake_display must be 1-%u bytes (got %u bytes)",
                     static_cast<unsigned>(kMaxWakeDisplayBytes),
                     static_cast<unsigned>(wake_display_text.size()));
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_display", message);
        }

        if (wake_threshold == nullptr) {
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_threshold",
                                 "wake_threshold (integer percent 1-99) is required when changing the "
                                 "wake word");
        }
    }

    if (wake_threshold != nullptr) {
        std::string message;
        if (!ParseWakeThresholdPercent(wake_threshold, &wake_threshold_pct, &message)) {
            cJSON_Delete(root);
            return SendWakeError(req, "400 Bad Request", "invalid_wake_threshold", message);
        }
    }

    auto* theme = cJSON_GetObjectItem(root, "theme");
    if (cJSON_IsString(theme)) {
        ApplyTheme(theme->valuestring);
    }

    auto* brightness = cJSON_GetObjectItem(root, "brightness");
    if (cJSON_IsNumber(brightness)) {
        if (auto* bl = board.GetBacklight()) {
            bl->SetBrightness(static_cast<uint8_t>(brightness->valueint), true);
            ESP_LOGI(TAG, "brightness -> %d", brightness->valueint);
        }
    }

    auto* volume = cJSON_GetObjectItem(root, "volume");
    if (cJSON_IsNumber(volume)) {
        if (auto* codec = board.GetAudioCodec()) {
            codec->SetOutputVolume(volume->valueint);
            Settings("audio", true).SetInt("output_volume", volume->valueint);
            ESP_LOGI(TAG, "volume -> %d", volume->valueint);
        }
    }

    auto* duck = cJSON_GetObjectItem(root, "duck");
    if (cJSON_IsNumber(duck)) {
        Settings("music", true).SetInt("duck_volume_percent", duck->valueint);
        ESP_LOGI(TAG, "duck -> %d%%", duck->valueint);
    }

    auto* api = cJSON_GetObjectItem(root, "api");
    if (cJSON_IsString(api) && strlen(api->valuestring) > 7) {
        Settings("music", true).SetString("api_url", api->valuestring);
        MusicApiClient::GetInstance().Reload();
        ESP_LOGI(TAG, "music api -> %s", api->valuestring);
    }

    auto* led_mode = cJSON_GetObjectItem(root, "led_mode");
    if (cJSON_IsNumber(wake_enabled)) {
        Application::GetInstance().SetWakeWordEnabled(wake_enabled->valueint != 0);
    }

    auto* standby = cJSON_GetObjectItem(root, "standby");
    auto* standby_city = cJSON_GetObjectItem(root, "standby_city");
    auto* standby_symbols = cJSON_GetObjectItem(root, "standby_symbols");
    if (cJSON_IsNumber(standby) || cJSON_IsString(standby_city) || cJSON_IsString(standby_symbols)) {
        auto& svc = StandbyService::GetInstance();
        if (cJSON_IsNumber(standby)) {
            svc.SetEnabled(standby->valueint != 0);
        }
        if (cJSON_IsString(standby_city) && standby_city->valuestring[0]) {
            svc.SetCity(standby_city->valuestring);
        }
        if (cJSON_IsString(standby_symbols) && standby_symbols->valuestring[0]) {
            svc.SetSymbols(standby_symbols->valuestring);
        }
        svc.ReloadConfig();
        ESP_LOGI(TAG, "standby -> %d city=%s symbols=%s", (int)svc.enabled(), svc.city().c_str(),
                 svc.symbols().c_str());
    }

    auto* chat_style = cJSON_GetObjectItem(root, "chat_style");
    if (cJSON_IsNumber(chat_style)) {
        int idx = chat_style->valueint;
        if (idx < 0 || idx > 3) {
            idx = 0;
        }
        Settings("ui", true).SetInt("chat_style", idx);
        if (auto* display = board.GetDisplay()) {
            display->ApplyChatStyle();
        }
        ESP_LOGI(TAG, "chat style -> %d", idx);
    }

    if (full_wake_config) {
        auto& app = Application::GetInstance();
        const int applied_pct =
            static_cast<int>(app.ClampWakeWordThreshold(wake_threshold_pct / 100.0f) * 100 + 0.5f);
        const esp_err_t write_err =
            WriteWakeConfig(wake_pinyin_text, wake_display_text, applied_pct);
        if (write_err != ESP_OK) {
            char message[128];
            snprintf(message, sizeof(message), "failed to write namespace 'wake': %s",
                     esp_err_to_name(write_err));
            cJSON_Delete(root);
            return SendWakeError(req, "500 Internal Server Error", "nvs_write_failed", message);
        }

        cJSON* resp = cJSON_CreateObject();
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddBoolToObject(resp, "reboot", true);
        cJSON_AddStringToObject(resp, "wake_pinyin", wake_pinyin_text.c_str());
        cJSON_AddStringToObject(resp, "wake_display", wake_display_text.c_str());
        cJSON_AddNumberToObject(resp, "wake_threshold", applied_pct);
        char* out = cJSON_PrintUnformatted(resp);
        httpd_resp_set_type(req, "application/json");
        const esp_err_t send_err = httpd_resp_sendstr(req, out != nullptr ? out : "{\"ok\":true}");
        cJSON_free(out);
        cJSON_Delete(resp);
        cJSON_Delete(root);
        ESP_LOGI(TAG, "wake config saved: pinyin='%s' display='%s' threshold=%d%%",
                 wake_pinyin_text.c_str(), wake_display_text.c_str(), applied_pct);
        if (send_err == ESP_OK) {
            ScheduleReboot();
        }
        return ESP_OK;
    }

    if (wake_threshold != nullptr) {
        Application::GetInstance().SetWakeWordThreshold(wake_threshold_pct / 100.0f);
    }

    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    return ESP_OK;
}

}  // namespace

bool AdminServer::Start() {
    std::lock_guard<std::mutex> lock(g_server_mutex);
    if (g_server != nullptr) {
        return true;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;        /* 与配网页 ConfigServer 同端口：配网前由 Stop() 让出 */
    config.ctrl_port = 32769;
    config.max_uri_handlers = 20;   /* 现在有 11 个 URI（GET/POST 分开算），默认 8 不够 */
    config.max_open_sockets = 4;    /* 默认 7 + 每连接任务栈太吃 SRAM；配合 lru_purge 让老连接先被清掉 */
    config.lru_purge_enable = true;
    config.stack_size = 8192;

    if (httpd_start(&g_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "failed to start admin server");
        g_server = nullptr;
        return false;
    }
    httpd_uri_t uri_root = {.uri = "/", .method = HTTP_GET, .handler = HandleRoot, .user_ctx = nullptr};
    httpd_uri_t uri_style = {.uri = "/style.css", .method = HTTP_GET, .handler = HandleStyle, .user_ctx = nullptr};
    httpd_uri_t uri_app = {.uri = "/app.js", .method = HTTP_GET, .handler = HandleAppJs, .user_ctx = nullptr};
    httpd_uri_t uri_status = {.uri = "/api/status", .method = HTTP_GET, .handler = HandleStatus, .user_ctx = nullptr};
    httpd_uri_t uri_settings = {.uri = "/api/settings", .method = HTTP_POST, .handler = HandleSettings, .user_ctx = nullptr};
    httpd_uri_t uri_assets = {.uri = "/api/assets", .method = HTTP_POST, .handler = HandleAssetsApply, .user_ctx = nullptr};
    httpd_uri_t uri_reboot = {.uri = "/api/reboot", .method = HTTP_POST, .handler = HandleReboot, .user_ctx = nullptr};
    httpd_uri_t uri_chat_test = {.uri = "/api/chat_test", .method = HTTP_POST, .handler = HandleChatTest, .user_ctx = nullptr};
    httpd_uri_t uri_mcp_tools = {.uri = "/api/mcp_tools", .method = HTTP_GET, .handler = HandleMcpTools, .user_ctx = nullptr};
    httpd_uri_t uri_led_clear = {.uri = "/api/led/clear", .method = HTTP_POST, .handler = HandleLedClear, .user_ctx = nullptr};
    httpd_uri_t uri_log = {.uri = "/api/log", .method = HTTP_GET, .handler = HandleLog, .user_ctx = nullptr};
    httpd_uri_t uri_qr = {.uri = "/api/qr", .method = HTTP_POST, .handler = HandleQr, .user_ctx = nullptr};
    httpd_uri_t uri_gpio_get = {.uri = "/api/gpio", .method = HTTP_GET, .handler = HandleGpio, .user_ctx = nullptr};
    httpd_uri_t uri_gpio_post = {.uri = "/api/gpio", .method = HTTP_POST, .handler = HandleGpio, .user_ctx = nullptr};
    httpd_uri_t uri_image_get = {.uri = "/api/image", .method = HTTP_GET, .handler = HandleImageGet, .user_ctx = nullptr};
    httpd_uri_t uri_image_post = {.uri = "/api/image", .method = HTTP_POST, .handler = HandleImagePost, .user_ctx = nullptr};
    auto reg = [](httpd_uri_t* uri) {
        esp_err_t err = httpd_register_uri_handler(g_server, uri);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", uri->uri, esp_err_to_name(err));
        }
    };
    reg(&uri_root);
    reg(&uri_style);
    reg(&uri_app);
    reg(&uri_status);
    reg(&uri_settings);
    reg(&uri_assets);
    reg(&uri_reboot);
    reg(&uri_chat_test);
    reg(&uri_mcp_tools);
    reg(&uri_led_clear);
    reg(&uri_log);
    reg(&uri_qr);
    reg(&uri_gpio_get);
    reg(&uri_gpio_post);
    reg(&uri_image_get);
    reg(&uri_image_post);
    ESP_LOGI(TAG, "admin web: http://<device-ip>/");
    return true;
}

bool AdminServer::Stop() {
    std::lock_guard<std::mutex> lock(g_server_mutex);
    if (g_server == nullptr) {
        /* 未启动或已 Stop 过：直接忽略，配网路径每次都会调用到这里 */
        ESP_LOGW(TAG, "admin web stop skipped: not running");
        return false;
    }
    /* httpd_stop 会等 httpd 任务退出，所以绝不能在 handler 里调用本函数；
     * 现有调用点只有配网入口（WifiBoard::StartWifiConfigMode / Blufi 切 AP）。 */
    esp_err_t err = httpd_stop(g_server);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "admin web stop failed: %s (handle kept)", esp_err_to_name(err));
        return false;
    }
    g_server = nullptr;
    ESP_LOGI(TAG, "admin web stopped, port 80 released");
    return true;
}

void AdminServer::ApplyPersisted() {
    Settings ui("ui", false);
    auto theme = ui.GetString("theme", "");
    if (!theme.empty()) {
        ApplyTheme(theme);
    }
}
