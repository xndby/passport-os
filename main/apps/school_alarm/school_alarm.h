// main/apps/school_alarm/school_alarm.h —— 上学提醒的对外挂钩(供注册表唤醒路径使用)。
//
// 提醒不是一个可以被点开的卡片(B4:不加手动入口),它只由"工作日 6:30-7:15
// 之间按键唤醒亮屏"触发。注册表在唤醒分支里问一句 school_alarm_on_wake(),
// 得到"进入"就切到 APP_ID_SCHOOL_ALARM,由该应用立刻开始一次提醒会话。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    // 不在窗口内(或时间可信但不是工作日),什么也不做。
    SCHOOL_ALARM_WAKE_NONE = 0,
    // 立刻进入提醒。
    SCHOOL_ALARM_WAKE_ENTER,
    // 时钟不可信(RTC 掉过电):对时已经在唤醒路径里发起,先登记"等结果",
    // 由系统心跳在时钟变可信后补一次判定。不加这一条,电池断过的设备
    // 在 6:30 唤醒时永远判不出窗口,提醒整天都不会响。
    SCHOOL_ALARM_WAKE_WAIT_CLOCK,
} school_alarm_wake_t;

// 唤醒亮屏时调用一次。
school_alarm_wake_t school_alarm_on_wake(void);

// 系统心跳(1 秒)调用:若上次唤醒在等对时、且现在时钟已可信,
// 补一次窗口判定;需要进入提醒时返回 true(调用方负责切换应用)。
bool school_alarm_pending_enter(void);

// 丢弃未消费的进入意图(切换失败、或用户改按了小智快捷键时)。
void school_alarm_cancel_pending(void);

// 诊断(临时, 2026-12-16):确认暗屏待机 / light sleep 期间 tick 还在不在跑。
// 放在 RTC_NOINIT —— 深睡和普通复位都保留,只有断电才失效(magic 校验)。
// 不改深度睡眠状态块布局(不碰 kVersion),独立一块。
typedef struct {
    uint32_t magic;         // 'SDIA'
    uint32_t tick_count;    // 累计 tick 回调次数(不清零,看两次读数的差值)
    int32_t  last_tod;      // 最后一次 tick 的本地秒(-1=从未,-2=时钟不可信)
    int32_t  next_due;      // 最后一次 tick 看到的 core.next_due_tod
    uint32_t last_uptime_s; // 最后一次 tick 时的 esp_timer 秒
    uint32_t end_count;     // end_session() 累计调用次数
    uint8_t  active;        // 最后 tick 时 s_session.active
    uint8_t  screen_on;     // 最后 tick 时 app_registry_screen_is_on()
    uint8_t  last_end_reason; // 1=window closed 2=final done 3=stop
    uint8_t  pad[5];
} school_alarm_diag_t;

// 拷一份诊断快照给串口 'i'(deep_sleep_log_state)打印。
void school_alarm_diag_get(school_alarm_diag_t *out);

#ifdef __cplusplus
}
#endif
