#include "standby_service.h"

#include "application.h"
#include "standby_page.h"
#include "qr_page.h"
#include "user_image.h"

#include "lvgl_theme.h"

#include "music/music_api_client.h"
#include "music/music_player.h"
#include "settings.h"

#include <esp_err.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cJSON.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <vector>

#define TAG "Standby"

namespace {
constexpr uint32_t kFetchIntervalS = 300;   /* 天气/行情刷新间隔（服务端也缓存 300s） */
constexpr const char* kWeekday[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

std::unique_ptr<StandbyPage> g_page;
#ifdef HAVE_LVGL
lv_image_dsc_t g_bg_dsc = {};
bool g_bg_ready = false;
#endif
uint32_t g_last_fetch_s = 0;

std::string FormatDate(const struct tm& t) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%d月%d日 %s", t.tm_mon + 1, t.tm_mday, kWeekday[t.tm_wday % 7]);
    return buf;
}

/* 注册失败原因 -> 屏幕上的短词。屏幕只有 240px（16px 字体约 15 个汉字），
 * 不能用 ESP_ERR_INVALID_ARG 这种长名字；未知错误回退 esp_err_to_name，
 * 由标签的 LV_LABEL_LONG_DOT 负责省略。 */
#ifdef CONFIG_USE_CUSTOM_WAKE_WORD
const char* ShortWakeError(int error) {
    switch (error) {
        case ESP_ERR_NO_MEM:
            return "内存不足";
        case ESP_ERR_INVALID_ARG:
            return "参数无效";
        case ESP_ERR_INVALID_STATE:
            return "状态异常";
        case ESP_ERR_INVALID_SIZE:
            return "长度错误";
        case ESP_ERR_NOT_FOUND:
            return "模型缺失";
        case ESP_ERR_NOT_SUPPORTED:
            return "不支持";
        case ESP_ERR_TIMEOUT:
            return "超时";
        case ESP_FAIL:
            return "内部错误";
        case ESP_OK:
            return "未知错误";
        default:
            return esp_err_to_name(static_cast<esp_err_t>(error));
    }
}
#endif  /* CONFIG_USE_CUSTOM_WAKE_WORD */
}  // namespace

StandbyService& StandbyService::GetInstance() {
    static StandbyService instance;
    return instance;
}

void StandbyService::LoadConfig() {
    Settings settings("standby", false);
    enabled_ = settings.GetInt("enabled", 1) != 0;
    city_ = settings.GetString("city", "上海");
    symbols_ = settings.GetString("symbols", "usIXIC,usINX,sh000001");
    if (city_.empty()) {
        city_ = "上海";
    }
    if (symbols_.empty()) {
        symbols_ = "usIXIC,usINX,sh000001";
    }
}

void StandbyService::Initialize(Display* display) {
    if (started_ || display == nullptr) {
        return;
    }
    display_ = display;
    LoadConfig();
    g_page = std::make_unique<StandbyPage>(display);
    dirty_ = true;
    started_ = true;
    /* 诊断：待机页用的中文字体是否覆盖我们需要的中文字（月/日/纳/标/上） */
#ifdef HAVE_LVGL
    if (auto theme = dynamic_cast<LvglTheme*>(display->GetTheme())) {
        if (theme->text_font() && theme->text_font()->font() != nullptr) {
            const lv_font_t* f = theme->text_font()->font();
            const uint32_t probe[] = {0x6708 /*月*/, 0x65E5 /*日*/, 0x7EB3 /*纳*/, 0x6807 /*标*/, 0x4E0A /*上*/};
            int ok = 0;
            for (uint32_t cp : probe) {
                lv_font_glyph_dsc_t dsc = {};
                if (lv_font_get_glyph_dsc(f, &dsc, cp, 0)) {
                    ok++;
                }
            }
            ESP_LOGI(TAG, "text font: line_h=%d glyphs=%d/5 (月日纳标上)", (int)f->line_height, ok);
        }
    }
#endif
    xTaskCreate(TaskEntry, "standby", 6144, this, 3, nullptr);
    ESP_LOGI(TAG, "standby service started (enabled=%d city=%s symbols=%s)", (int)enabled_.load(),
             city_.c_str(), symbols_.c_str());
}

void StandbyService::OnNetworkReady() {
    net_ready_ = true;
    dirty_ = true;
}

void StandbyService::SetIdle(bool idle) {
    if (idle_.exchange(idle) != idle) {
        dirty_ = true;
    }
}

