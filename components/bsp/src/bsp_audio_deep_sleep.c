// components/bsp/src/bsp_audio_deep_sleep.c
// 音频的深睡端口。单独成文件有两个理由:
//  1. tests/test_bsp_audio_profiles.py 会把 bsp_audio.c 整份抽出来用桩头编译,
//     往里塞 I2C/GPIO 依赖会让那个测试变成"桩的维护现场"。
//  2. 这里的写序列是"照抄官方,不能猜"的部分,独立出来才好 review。
//
// 最大的坑:esp_codec_dev_close() 在"PCM 从没打开过"时会直接跳过 suspend,
// codec 保持工作态(mA 级)。所以绕过 codec 抽象层,直接写 ES8311 寄存器并逐条
// 回读校验。写序列与校验表来自 FoloToy/ai-passport 的 s_es8311_sleep_sequence /
// bsp_es8311_sleep_checks,不要凭 datasheet 改。
#include "bsp_audio.h"
#include "bsp_audio_internal.h"
#include "bsp_es8311_sleep_check.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "bsp_audio_sleep";

#define ES8311_SLEEP_ATTEMPTS 2
#define ES8311_SLEEP_RETRY_MS 5
#define ES8311_I2C_TIMEOUT_MS 100

typedef struct {
    uint8_t reg;
    uint8_t value;
} es8311_reg_value_t;

static const es8311_reg_value_t s_es8311_sleep_sequence[] = {
    {0x32, 0x00}, {0x17, 0x00}, {0x0E, 0xFF}, {0x12, 0x02},
    {0x14, 0x00}, {0x0D, 0xFA}, {0x15, 0x00}, {0x02, 0x10},
    {0x00, 0x00}, {0x00, 0x1F}, {0x01, 0x30}, {0x01, 0x00},
    {0x45, 0x01}, {0x0D, 0xFC}, {0x02, 0x00},
};

static bool     s_sleeping;
static esp_err_t s_sleep_result = ESP_OK;

static esp_err_t reg_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value) {
    const uint8_t buf[2] = { reg, value };
    return i2c_master_transmit(dev, buf, sizeof(buf), ES8311_I2C_TIMEOUT_MS) == ESP_OK
               ? ESP_OK : ESP_FAIL;
}

static esp_err_t reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *out) {
    return i2c_master_transmit_receive(dev, &reg, 1, out, 1, ES8311_I2C_TIMEOUT_MS) == ESP_OK
               ? ESP_OK : ESP_FAIL;
}

static esp_err_t force_sleep_once(i2c_master_dev_handle_t dev, unsigned attempt) {
    (void)attempt;   // 只在日志里用;桩测试会把 ESP_LOG* 编译成空语句
    bool valid = true;

    for (size_t i = 0; i < sizeof(s_es8311_sleep_sequence) /
                           sizeof(s_es8311_sleep_sequence[0]); i++) {
        const es8311_reg_value_t *item = &s_es8311_sleep_sequence[i];
        if (reg_write(dev, item->reg, item->value) == ESP_OK) continue;
        ESP_LOGE(TAG, "ES8311 休眠写失败 attempt=%u REG%02X expected=0x%02X",
                 attempt, item->reg, item->value);
        valid = false;
    }

    for (size_t i = 0; i < bsp_es8311_sleep_check_count; i++) {
        const bsp_es8311_reg_check_t *item = &bsp_es8311_sleep_checks[i];
        uint8_t actual = 0;
        if (reg_read(dev, item->reg, &actual) == ESP_OK &&
            bsp_es8311_sleep_check_matches(item, actual)) continue;
        ESP_LOGE(TAG, "ES8311 休眠校验失败 attempt=%u REG%02X want=0x%02X mask=0x%02X "
                      "actual=0x%02X",
                 attempt, item->reg, item->value, item->mask, actual);
        valid = false;
    }
    return valid ? ESP_OK : ESP_FAIL;
}

