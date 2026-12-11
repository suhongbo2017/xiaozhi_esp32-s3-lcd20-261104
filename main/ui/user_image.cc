#include "user_image.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_timer.h>

#include "jpg/jpeg_to_image.h"

#include <cstring>

#define TAG "UserImage"

namespace {
constexpr uint32_t kMagic = 0x4D495A58;      /* "XZIM" */
/* assets 分区尾部预留 1.5MB，三个槽（开机图 / 待机背景 / 聊天背景），每槽 480KB */
constexpr size_t kAreaSize = 0x180000;
constexpr size_t kSlotSize = 0x78000;
constexpr size_t kHdrSize = 32;
constexpr size_t kMaxImage = kSlotSize - kHdrSize;

struct ImageHeader {
    uint32_t magic;
    uint32_t length;
    uint32_t width;
    uint32_t height;
    uint32_t format;   /* 1 = JPEG */
    uint32_t reserved[3];
};


/* 从 JPEG 头里读尺寸（SOF0/1/2/...）；失败返回 false。
 * 目的：防止网页以外的手段直接塞超大图（解码一次要 w*h*2 字节内存）。 */
bool JpegSize(const uint8_t* d, size_t n, uint32_t* w, uint32_t* h) {
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) {
        return false;
    }
    size_t i = 2;
    while (i + 9 < n) {
        if (d[i] != 0xFF) {
            i++;
            continue;
        }
        const uint8_t m = d[i + 1];
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7) || m == 0xFF) {
            i += 2;
            continue;
        }
        if (m == 0xDA || i + 4 >= n) {
            return false;
        }
        const uint16_t len = static_cast<uint16_t>((d[i + 2] << 8) | d[i + 3]);
        if (len < 2) {
            return false;
        }
        const bool is_sof = (m >= 0xC0 && m <= 0xC3) || (m >= 0xC5 && m <= 0xC7) ||
                            (m >= 0xC9 && m <= 0xCB) || (m >= 0xCD && m <= 0xCF);
        if (is_sof) {
            if (i + 9 >= n) {
                return false;
            }
            *h = static_cast<uint32_t>((d[i + 5] << 8) | d[i + 6]);
            *w = static_cast<uint32_t>((d[i + 7] << 8) | d[i + 8]);
            return *w > 0 && *h > 0;
        }
        i += 2 + len;
    }
    return false;
}

struct SplashHideCtx {
    Display* display;
    lv_obj_t* obj;
};

/* esp_timer 回调运行在 esp_timer 任务：必须拿 LVGL 锁，
 * 否则与 LVGL 任务并发删对象会把全局事件链表 event_head 踩坏
 * （表现为下一次 lv_obj_del 在 lv_event_mark_deleted 里 LoadProhibited）。 */
void HideSplashCb(void* arg) {
    auto* ctx = static_cast<SplashHideCtx*>(arg);
    if (ctx == nullptr) {
        return;
    }
    if (ctx->display != nullptr && ctx->obj != nullptr) {
        DisplayLockGuard lock(ctx->display);
        lv_obj_delete(ctx->obj);
    }
    heap_caps_free(ctx);
}
}  // namespace

UserImage& UserImage::GetInstance() {
    static UserImage instance;
    return instance;
}

bool UserImage::SlotOffset(Kind kind, size_t* off, size_t* size) {
    if (!ready_) {
        return false;
    }
    const size_t idx = (kind == kChatBackground) ? 2 : ((kind == kBackground) ? 1 : 0);
    *off = area_base_ + idx * kSlotSize;
    *size = kSlotSize;
    return true;
}

bool UserImage::Init() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ready_) {
        return true;
    }
    auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (part == nullptr || part->size < kAreaSize + 0x100000) {
        ESP_LOGW(TAG, "assets partition too small for user images");
        return false;
    }
    part_ = const_cast<esp_partition_t*>(part);
    area_base_ = part->size - kAreaSize;
    slot_size_ = kSlotSize;
    ready_ = true;
    ESP_LOGI(TAG, "user image area: offset 0x%06x (%u KB per slot)", (unsigned)area_base_,
             (unsigned)(kSlotSize / 1024));
    return true;
}

