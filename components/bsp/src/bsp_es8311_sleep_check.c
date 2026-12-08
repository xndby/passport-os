// components/bsp/src/bsp_es8311_sleep_check.c
// 移植自 FoloToy/ai-passport components/bsp/src/bsp_es8311_sleep_check.c
// (上游来自 trae_card/components/platform/platform_esp32/src/audio_es8311.c)
#include "bsp_es8311_sleep_check.h"

// REG0E 的 bit7 不是定义过的控制位,实测板上恒读 0。所以仍然写厂商给的挂起值
// 0xFF,但校验只看 bit6:0 —— 否则每次都会"校验失败 → 重试 → 放弃",最后要么
// 白等 10 ms,要么误判成"codec 没睡"。
const bsp_es8311_reg_check_t bsp_es8311_sleep_checks[] = {
    {0x00, 0x1F, 0xFF}, {0x01, 0x00, 0xFF}, {0x0D, 0xFC, 0xFF},
    {0x0E, 0x7F, 0x7F}, {0x12, 0x02, 0xFF}, {0x45, 0x01, 0xFF},
};

const size_t bsp_es8311_sleep_check_count =
    sizeof(bsp_es8311_sleep_checks) / sizeof(bsp_es8311_sleep_checks[0]);

bool bsp_es8311_sleep_check_matches(const bsp_es8311_reg_check_t *check,
                                    uint8_t actual) {
    return (actual & check->mask) == (check->value & check->mask);
}
