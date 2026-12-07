// main/offline_voice/voice_lines.h —— 把"几点几分""已经开吃几分钟"翻成片段序列。
//
// 数字用片段拼接而不是预录整句:0-9 十个数字 + 十/二十/…/六十 七个十位词,
// 就能覆盖 0-99,体积只有整句预录的十分之一。
//
// 朗读习惯:
//   6:05 -> 六点零五分     (分钟 < 10 补"零")
//   7:00 -> 七点整         (不读"零分")
//   6:35 -> 六点三十五分
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "offline_voice/voice_clips.h"

#ifdef __cplusplus
extern "C" {
#endif

// tail 传 VOICE_CLIP_COUNT 表示不加尾巴。返回写入的片段数(不超过 cap)。
unsigned voice_line_clock(int hour, int minute, voice_clip_t tail,
                          voice_clip_t *out, unsigned cap);

// 整句:"现在是"可以按需补在句首。
//   leading_now = true  -> 现在是x点x分[tail]      (6:30 段、循环段)
//   leading_now = false -> x点x分[tail]            (7:01-7:09 的"时间不多了哦")
// 句子本身仍由 voice_line_clock 拼,这里只负责把 NOW 放在最前面。
unsigned voice_line_clock_sentence(int hour, int minute, voice_clip_t tail,
                                   bool leading_now, voice_clip_t *out, unsigned cap);

// "已经开吃" + N + "分钟了哦"(prefix 取 VOICE_CLIP_EAT / VOICE_CLIP_START)。
unsigned voice_line_minutes(voice_clip_t prefix, int minutes,
                            voice_clip_t *out, unsigned cap);

// 纯数字片段(0-99),供测试与调试。
unsigned voice_line_number(int value, voice_clip_t *out, unsigned cap);

#ifdef __cplusplus
}
#endif
