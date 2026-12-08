// components/bsp/src/bsp_audio.c
// 移植自 trae_card/components/platform/platform_esp32/src/audio_es8311.c
#include "bsp_audio.h"
#include "bsp_audio_volume.h"
#include "bsp_es8311_sleep_check.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdatomic.h>

static const char *TAG = "bsp_audio";

static esp_codec_dev_handle_t s_dev;
static i2s_chan_handle_t      s_tx, s_rx;
static const audio_codec_ctrl_if_t *s_ctrl;
static const audio_codec_data_if_t *s_data;
static const audio_codec_if_t *s_codec;
static const audio_codec_gpio_if_t *s_gpio;
static bool s_tx_primed, s_rx_primed;
// 记录当前已打开的格式,用于判断"要不要 close 重开"(见头文件里的坑说明)。
static uint32_t s_hz;
static uint8_t  s_bits, s_ch;
static bool     s_opened;
typedef enum { AUDIO_DUPLEX, AUDIO_CAPTURE, AUDIO_PLAYBACK, AUDIO_FEEDBACK } audio_profile_t;
static audio_profile_t s_profile;
static uint8_t  s_requested_volume = 100;
static bool s_feedback_owner;
static uint8_t s_before_feedback_volume;
// Timer/reminder alerts use a fixed level, even when master volume is 0.
static bool s_alert_volume;
static atomic_uchar s_master_volume = 80;

// Settings can change volume while short feedback opens/closes the codec.
// Serialize control operations; capture and playback remain full duplex.
static StaticSemaphore_t s_control_storage;
static SemaphoreHandle_t s_control_mutex;
static portMUX_TYPE s_control_init_lock = portMUX_INITIALIZER_UNLOCKED;
static void control_lock(void) {
    taskENTER_CRITICAL(&s_control_init_lock);
    if (!s_control_mutex) s_control_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_control_storage);
    taskEXIT_CRITICAL(&s_control_init_lock);
    xSemaphoreTakeRecursive(s_control_mutex, portMAX_DELAY);
}
static void control_unlock(void) { xSemaphoreGiveRecursive(s_control_mutex); }

