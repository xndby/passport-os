// components/bsp/src/bsp_audio_internal.h
// bsp_audio.c 与 bsp_audio_deep_sleep.c 之间的私有契约。不进 include/,只在本目录用。
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 停 I2S TX/RX。READY(=已经停了)不算错误。
esp_err_t bsp_audio_stop_i2s(void);

// 音频是否还持有 codec 控制接口。false 表示"从没初始化"或"已经 deinit",
// 两种情况都不该再去碰 ES8311 的 I2C 寄存器。
bool bsp_audio_is_active(void);

#ifdef __cplusplus
}
#endif
