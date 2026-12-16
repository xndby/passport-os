// main/apps/school_alarm/school_alarm_core.h —— 上学提醒的时间表状态机。
//
// 纯逻辑:不碰 GPIO/LVGL/音频/任务,只吃"本地时间的当日秒数"(tod),
// 吐"此刻该不该触发提醒、触发的语音是哪一句"。宿主测试可直接跑。
//
// 时间表(工作日 06:30-07:15):
//   06:30:00-07:00:59  每 5 分钟(6:30/6:35/.../6:55/7:00)   "现在是x点x分"
//   07:01:00-07:09:59  每 1 分钟(7:01..7:09)                 "x点x分,时间不多了哦"
//   07:10:00-07:14:59  20 秒循环亮屏 + 每 30 秒播报           "现在是x点x分,赶紧出门了"
//   07:15:00 起        闪烁 10 秒 + 播报一次                  "如果还没出门的话,你可能要完蛋了哦"
//
// 2026-12-07 追加需求:进入提醒功能时**立刻**触发一次提醒。
// 做法:begin() 把 next_due 设成"进入时刻",首次 poll 必然到期;
// 触发后 next_due 取"严格晚于本次触发时刻"的下一个排程点,
// 因此若进入点正好压在排程点上(如 6:35:00),该排程被这次立刻提醒吃掉,
// 不会同一分钟响两遍 —— 同一分钟内不重复触发。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 时间表边界(当日秒数) ----
#define SCHOOL_ALARM_START_TOD 23400  // 06:30:00 进入窗口起点
// 时钟被 SNTP 往回拨的容忍窗:06:30 报完第一声后 RTC 偏快被校回 06:29:xx,
// 这不算"窗口已关闭",会话必须活着等到时间走回 06:30(否则整个早上只报一次)。
#define SCHOOL_ALARM_BACKWARD_GRACE_SEC 600  // 06:20:00 ~ 06:29:59 不算离窗
#define SCHOOL_ALARM_GRID_END 25260   // 07:01:00 5 分钟节奏结束
#define SCHOOL_ALARM_LOOP_START 25800 // 07:10:00 循环亮屏段开始
#define SCHOOL_ALARM_DEADLINE 26100   // 07:15:00 截止,进入闪烁收尾
#define SCHOOL_ALARM_FINAL_END 26220  // 07:17:00 收尾段判定上限

typedef enum {
    SCHOOL_ALARM_PHASE_NONE = 0,   // 不在窗口内
    SCHOOL_ALARM_PHASE_GRID,       // 06:30:00-07:00:59
    SCHOOL_ALARM_PHASE_EVERY_MIN,  // 07:01:00-07:09:59
    SCHOOL_ALARM_PHASE_LOOP,       // 07:10:00-07:14:59
    SCHOOL_ALARM_PHASE_FINAL,      // 07:15:00 起
} school_alarm_phase_t;

// 触发类型 == 语音句子类型(一次触发一次播报)。
typedef enum {
    SCHOOL_ALARM_TRIGGER_NONE = 0,
    SCHOOL_ALARM_TRIGGER_NOW,     // "现在是x点x分"
    SCHOOL_ALARM_TRIGGER_URGENT,  // "x点x分,时间不多了哦"
    SCHOOL_ALARM_TRIGGER_HURRY,   // "现在是x点x分,赶紧出门了"
    SCHOOL_ALARM_TRIGGER_FINAL,   // "如果还没出门的话,你可能要完蛋了哦"
} school_alarm_trigger_t;

// 会话状态,保留到 reboot。<= 24 字节。
typedef struct {
    int32_t next_due_tod;  // 下一个排程点(当日秒);进入时 = 进入时刻
    int32_t last_fire_tod; // 上次实际触发时刻,-1 表示尚未触发
    uint8_t fired;         // 触发次数
    bool active;
    bool final_fired;      // 收尾播报只做一次
} school_alarm_state_t;

#define SCHOOL_ALARM_INITIALIZER {-1, -1, 0, false, false}

// tm_wday 语义:0=周日。工作日为 1..5。
bool school_alarm_weekday_ok(int wday);

// 是否落在"按键唤醒即自动进入"的窗口(06:30:00 <= tod < 07:15:00)。
bool school_alarm_in_window(int32_t tod);

school_alarm_phase_t school_alarm_phase_at(int32_t tod);

// 距 07:15:00 还有多少秒(下限 0)。
int32_t school_alarm_remaining_sec(int32_t tod);
// 拆成"几分几秒",供倒计时界面使用。
void school_alarm_split_remaining(int32_t tod, int32_t *out_min, int32_t *out_sec);

// 界面读数。放进 core 是为了可宿主测试:分钟必须对 60 取模(而不是对 100),
// 否则 06:30 会被画成 "06:90"。cap 不足 6 字节时不动 buf。
void school_alarm_format_clock(int32_t tod, char *buf, size_t cap);
// 距 07:15 的倒计时 "MM:SS"。
void school_alarm_format_countdown(int32_t tod, char *buf, size_t cap);

// 进入提醒:active=true,并把首个排程点压到"现在",使下一次 poll 立刻触发。
void school_alarm_begin(school_alarm_state_t *s, int32_t tod);

// 时间推进。返回本次应触发的提醒类型;SCHOOL_ALARM_TRIGGER_NONE 表示此刻不触发。
// 过窗口后自动 active=false。
school_alarm_trigger_t school_alarm_poll(school_alarm_state_t *s, int32_t tod);

// 语音文案。返回写入长度(snprintf 语义)。buf 可为 NULL 用于取长度。
// 播报文案的参考实现。固件实际用 offline_voice/voice_lines.c 拼语音片段，
// 不调用这里；保留它是因为 tests/test_school_alarm.c 用它锁住四句文案的措辞
// （改措辞时先在测试里改，再去改片段表）。
size_t school_alarm_voice_text(school_alarm_trigger_t kind, int32_t tod,
                               char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
