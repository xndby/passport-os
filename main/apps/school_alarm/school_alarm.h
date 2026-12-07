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

#ifdef __cplusplus
}
#endif