bool UserImage::ReadHeader(Kind kind, uint32_t* len, uint32_t* w, uint32_t* h) {
    size_t off = 0, size = 0;
    if (!SlotOffset(kind, &off, &size)) {
        return false;
    }
    ImageHeader hdr = {};
    if (esp_partition_read(static_cast<const esp_partition_t*>(part_), off, &hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    if (hdr.magic != kMagic || hdr.length == 0 || hdr.length > kMaxImage) {
        return false;
    }
    if (len != nullptr) {
        *len = hdr.length;
    }
    if (w != nullptr) {
        *w = hdr.width;
    }
    if (h != nullptr) {
        *h = hdr.height;
    }
    return true;
}

bool UserImage::Has(Kind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReadHeader(kind, nullptr, nullptr, nullptr);
}

uint32_t UserImage::length(Kind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    uint32_t len = 0;
    return ReadHeader(kind, &len, nullptr, nullptr) ? len : 0;
}

bool UserImage::BeginWrite(Kind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t off = 0, size = 0;
    if (!SlotOffset(kind, &off, &size)) {
        return false;
    }
    esp_err_t err = esp_partition_erase_range(static_cast<const esp_partition_t*>(part_), off, size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "erase slot failed: %s", esp_err_to_name(err));
        return false;
    }
    writing_ = kind;
    written_ = 0;
    write_limit_ = kMaxImage;
    return true;
}

bool UserImage::WriteChunk(const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t off = 0, size = 0;
    if (!SlotOffset(writing_, &off, &size) || len == 0) {
        return false;
    }
    if (written_ + len > write_limit_) {
        ESP_LOGE(TAG, "image too large (%u + %u > %u)", (unsigned)written_, (unsigned)len,
                 (unsigned)write_limit_);
        return false;
    }
    esp_err_t err = esp_partition_write(static_cast<const esp_partition_t*>(part_),
                                        off + kHdrSize + written_, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write image failed: %s", esp_err_to_name(err));
        return false;
    }
    written_ += len;
    return true;
}

bool UserImage::EndWrite(uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t off = 0, size = 0;
    if (!SlotOffset(writing_, &off, &size) || written_ < 64) {
        return false;
    }
    ImageHeader hdr = {};
    hdr.magic = kMagic;
    hdr.length = static_cast<uint32_t>(written_);
    hdr.width = width;
    hdr.height = height;
    hdr.format = 1;   /* JPEG */
    esp_err_t err = esp_partition_write(static_cast<const esp_partition_t*>(part_), off, &hdr, sizeof(hdr));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write header failed: %s", esp_err_to_name(err));
        return false;
    }
    /* 回读 JPEG 头校验尺寸：屏幕只有 240x320，超过 1024 的解码代价过大，直接拒绝 */
    uint8_t* probe = static_cast<uint8_t*>(heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (probe != nullptr) {
        size_t want = written_ < 4096 ? written_ : 4096;
        uint32_t jw = 0, jh = 0;
        if (esp_partition_read(static_cast<const esp_partition_t*>(part_), off + kHdrSize, probe, want) == ESP_OK &&
            JpegSize(probe, want, &jw, &jh)) {
            if (jw > 1024 || jh > 1024) {
                ESP_LOGW(TAG, "reject oversized image %ux%u (screen is 240x320)", (unsigned)jw, (unsigned)jh);
                heap_caps_free(probe);
                ImageHeader empty = {};
                esp_partition_erase_range(static_cast<const esp_partition_t*>(part_), off, 4096);
                esp_partition_write(static_cast<const esp_partition_t*>(part_), off, &empty, sizeof(empty));
                written_ = 0;
                return false;
            }
            hdr.width = jw;
            hdr.height = jh;
            esp_partition_write(static_cast<const esp_partition_t*>(part_), off, &hdr, sizeof(hdr));
        }
        heap_caps_free(probe);
    }

    gen_++;
    ESP_LOGI(TAG, "image saved: kind=%d %u bytes (%ux%u)", (int)writing_, (unsigned)written_,
             (unsigned)hdr.width, (unsigned)hdr.height);
    written_ = 0;
    return true;
}

void UserImage::Clear(Kind kind) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t off = 0, size = 0;
    if (!SlotOffset(kind, &off, &size)) {
        return;
    }
    ImageHeader hdr = {};
    if (esp_partition_erase_range(static_cast<const esp_partition_t*>(part_), off, 4096) == ESP_OK) {
        esp_partition_write(static_cast<const esp_partition_t*>(part_), off, &hdr, sizeof(hdr));
    }
    gen_++;
    ESP_LOGI(TAG, "image cleared: kind=%d", (int)kind);
}

size_t UserImage::Read(Kind kind, uint8_t* out, size_t max_len) {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t off = 0, size = 0;
    uint32_t len = 0;
    if (!SlotOffset(kind, &off, &size) || !ReadHeader(kind, &len, nullptr, nullptr) || out == nullptr) {
        return 0;
    }
    if (len > max_len) {
        return 0;
    }
    if (esp_partition_read(static_cast<const esp_partition_t*>(part_), off + kHdrSize, out, len) != ESP_OK) {
        return 0;
    }
    return len;
}