void StandbyService::ReloadBackground() {
    if (!g_page || display_ == nullptr) {
        return;
    }
#ifdef HAVE_LVGL
    /* 解码会释放旧的 RGB565 缓存，而 LVGL 可能正引用它当背景；
     * 必须与 LVGL 任务串行，否则是 use-after-free。 */
    DisplayLockGuard lock(display_);
    uint8_t* rgb = nullptr;
    size_t len = 0;
    uint32_t w = 0, h = 0;
    if (UserImage::GetInstance().Decoded(UserImage::kBackground, &rgb, &len, &w, &h)) {
        g_bg_dsc = {};
        g_bg_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
        g_bg_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
        g_bg_dsc.header.w = w;
        g_bg_dsc.header.h = h;
        g_bg_dsc.data_size = len;
        g_bg_dsc.data = rgb;
        g_page->SetBackground(&g_bg_dsc);
        g_bg_ready = true;
        ESP_LOGI(TAG, "standby background image applied (%ux%u)", (unsigned)w, (unsigned)h);
    } else if (g_bg_ready) {
        g_bg_ready = false;
        g_page->SetBackground(nullptr);
        ESP_LOGI(TAG, "standby background image removed");
    }
#endif
}

void StandbyService::ReloadConfig() {
    LoadConfig();
    dirty_ = true;
    g_last_fetch_s = 0;   /* 立即重新拉一次 */
}

void StandbyService::SetEnabled(bool enabled) {
    Settings("standby", true).SetInt("enabled", enabled ? 1 : 0);
    enabled_ = enabled;
    dirty_ = true;
}

std::string StandbyService::city() const {
    return city_;
}

void StandbyService::SetCity(const std::string& city) {
    if (city.empty()) {
        return;
    }
    Settings("standby", true).SetString("city", city);
    city_ = city;
    dirty_ = true;
    g_last_fetch_s = 0;
}

std::string StandbyService::symbols() const {
    return symbols_;
}

void StandbyService::SetSymbols(const std::string& symbols) {
    Settings("standby", true).SetString("symbols", symbols);
    symbols_ = symbols;
    dirty_ = true;
    g_last_fetch_s = 0;
}

void StandbyService::TaskEntry(void* arg) {
    static_cast<StandbyService*>(arg)->Tick();
}

void StandbyService::RefreshWakeInfo(uint32_t now_s) {
#ifdef CONFIG_USE_CUSTOM_WAKE_WORD
    /* 注册只可能发生在音频服务初始化之后（本服务先于它启动），所以这里
     * 每秒轮询一次，等注册结果出现/变化后自然补刷。 */
    if (wake_poll_s_ != 0 && now_s - wake_poll_s_ < 1) {
        return;
    }
    wake_poll_s_ = now_s;

    const WakeWordRegistrationInfo info = Application::GetInstance().WakeWordRegistration();
    if (!wake_config_loaded_ || info.command != wake_command_seen_) {
        Settings wake_settings("wake", false);
        wake_display_config_ = wake_settings.GetString("display");
        wake_pinyin_config_ = wake_settings.GetString("pinyin");
        if (wake_display_config_.empty()) {
            wake_display_config_ = CONFIG_CUSTOM_WAKE_WORD_DISPLAY;
        }
        if (wake_pinyin_config_.empty()) {
            wake_pinyin_config_ = CONFIG_CUSTOM_WAKE_WORD;
        }
        wake_command_seen_ = info.command;
        wake_config_loaded_ = true;
    }

    std::string error;
    if (info.state == 2) { /* kFailed */
        error = ShortWakeError(info.error);
    }

    if (info.state == shown_wake_state_ && wake_display_config_ == shown_wake_display_ &&
        wake_pinyin_config_ == shown_wake_pinyin_ && error == shown_wake_error_) {
        return;
    }

    shown_wake_state_ = info.state;
    shown_wake_display_ = wake_display_config_;
    shown_wake_pinyin_ = wake_pinyin_config_;
    shown_wake_error_ = error;
    ESP_LOGI(TAG, "wake panel: state=%d word='%s' pinyin='%s' error='%s'", info.state,
             shown_wake_display_.c_str(), shown_wake_pinyin_.c_str(), shown_wake_error_.c_str());
    if (g_page) {
        g_page->SetWakeInfo(shown_wake_display_.c_str(), shown_wake_pinyin_.c_str(),
                            shown_wake_state_, shown_wake_error_.c_str());
    }
#else
    (void)now_s;
#endif
}

