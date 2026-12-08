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

#ifdef __cplusplus
}
#endif