static esp_err_t i2s_profile_init(audio_profile_t profile) {
    const bool tx = profile != AUDIO_CAPTURE;
    const bool rx = profile == AUDIO_CAPTURE || profile == AUDIO_DUPLEX;
    const bool compact = profile == AUDIO_CAPTURE || profile == AUDIO_FEEDBACK;
    i2s_chan_config_t chan = {
        .id = BSP_I2S_PORT,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = compact ? 4 : 6,
        .dma_frame_num = compact ? 160 : 240,
        // Capture: 40 ms at 16 kHz. Playback retains the existing 6*240 ring.
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    esp_err_t e = i2s_new_channel(&chan, tx ? &s_tx : NULL, rx ? &s_rx : NULL);
    if (e != ESP_OK) { ESP_LOGE(TAG, "i2s_new_channel 失败: %s", esp_err_to_name(e)); return e; }

    // 这里的采样率只用于建通道;实际速率由 esp_codec_dev_open() 按需重配。
    i2s_std_config_t std = {
        .clk_cfg = {
            .sample_rate_hz = 16000,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK, .bclk = BSP_I2S_BCLK, .ws = BSP_I2S_WS,
            .dout = tx ? BSP_I2S_DOUT : I2S_GPIO_UNUSED,
            .din = rx ? BSP_I2S_DIN : I2S_GPIO_UNUSED,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    if (s_tx && (e = i2s_channel_init_std_mode(s_tx, &std)) != ESP_OK) {
        ESP_LOGE(TAG, "i2s tx 初始化失败: %s", esp_err_to_name(e)); return e;
    }
    if (s_rx && (e = i2s_channel_init_std_mode(s_rx, &std)) != ESP_OK) {
        ESP_LOGE(TAG, "i2s rx 初始化失败: %s", esp_err_to_name(e)); return e;
    }
    // esp_codec_dev_open 内部重配前会先 i2s_channel_disable,而 disable 要求通道处于
    // RUNNING;刚 init 的通道是 READY,会打一条 "channel has not been enabled yet" 错误日志。
    // 这里先 enable 一次让那次 disable 合法(此时 codec 未配,不出声)。
    if (s_tx) {
        e = i2s_channel_enable(s_tx);
        if (e != ESP_OK) return e;
        s_tx_primed = true;
    }
    if (s_rx) {
        e = i2s_channel_enable(s_rx);
        if (e != ESP_OK) return e;
        s_rx_primed = true;
    }
    return ESP_OK;
}

static esp_err_t audio_init(audio_profile_t profile) {
    if (s_dev) return s_profile == profile ? ESP_OK : ESP_ERR_INVALID_STATE;
    s_profile = profile;

    esp_err_t e = bsp_i2c_init();
    if (e != ESP_OK) return e;

    s_ctrl = audio_codec_new_i2c_ctrl(&(audio_codec_i2c_cfg_t){
        .port = BSP_I2C_PORT,
        .addr = BSP_I2C_ES8311_ADDR << 1,   // 该接口要 8 位地址形式
        .bus_handle = bsp_i2c_bus(),
    });
    if (!s_ctrl) {
        ESP_LOGE(TAG, "ES8311 控制口创建失败 —— 用 bsp_i2c_scan() 确认 0x%02X 是否应答;"
                      "检查 SDA=GPIO%d / SCL=GPIO%d 接线与 codec 供电",
                 BSP_I2C_ES8311_ADDR, BSP_I2C_SDA, BSP_I2C_SCL);
        return ESP_FAIL;
    }

    // 对齐官方 folo-ai-passport-xiaozhi (es8311_audio_codec.cc:64-73):
    // 初始化时对 ES8311 进行软件复位 (REG 0x00 = 0x1F) 并延时 5ms，
    // 复位数字块、CSM 时钟状态机及调制器，消除芯片上电/热重启残留时钟状态引起的数字电流声。
    uint8_t reset_val = 0x1F;
    s_ctrl->write_reg(s_ctrl, 0x00, 1, &reset_val, 1);
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGI(TAG, "ES8311 芯片级软件复位完成 (REG00=0x1F)");

    if ((e = i2s_profile_init(profile)) != ESP_OK) {
        bsp_audio_deinit();
        return e;
    }

    s_data = audio_codec_new_i2s_data(&(audio_codec_i2s_cfg_t){
        .port = BSP_I2S_PORT, .tx_handle = s_tx, .rx_handle = s_rx,
    });
    if (!s_data) { ESP_LOGE(TAG, "I2S 数据口创建失败"); bsp_audio_deinit(); return ESP_FAIL; }

    s_gpio = audio_codec_new_gpio();
    if (!s_gpio) { bsp_audio_deinit(); return ESP_ERR_NO_MEM; }

    s_codec = es8311_codec_new(&(es8311_codec_cfg_t){
        .ctrl_if     = s_ctrl,
        .gpio_if     = s_gpio,
        .codec_mode  = s_tx && s_rx ? ESP_CODEC_DEV_WORK_MODE_BOTH :
                       s_tx ? ESP_CODEC_DEV_WORK_MODE_DAC : ESP_CODEC_DEV_WORK_MODE_ADC,
        .pa_pin      = BSP_I2S_PA_CTRL,
        .pa_reverted = false,
        .master_mode = false,          // MCU I2S 为 master,codec 为 slave
        .use_mclk    = true,
        // Match the reference firmware's voltage calibration. This is not a
        // measured PA supply: change playback gain through the volume curve,
        // not by inventing a different board voltage.
        .hw_gain     = { .pa_voltage = 5.0f, .codec_dac_voltage = 3.3f },
        // ⚠ 单声道纯麦克风录音必须为 true。false 会让驱动写 REG44=0x58 进入
        //   ADCL+DACR 参考模式,单声道读到的那一路是 DAC 参考 → 【录音恒为 0】。
        .no_dac_ref  = true,
    });
    if (!s_codec) { ESP_LOGE(TAG, "es8311_codec_new 失败"); bsp_audio_deinit(); return ESP_FAIL; }

    s_dev = esp_codec_dev_new(&(esp_codec_dev_cfg_t){
        .dev_type = s_tx && s_rx ? ESP_CODEC_DEV_TYPE_IN_OUT :
                    s_tx ? ESP_CODEC_DEV_TYPE_OUT : ESP_CODEC_DEV_TYPE_IN,
        .codec_if = s_codec,
        .data_if  = s_data,
    });
    if (!s_dev) { ESP_LOGE(TAG, "esp_codec_dev_new 失败"); bsp_audio_deinit(); return ESP_FAIL; }

    if (s_tx && bsp_audio_volume_configure(s_dev) != 0) {
        ESP_LOGE(TAG, "输出音量曲线配置失败");
        bsp_audio_deinit();
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "ES8311 就绪(80%% 以下保留低噪声曲线, 最高 +6dB)");
    return ESP_OK;
}

esp_err_t bsp_audio_init(void) {
    control_lock();
    esp_err_t result = audio_init(AUDIO_DUPLEX);
    control_unlock();
    return result;
}
esp_err_t bsp_audio_init_capture(void) {
    control_lock();
    esp_err_t result = audio_init(AUDIO_CAPTURE);
    control_unlock();
    return result;
}
esp_err_t bsp_audio_init_playback(void) {
    control_lock();
    esp_err_t result = audio_init(AUDIO_PLAYBACK);
    control_unlock();
    return result;
}
esp_err_t bsp_audio_init_feedback(void) {
    control_lock();
    esp_err_t result = s_dev ? ESP_ERR_INVALID_STATE : audio_init(AUDIO_FEEDBACK);
    if (result == ESP_OK) {
        s_before_feedback_volume = s_requested_volume;
        s_feedback_owner = true;
    }
    control_unlock();
    return result;
}

static uint8_t output_volume(void) {
    if (s_alert_volume) return s_requested_volume;
    return bsp_audio_volume_effective(s_requested_volume, s_master_volume);
}

static int apply_volume(void) {
    return bsp_audio_volume_apply(s_dev, output_volume(), 100);
}

void bsp_audio_deinit(void) {
    control_lock();
    if (s_dev) {
        // delete closes even a partially opened device, but does not own these
        // separately allocated interfaces. Release them after the device.
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    s_opened = false;
    if (s_codec) { audio_codec_delete_codec_if(s_codec); s_codec = NULL; }
    if (s_data) { audio_codec_delete_data_if(s_data); s_data = NULL; }
    if (s_ctrl) { audio_codec_delete_ctrl_if(s_ctrl); s_ctrl = NULL; }
    if (s_gpio) { audio_codec_delete_gpio_if(s_gpio); s_gpio = NULL; }
    // Before the first open, channels are primed by this file, not the data
    // interface. Account for init failures as well as normal recording stops.
    if (s_tx_primed) i2s_channel_disable(s_tx);
    if (s_rx_primed) i2s_channel_disable(s_rx);
    s_tx_primed = s_rx_primed = false;
    if (s_tx) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    s_hz = 0; s_bits = 0; s_ch = 0;
    if (s_feedback_owner) {
        s_requested_volume = s_before_feedback_volume;
        s_feedback_owner = false;
        s_alert_volume = false;
    }
    ESP_LOGI(TAG, "audio deinit, heap returned");
    control_unlock();
}

void bsp_audio_prepare_sleep(void) {
    // Do not free objects that an audio worker may still reference. Closing
    // powers down ES8311; keeping the lock prevents a late worker reopening it.
    // The caller immediately enters deep sleep and never returns to normal use.
    control_lock();
    if (s_dev) esp_codec_dev_close(s_dev);
    s_opened = false;
}

// ---------------------------------------------------------------------------
// 深睡端口
//
// 这里最大的坑:esp_codec_dev_close() 在"PCM 从没打开过"时会直接跳过 suspend,
// codec 保持工作态(mA 级)。所以必须绕过 codec 抽象层,直接写 ES8311 寄存器,
// 并逐条回读校验。写序列照抄官方 s_es8311_sleep_sequence,不能凭 datasheet 猜。
// ---------------------------------------------------------------------------
#define ES8311_SLEEP_ATTEMPTS 2
#define ES8311_SLEEP_RETRY_MS 5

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

static bool     s_deep_sleeping;
static esp_err_t s_deep_sleep_result = ESP_OK;

// 停 I2S 通道。READY 状态(=已停)不算错误,否则每次都会误报失败。
static esp_err_t disable_i2s_channels(void) {
    esp_err_t first = ESP_OK;
    if (s_tx && s_tx_primed) {
        esp_err_t e = i2s_channel_disable(s_tx);
        if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) s_tx_primed = false;
        else if (first == ESP_OK) first = e;
    }
    if (s_rx && s_rx_primed) {
        esp_err_t e = i2s_channel_disable(s_rx);
        if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) s_rx_primed = false;
        else if (first == ESP_OK) first = e;
    }
    return first;
}

static esp_err_t es8311_force_sleep_once(unsigned attempt) {
    bool valid = true;

    for (size_t i = 0; i < sizeof(s_es8311_sleep_sequence) /
                           sizeof(s_es8311_sleep_sequence[0]); i++) {
        const es8311_reg_value_t *item = &s_es8311_sleep_sequence[i];
        uint8_t value = item->value;
        int wr = s_ctrl->write_reg(s_ctrl, item->reg, 1, &value, 1);
        if (wr == ESP_CODEC_DEV_OK) continue;
        ESP_LOGE(TAG, "ES8311 休眠写失败 attempt=%u REG%02X expected=0x%02X err=%d",
                 attempt, item->reg, item->value, wr);
        valid = false;
    }

    for (size_t i = 0; i < bsp_es8311_sleep_check_count; i++) {
        const bsp_es8311_reg_check_t *item = &bsp_es8311_sleep_checks[i];
        uint8_t actual = 0;
        int rd = s_ctrl->read_reg(s_ctrl, item->reg, 1, &actual, 1);
        if (rd == ESP_CODEC_DEV_OK && bsp_es8311_sleep_check_matches(item, actual)) continue;
        ESP_LOGE(TAG, "ES8311 休眠校验失败 attempt=%u REG%02X want=0x%02X mask=0x%02X "
                      "actual=0x%02X err=%d",
                 attempt, item->reg, item->value, item->mask, actual, rd);
        valid = false;
    }
    return valid ? ESP_OK : ESP_FAIL;
}

// 调用方必须持 control_lock:s_ctrl 与 s_dev 的生命周期都由这把锁保护。
static esp_err_t es8311_force_sleep(void) {
    if (!s_ctrl || !s_ctrl->read_reg || !s_ctrl->write_reg) return ESP_ERR_INVALID_STATE;
    for (unsigned attempt = 1; attempt <= ES8311_SLEEP_ATTEMPTS; attempt++) {
        esp_err_t e = es8311_force_sleep_once(attempt);
        if (e == ESP_OK) {
            ESP_LOGI(TAG, "ES8311 已进入低功耗状态并通过寄存器校验");
            return ESP_OK;
        }
        if (attempt < ES8311_SLEEP_ATTEMPTS) vTaskDelay(pdMS_TO_TICKS(ES8311_SLEEP_RETRY_MS));
    }
    ESP_LOGE(TAG, "ES8311 强制休眠失败");
    return ESP_FAIL;
}

esp_err_t bsp_audio_sleep(void) {
    // 音频从没初始化过(例如开机 50 ms 就续睡的分段路径):没什么可关的。
    if (!s_ctrl) return ESP_OK;
    if (s_deep_sleeping) return s_deep_sleep_result;

    esp_err_t first = ESP_OK;
    control_lock();
    // ① 先删 codec 对象:esp_codec_dev_delete() 内部会写一套"较弱"的 suspend,
    //    必须跑在 force sleep 之前,否则会把后面写好的寄存器覆盖掉。
    //    只删 dev + codec_if:I2C 总线、I2S 通道、ctrl_if 都还要用。
    if (s_dev) {
        esp_codec_dev_delete(s_dev);
        s_dev = NULL;
    }
    if (s_codec) {
        int r = audio_codec_delete_codec_if(s_codec);
        s_codec = NULL;
        if (r != ESP_CODEC_DEV_OK) {
            ESP_LOGE(TAG, "ES8311 codec 释放失败 %d", r);
            first = ESP_FAIL;
        }
    }
    s_opened = false;
    // ② 直接写寄存器 + 回读校验(唯一不能靠 datasheet 猜的部分)
    esp_err_t e = es8311_force_sleep();
    if (e != ESP_OK && first == ESP_OK) first = e;
    control_unlock();

    // ③ 停 I2S:通道还在跑的话,即使 codec 睡了,BCLK 仍会持续输出。
    e = disable_i2s_channels();
    if (e != ESP_OK && first == ESP_OK) first = e;

    s_deep_sleeping = true;
    s_deep_sleep_result = first;
    return first;
}

esp_err_t bsp_audio_prepare_deep_sleep(void) {
    esp_err_t first = disable_i2s_channels();
    const int pins[] = {
        BSP_I2S_MCLK, BSP_I2S_BCLK, BSP_I2S_WS, BSP_I2S_DOUT, BSP_I2S_DIN,
    };
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) mask |= 1ULL << (unsigned)pins[i];
    }

    // 悬空会漏电,而且 BCLK 浮空可能让 codec 误判时钟。内部上下拉一律关掉:
    // 板上没有外部上拉,开内部上拉等于给一个持续漏电的通路。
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

static esp_err_t set_format(uint32_t hz, uint8_t bits, uint8_t ch) {
    if (!s_dev) return ESP_ERR_INVALID_STATE;
    if (s_opened && s_hz == hz && s_bits == bits && s_ch == ch) return ESP_OK;   // 同格式复用

    if (s_opened) {
        esp_codec_dev_close(s_dev);
        s_opened = false;
        // close 把 I2S 通道退回 READY,而接下来的 open 内部又会 disable 一次 →
        // 会打 "channel has not been enabled yet"。补一次 enable 让它合法。
        if (s_tx) s_tx_primed = i2s_channel_enable(s_tx) == ESP_OK;
        if (s_rx) s_rx_primed = i2s_channel_enable(s_rx) == ESP_OK;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = bits,
        .channel = ch,
        .channel_mask = 0,           // 对齐官方 folo-ai-passport-xiaozhi: 0 会启用 I2S_STD_SLOT_BOTH 驱动双槽，避免单槽悬空引入高频时钟振铃
        .sample_rate = hz,
        .mclk_multiple = 0,          // 0 → 驱动按默认 256xfs 取 MCLK
    };
    int r = esp_codec_dev_open(s_dev, &fs);
    s_tx_primed = s_rx_primed = false; // codec/data interfaces now own channel state
    if (r != 0) {
        // esp_codec_dev_open marks input/output opened before set_fs/enable.
        // Clear that partial state or the next retry can return a false success.
        ESP_LOGE(TAG, "esp_codec_dev_open 失败: %d", r);
        esp_codec_dev_close(s_dev);
        return ESP_FAIL;
    }

    // ⚠ open 之后【不要】手动覆写 ES8311 的时钟分频寄存器(REG01~06):
    //   驱动已按采样率与 MCLK 精确算好,覆写会导致 ADC/DAC 时序错乱、录音回放全是杂音。
    //   这里只恢复麦克风模拟 PGA 增益和逻辑音量。close/open 会重置 codec 的输出
    //   状态；若不恢复，16kHz 录音切到 24kHz TTS 后可能保持静音。
    if (s_rx) esp_codec_dev_set_in_gain(s_dev, 30.0f);
    const uint8_t actual_volume = output_volume();
    if (s_tx && apply_volume() != 0) {
        ESP_LOGE(TAG, "恢复输出音量失败: %u%%", actual_volume);
        esp_codec_dev_close(s_dev);
        return ESP_FAIL;
    }

    s_opened = true; s_hz = hz; s_bits = bits; s_ch = ch;
    ESP_LOGI(TAG, "codec 打开 %luHz/%ubit/%uch, 输出音量 %u%%",
             (unsigned long)hz, bits, ch, actual_volume);
    return ESP_OK;
}

esp_err_t bsp_audio_set_format(uint32_t hz, uint8_t bits, uint8_t ch) {
    control_lock();
    esp_err_t result = set_format(hz, bits, ch);
    control_unlock();
    return result;
}

esp_err_t bsp_audio_write(const void *pcm, size_t bytes) {
    if (!s_dev || !s_opened || !s_tx) return ESP_ERR_INVALID_STATE;
    return esp_codec_dev_write(s_dev, (void *)pcm, bytes) == 0 ? ESP_OK : ESP_FAIL;
}

// 阻塞读, 不设超时(有意为之, 2026-08-29 审查确认)。esp_codec_dev_read 底层是
// i2s_channel_read(..., portMAX_DELAY): I2S RX 由 MCLK 硬件时钟驱动, 只要通道
// 使能就按 16kHz 稳定产出 DMA 描述符, "读不回来"意味着时钟或 DMA 已经死了 ——
// 那种状态下加超时只会把一个可诊断的死等(任务栈上看得见卡在哪)变成一串
// ESP_FAIL 与静音帧。调用方(audio_streamer 的 audio_worker)是专用任务, 优先级
// 低于喂狗 IDLE, 卡住不会拖垮系统; 会话结束由 s_active 标志退出循环, 最后一次
// read 返回后才检查, 所以最坏多等一块(100ms)。
esp_err_t bsp_audio_read(void *pcm, size_t bytes) {
    if (!s_dev || !s_opened || !s_rx) return ESP_ERR_INVALID_STATE;
    return esp_codec_dev_read(s_dev, pcm, bytes) == 0 ? ESP_OK : ESP_FAIL;
}

void bsp_audio_set_volume(uint8_t percent) {
    control_lock();
    if (percent > 100) percent = 100;
    s_requested_volume = percent;
    s_alert_volume = false;
    if (s_opened && s_tx && apply_volume() != 0) {
        ESP_LOGW(TAG, "应用音量设置失败");
    }
    control_unlock();
}

void bsp_audio_set_alert_volume(uint8_t percent) {
    control_lock();
    if (percent > 100) percent = 100;
    // Only short feedback owns alert level; deinit restores normal scaling.
    if (s_feedback_owner) {
        s_requested_volume = percent;
        s_alert_volume = true;
        if (s_opened && s_tx && apply_volume() != 0) {
            ESP_LOGW(TAG, "提醒音量设置失败");
        }
    }
    control_unlock();
}

void bsp_audio_set_master_volume(uint8_t percent) {
    control_lock();
    if (percent > 100) percent = 100;
    s_master_volume = percent;
    if (s_opened && s_tx && apply_volume() != 0) {
        ESP_LOGW(TAG, "系统音量设置失败");
    }
    ESP_LOGI(TAG, "主音量=%u%%, 应用=%u%%, 输出=%u%%", s_master_volume,
             s_requested_volume, output_volume());
    control_unlock();
}

uint8_t bsp_audio_get_master_volume(void) {
    return s_master_volume;
}