void StandbyService::Tick() {
    uint32_t last_clock_s = 0;
    char last_hhmm[16] = "";
    char last_date[48] = "";
    while (true) {
        const uint32_t now_s = static_cast<uint32_t>(esp_log_timestamp() / 1000);

        /* 只在"空闲 + 已启用 + 没在放音乐"时显示 */
        /* 二维码页显示时让位（否则待机页会把它盖住） */
        const bool want = enabled_.load() && idle_.load() && !MusicPlayer::GetInstance().playing() &&
                          !QrPage::GetInstance().visible();

        if (dirty_.exchange(false) || want != g_page->visible()) {
            ESP_LOGI(TAG, "standby want=%d (enabled=%d idle=%d playing=%d)", (int)want,
                     (int)enabled_.load(), (int)idle_.load(),
                     (int)MusicPlayer::GetInstance().playing());
            if (want) {
                g_page->Show();
                last_clock_s = 0;
                if (have_weather_) {
                    g_page->SetWeather(last_weather_);
                }
                if (!last_stocks_.empty()) {
                    g_page->SetStocks(last_stocks_);
                }
                ReloadBackground();
                if (g_last_fetch_s == 0) {
                    dirty_ = true;
                }
            } else {
                g_page->Hide();
            }
        }

        if (want) {
            /* 唤醒词/注册状态：页面可能在音频服务注册之前就创建，这里每秒
             * 对比一次，只有文本或状态变化时才写 LVGL。 */
            RefreshWakeInfo(now_s);

            /* 时钟：每秒刷新（只在文本变化时写 LVGL 也无妨，开销很小） */
            if (now_s != last_clock_s) {
                last_clock_s = now_s;
                time_t t = time(nullptr);
                struct tm tm_now = {};
                localtime_r(&t, &tm_now);
                char hhmm[16];
                /* 注意：日期串必须自己持有，取临时 std::string 的 c_str() 会变悬空指针
                 * （真机表现为“？？周二”这种乱码） */
                std::string date_holder;
                const char* date_line = "校时中…";
                if (tm_now.tm_year >= 2025 - 1900) {
                    snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
                    date_holder = FormatDate(tm_now);
                    date_line = date_holder.c_str();
                } else {
                    snprintf(hhmm, sizeof(hhmm), "--:--");
                }
                /* 只在分钟变化时写 LVGL，避免每秒重绘 */
                if (strcmp(hhmm, last_hhmm) != 0 || strcmp(date_line, last_date) != 0) {
                    snprintf(last_hhmm, sizeof(last_hhmm), "%s", hhmm);
                    snprintf(last_date, sizeof(last_date), "%s", date_line);
                    g_page->SetClock(hhmm, date_line);
                }
            }

        }

        {
            /* 天气/行情：每 5 分钟（或配置变化后）拉一次；与页面是否可见无关 */
            const bool need_fetch = net_ready_.load() && (g_last_fetch_s == 0 ||
                                                          now_s - g_last_fetch_s >= kFetchIntervalS);
            if (need_fetch) {
                g_last_fetch_s = now_s;   /* 先记时间，失败也不至于每次 tick 都重试 */
                std::string json;
                if (MusicApiClient::GetInstance().Standby(city_, symbols_, &json)) {
                    cJSON* root = cJSON_Parse(json.c_str());
                    if (root != nullptr) {
                        StandbyPage::Weather weather;
                        const cJSON* w = cJSON_GetObjectItem(root, "weather");
                        if (cJSON_IsObject(w)) {
                            const cJSON* text = cJSON_GetObjectItem(w, "text");
                            const cJSON* temp = cJSON_GetObjectItem(w, "temp");
                            const cJSON* hum = cJSON_GetObjectItem(w, "humidity");
                            const cJSON* icon = cJSON_GetObjectItem(w, "icon");
                            weather.valid = true;
                            weather.text = cJSON_IsString(text) ? text->valuestring : "";
                            weather.temp = cJSON_IsNumber(temp) ? (float)temp->valuedouble : 0;
                            weather.humidity = cJSON_IsNumber(hum) ? hum->valueint : -1;
                            weather.icon = cJSON_IsNumber(icon) ? icon->valueint : 2;
                        }
                        last_weather_ = weather;
                        have_weather_ = true;
                        g_page->SetWeather(weather);

                        std::vector<StandbyPage::StockItem> stocks;
                        const cJSON* arr = cJSON_GetObjectItem(root, "stocks");
                        const int n = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
                        for (int i = 0; i < n && i < 3; i++) {
                            const cJSON* it = cJSON_GetArrayItem(arr, i);
                            StandbyPage::StockItem s;
                            const cJSON* short_name = cJSON_GetObjectItem(it, "short");
                            const cJSON* name = cJSON_GetObjectItem(it, "name");
                            const cJSON* price = cJSON_GetObjectItem(it, "price");
                            const cJSON* pct = cJSON_GetObjectItem(it, "change_pct");
                            if (cJSON_IsString(short_name) && short_name->valuestring[0]) {
                                s.name = short_name->valuestring;
                            } else {
                                s.name = cJSON_IsString(name) ? name->valuestring : "";
                            }
                            s.price = cJSON_IsNumber(price) ? (float)price->valuedouble : 0;
                            s.change_pct = cJSON_IsNumber(pct) ? (float)pct->valuedouble : 0;
                            s.valid = !s.name.empty();
                            stocks.push_back(s);
                        }
                        last_stocks_ = stocks;
                        g_page->SetStocks(stocks);
                        ESP_LOGI(TAG, "standby updated: weather=%s temp=%.0f stocks=%d",
                                 weather.text.c_str(), weather.temp, (int)stocks.size());
                        cJSON_Delete(root);
                    }
                } else {
                    ESP_LOGW(TAG, "standby fetch failed");
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
