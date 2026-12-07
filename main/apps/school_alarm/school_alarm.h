// main/apps/school_alarm/school_alarm.h —— 上学提醒的对外挂钩(供注册表唤醒路径使用)。
//
// 提醒不是一个可以被点开的卡片(B4:不加手动入口),它只由"工作日 6:30-7:15
// 之间按键唤醒亮屏"触发。注册表在唤醒分支里问一句 school_alarm_on_wake(),
// 为 true 就切到 APP_ID_SCHOOL_ALARM,由该应用立刻开始一次提醒会话。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 当前是否应当自动进入上学提醒(时间可信 + 工作日 + 6:30:00 <= now < 7:15:00)。
// 为 true 时会记下"进入后立刻触发一次"的意图,随后 start() 消费它。
bool school_alarm_on_wake(void);

// 丢弃未消费的进入意图(切换失败或用户直接退出时)。
void school_alarm_cancel_pending(void);

#ifdef __cplusplus
}
#endif
