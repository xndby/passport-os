// components/bsp/src/bsp_es8311_sleep_check.h
// ES8311 suspend 的"回读校验策略",与硬件无关,BSP 私有。
//
// 为什么单独成文件:写寄存器是 I2C 事务,校验规则是纯数据 + 纯函数。把规则拆出来
// 才能被宿主测试覆盖 —— 这张表是整个深睡方案里唯一不能靠 datasheet 猜的部分,
// 抄错一个 mask 就会出现"以为睡了、其实没睡"(mA 级漏电)。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t reg;
    uint8_t value;
    uint8_t mask;
} bsp_es8311_reg_check_t;

extern const bsp_es8311_reg_check_t bsp_es8311_sleep_checks[];
extern const size_t bsp_es8311_sleep_check_count;

// 只允许在寄存器读成功之后调用:I2C 读失败永远不算"匹配"。
bool bsp_es8311_sleep_check_matches(const bsp_es8311_reg_check_t *check,
                                    uint8_t actual);