static esp_err_t force_sleep(i2c_master_dev_handle_t dev) {
    for (unsigned attempt = 1; attempt <= ES8311_SLEEP_ATTEMPTS; attempt++) {
        if (force_sleep_once(dev, attempt) == ESP_OK) {
            ESP_LOGI(TAG, "ES8311 已进入低功耗状态并通过寄存器校验");
            return ESP_OK;
        }
        if (attempt < ES8311_SLEEP_ATTEMPTS) vTaskDelay(pdMS_TO_TICKS(ES8311_SLEEP_RETRY_MS));
    }
    ESP_LOGE(TAG, "ES8311 强制休眠失败");
    return ESP_FAIL;
}

esp_err_t bsp_audio_sleep(void) {
    // 判据是"I2C 总线在不在",不是"音频有没有初始化过"。
    // 冷开机后一直没播过音(熄屏 5 分钟就进深睡)时 s_ctrl 是 NULL,但 ES8311
    // 上电默认并没有挂起 —— 用 bsp_audio_is_active() 挡掉就等于整段 force sleep
    // 白写,待机电流仍是 mA 级。分段续睡那条路径 bsp_i2c_init() 还没跑,
    // bsp_i2c_bus() 为 NULL,才是真正"没什么可关"的情形。
    i2c_master_bus_handle_t bus = bsp_i2c_bus();
    if (!bus) return ESP_OK;
    if (s_sleeping) return s_sleep_result;

    // 先拿音频控制锁并关掉 s_dev:codec 的 close() 会写一套较弱的 suspend,
    // 必须在 force sleep 之前跑完;锁留在手里,后台音频线程就写不进寄存器了。
    bsp_audio_prepare_sleep();

    esp_err_t first = bsp_audio_stop_i2s();

    // ES8311 不在板上(焊接/供电问题)时 probe 会 NACK。这时候"没东西可关",
    // 不能当成失败 —— 否则每次入睡都记一次错,三次就把定时深睡永久降级了。
    if (i2c_master_probe(bus, BSP_I2C_ES8311_ADDR, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 无应答,跳过强制休眠");
        s_sleeping = true;
        s_sleep_result = first;
        return first;
    }

    // 自己开一个设备句柄,不依赖 codec 抽象层。
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = BSP_I2C_ES8311_ADDR,
        .scl_speed_hz = 100000,   // 与电量计同速:只在入睡前跑一次,不追求带宽
    };
    i2c_master_dev_handle_t dev = NULL;
    esp_err_t e = i2c_master_bus_add_device(bus, &cfg, &dev);
    if (e == ESP_OK && dev) {
        e = force_sleep(dev);
        i2c_master_bus_rm_device(dev);
    } else {
        ESP_LOGE(TAG, "ES8311 设备句柄创建失败: %s", esp_err_to_name(e));
        e = ESP_FAIL;
    }
    if (e != ESP_OK && first == ESP_OK) first = e;

    s_sleeping = true;
    s_sleep_result = first;
    return first;
}

esp_err_t bsp_audio_prepare_deep_sleep(void) {
    esp_err_t first = bsp_audio_stop_i2s();

    const int pins[] = {
        BSP_I2S_MCLK, BSP_I2S_BCLK, BSP_I2S_WS, BSP_I2S_DOUT, BSP_I2S_DIN,
    };
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) mask |= 1ULL << (unsigned)pins[i];
    }

    // 悬空会漏电,BCLK 浮空还可能让 codec 误判时钟。内部上下拉一律关掉:
    // 板上没有外部上拉,开内部上拉等于给一条持续漏电的通路。
    const gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t e = gpio_config(&cfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "I2S 引脚高阻配置失败: %s", esp_err_to_name(e));
        if (first == ESP_OK) first = e;
    } else {
        ESP_LOGI(TAG, "I2S MCLK/BCLK/WS/DOUT/DIN 已切换为高阻");
    }
    return first;
}
