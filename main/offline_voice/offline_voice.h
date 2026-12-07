// main/offline_voice/offline_voice.h —— 离线语音播报(不联网、不走服务端 TTS)。
//
// 素材来源:assets/voice_bank.bin,烧录在独立 `voice` 分区(0x620000),
// 由 tools/gen_voice_clips.py 用 EdgeTTS 预生成、IMA ADPCM 压缩、按
// 1600 样本分块(与 apps/voice/adpcm.c 位序一致)。
//
// 为什么放分区而不是编进 app:factory 分区 4 MB,当前镜像已用约 4.12 MB,
// 只剩 ~68 KB;而语音库约 144 KB。受保护的 cardid/storage/recovery 布局
// 又不能动,分区尾部 0x620000-0x700000 正好还有 896 KB 空闲。
//
// 播放行为:
//   - 独立任务,流式解码写入 bsp_audio(16 kHz / 16 bit / 单声道);
//   - 抢占式:新请求直接打断上一句(提醒场景不会排队,最新一句更重要);
//   - 语音库缺失或分区未烧录时 offline_voice_available() == false,
//     调用方应退回 ui_sfx 蜂鸣,不得静默失败。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "offline_voice/voice_clips.h"

#ifdef __cplusplus
extern "C" {
#endif

// 一句话最多拼多少个片段(时钟句最坏:NOW + 时(2) + 点 + 分(2) + 分 + 尾巴 = 8)。
#define OFFLINE_VOICE_MAX_CLIPS 24

// 语音分区是否可用(已烧录且魔数/版本正确)。首次调用会做一次 mmap。
bool offline_voice_available(void);

// 播报。clips 按顺序拼接;调用会立即返回,真正播放走后台任务。
// 语音库不可用时返回 false(调用方负责兜底提示音)。
bool offline_voice_say(const voice_clip_t *clips, unsigned count);

// 估算时长(毫秒),含分块补齐与片段间静音。用于"播完再等 10 秒"这类调度。
uint32_t offline_voice_duration_ms(const voice_clip_t *clips, unsigned count);

bool offline_voice_busy(void);

// 打断当前播报(退出提醒时调用,避免关屏后还在响)。
void offline_voice_stop(void);

void offline_voice_log_diagnostics(void);

#ifdef __cplusplus
}
#endif
