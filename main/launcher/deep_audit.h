// main/launcher/deep_audit.h —— 深睡的"黑匣子"与自证闸(纯 C,可宿主测试)。
//
// 深睡时 USB 是断的,日志拿不到。所以入睡/唤醒的关键事实必须写进 RTC_NOINIT
// (跨睡保留)和 NVS(跨重启保留),回来插上线就能看到昨晚发生了什么。
//
// 这个文件只放**纯逻辑**:环形缓冲的读写、漂移判定、降级阈值。不碰 NVS/GPIO,
// 宿主测试可以直接跑。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEEP_AUDIT_MAX 16          // NVS 里保留最近 16 条
#define DEEP_DRIFT_LIMIT_SEC 90    // 单段漂移超过它算异常
#define DEEP_FAIL_LIMIT 3          // 连续异常到这个数就永久降级

typedef enum {
    DEEP_WAKE_UNKNOWN = 0,
    DEEP_WAKE_TIMER,    // RTC 定时器
    DEEP_WAKE_GPIO,     // UP 键
    DEEP_WAKE_RESTART,  // 阶段 B 失败后 esp_restart()
} deep_wake_t;

typedef struct {
    int64_t planned_epoch;   // 本段期望醒来的墙钟(不是最终目标)
    int64_t actual_epoch;    // 实际醒来墙钟;0 = 未知(比如从没对过时)
    int32_t drift_sec;       // actual - planned
    uint8_t wake;            // deep_wake_t
    uint8_t fail_bitmap;     // 阶段 B 哪一步失败(位图),0 = 正常
    uint8_t target_type;     // sleep_target_t
    uint8_t reserved;
} deep_audit_record_t;

typedef struct {
    uint16_t count;          // 有效条数(<= DEEP_AUDIT_MAX)
    uint16_t next;           // 下一条写入位置
    deep_audit_record_t items[DEEP_AUDIT_MAX];
} deep_audit_ring_t;

void deep_audit_init(deep_audit_ring_t *ring);

// 追加一条。满了两件事同时发生:覆盖最旧的,count 保持 DEEP_AUDIT_MAX。
void deep_audit_append(deep_audit_ring_t *ring, const deep_audit_record_t *rec);

// index=0 取最新。越界返回 NULL。
const deep_audit_record_t *deep_audit_newest(const deep_audit_ring_t *ring,
                                             unsigned index);
unsigned deep_audit_count(const deep_audit_ring_t *ring);

// 自证闸:给定当前连续失败次数、本段漂移、失败位图,算出新的连续失败次数。
//   位图非 0(端口失败)→ +1
//   |漂移| > DEEP_DRIFT_LIMIT_SEC → +1
//   否则清零
uint8_t deep_audit_next_fail_streak(uint8_t current, int32_t drift_sec,
                                    uint8_t fail_bitmap);

// 连续失败到阈值 → 永久停用定时深睡(直到串口手动清)。
bool deep_audit_downgraded(uint8_t fail_streak);

// 格式化成一行,返回写入长度(不含结尾 0);cap 不够时截断并保证 0 结尾。
int deep_audit_format(const deep_audit_record_t *rec, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
