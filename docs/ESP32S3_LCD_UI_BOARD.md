# ESP32-S3 LCD UI 板（esp32s3-lcd-ui）说明

新增板型，用于把 `esp32s3-lcd20` 的 UI/功能移植到 1.77 寸 128×160 ST7735 硬件上。

- SKU / 板型名：`esp32s3-lcd-ui`
- 目标芯片：ESP32-S3（16MB Flash / 8MB Quad PSRAM）
- 分区表：沿用 `partitions/v2/16m.csv`，未调整

## 硬件

引脚与音频方案直接沿用 `esp32s3-lcd`（见 `main/boards/esp32s3-lcd-ui/config.h`）：

| 项 | 配置 |
| --- | --- |
| LCD | ST7735S 128×160，SPI3（MOSI17 / CLK18 / DC16 / RST15 / CS21），背光常亮 |
| 音频 | ES8311 + I2S 双工（I2C SDA1/SCL2，PA8），单麦 |
| 按键 | BOOT(GPIO0)，无触摸、无板载可控 LED |
| SD 卡 | SDMMC 4-bit（CLK36 / CMD35 / D0-3 = 37/38/33/34） |

因此不移植 LCD20 的 ST7789 240×320、NS4168 + PDM 麦和 GPIO18 灯执行器
（GPIO18 在本板是屏幕 SPI CLK）。

### 音频说明

- ES8311 的 AD0 接地 → 7-bit I2C 地址 `0x18`。`esp_codec_dev` 使用 8-bit
  地址并在内部右移一位，所以给 `Es8311AudioCodec` 的是 `0x30`。
- 板级启动时先探测 7-bit `0x18`，再探测 `0x30`；探测不到就退回
  `NoAudioCodecSimplex` 并打印警告，不再让 `Es8311AudioCodec` 的构造函数
  断言重启。
- ES8311 双工要求输入/输出同一采样率，因此 codec 按 24kHz 双工运行；麦克风
  24kHz 由 `AudioService` 自动重采样到 16kHz。

## 从 LCD20 移植的功能

- 微信消息气泡样式（`CONFIG_USE_WECHAT_MESSAGE_STYLE=y`）。
- BOOT 双击显示/隐藏管理页二维码；单击/长按打断音乐播放。
- 可选实体切歌/停止键（默认 `GPIO_NUM_NC` 未启用）。
- 网页自定义 GPIO 的已占用引脚保护（`ReservedGpios()`）。
- 待机页、二维码页、聊天气泡在小屏下的紧凑版式（`CONFIG_LCD_UI_COMPACT=y`）。

## 128×160 降级点

- 待机页时钟用 Montserrat 24（不启用 48），不缩放 240×320 版式。
- 行情只显示 2 行；隐藏涨跌幅列（价格仍按涨跌着色）；天气隐藏湿度。
- 底部提示文案缩短为“说“你好小智””。
- 二维码缩到 112×112，URL 单行裁切，隐藏“手机扫一扫”提示行。
- 微信气泡隐藏头像，保留气泡与小尾巴，正文可用宽度优先。
- ES8311 双工用 24kHz（麦克风由 AudioService 重采样到 16kHz），而不是
  lcd-board 里 16k/24k 的不等采样率配置（`Es8311AudioCodec` 会断言）。

## 构建

```sh
source /path/to/esp-idf/export.sh
python scripts/build.py esp32s3-lcd-ui --name esp32s3-lcd-ui
```

`config.json` 里的 `sdkconfig_append` 是 `scripts/build.py` 实际使用的配置；
`main/boards/esp32s3-lcd-ui/sdkconfig.defaults` 供手动 `idf.py -DSDKCONFIG_DEFAULTS=...` 构建参考。