bool UserImage::Decoded(Kind kind, uint8_t** rgb, size_t* rgb_len, uint32_t* width, uint32_t* height) {
    std::lock_guard<std::mutex> lock(mutex_);
    const int idx = (kind == kChatBackground) ? 2 : ((kind == kBackground) ? 1 : 0);
    if (cached_rgb_[idx] != nullptr && cached_gen_[idx] == gen_) {
        if (rgb) {
            *rgb = cached_rgb_[idx];
        }
        if (rgb_len) {
            *rgb_len = cached_len_[idx];
        }
        if (width) {
            *width = cached_w_[idx];
        }
        if (height) {
            *height = cached_h_[idx];
        }
        return true;
    }

    size_t off = 0, size = 0;
    uint32_t len = 0;
    if (!SlotOffset(kind, &off, &size) || !ReadHeader(kind, &len, nullptr, nullptr)) {
        return false;
    }
    auto* jpeg = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (jpeg == nullptr) {
        jpeg = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_8BIT));
    }
    if (jpeg == nullptr) {
        ESP_LOGE(TAG, "no memory for %u byte image", (unsigned)len);
        return false;
    }
    if (esp_partition_read(static_cast<const esp_partition_t*>(part_), off + kHdrSize, jpeg, len) != ESP_OK) {
        heap_caps_free(jpeg);
        return false;
    }

    uint8_t* out = nullptr;
    size_t out_len = 0, w = 0, h = 0, stride = 0;
#ifdef CONFIG_IDF_TARGET_ESP32
    /* 经典 ESP32 没有 JPEG 解码器（jpeg_to_image.c 不参与构建）：存图可用，上屏不支持 */
    esp_err_t err = ESP_ERR_NOT_SUPPORTED;
#else
    esp_err_t err = jpeg_to_image(jpeg, len, &out, &out_len, &w, &h, &stride);
#endif
    heap_caps_free(jpeg);
    if (err != ESP_OK || out == nullptr) {
        ESP_LOGW(TAG, "jpeg decode failed: %s", esp_err_to_name(err));
        return false;
    }

    if (cached_rgb_[idx] != nullptr) {
        heap_caps_free(cached_rgb_[idx]);
    }
    cached_rgb_[idx] = out;
    cached_len_[idx] = out_len;
    cached_w_[idx] = static_cast<uint32_t>(w);
    cached_h_[idx] = static_cast<uint32_t>(h);
    cached_gen_[idx] = gen_;
    const char* kind_name = kind == kChatBackground ? "chat background"
                            : (kind == kBackground ? "background" : "boot image");
    ESP_LOGI(TAG, "%s decoded: %ux%u (%u bytes)", kind_name, (unsigned)w, (unsigned)h,
             (unsigned)out_len);

    if (rgb) {
        *rgb = out;
    }
    if (rgb_len) {
        *rgb_len = out_len;
    }
    if (width) {
        *width = cached_w_[idx];
    }
    if (height) {
        *height = cached_h_[idx];
    }
    return true;
}

void UserImage::ShowBootSplash(Display* display, int seconds) {
    if (display == nullptr) {
        return;
    }
    uint8_t* rgb = nullptr;
    size_t len = 0;
    uint32_t w = 0, h = 0;
    if (!Decoded(kBoot, &rgb, &len, &w, &h)) {
        return;
    }

#ifdef HAVE_LVGL
    DisplayLockGuard guard(display);
    boot_dsc_ = {};
    boot_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    boot_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    boot_dsc_.header.w = static_cast<uint32_t>(w);
    boot_dsc_.header.h = static_cast<uint32_t>(h);
    boot_dsc_.data_size = len;
    boot_dsc_.data = rgb;

    lv_obj_t* img = lv_image_create(lv_screen_active());
    lv_image_set_src(img, &boot_dsc_);
    lv_obj_center(img);
    lv_obj_move_foreground(img);

    auto* ctx = static_cast<SplashHideCtx*>(heap_caps_malloc(sizeof(SplashHideCtx), MALLOC_CAP_8BIT));
    if (ctx == nullptr) {
        lv_obj_delete(img);
        return;
    }
    ctx->display = display;
    ctx->obj = img;
    esp_timer_handle_t timer = nullptr;
    esp_timer_create_args_t args = {};
    args.callback = HideSplashCb;
    args.arg = ctx;
    args.name = "splash_hide";
    if (esp_timer_create(&args, &timer) == ESP_OK) {
        esp_timer_start_once(timer, static_cast<uint64_t>(seconds > 0 ? seconds : 2) * 1000000ULL);
    } else {
        heap_caps_free(ctx);
    }
    ESP_LOGI(TAG, "boot splash shown for %d s (%ux%u)", seconds, (unsigned)w, (unsigned)h);
#else
    (void)seconds;
#endif
}
