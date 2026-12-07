// main/apps/meal/meal.h —— 吃饭催促的对外接口(注册表用)。
//
// 与上学提醒不同,吃饭催促**有**手动入口(启动器卡片),同时也在窗口内
// 被按键唤醒时自动进入(周末 12:00-13:00、每天 17:45-18:45)。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 唤醒亮屏时调用:在窗口内返回 true,并记下"进入后立刻开始计时"的意图。
bool meal_on_wake(void);

// 丢弃未消费的进入意图(改按小智快捷键 / 切换失败时)。
void meal_cancel_pending(void);

#ifdef __cplusplus
}
#endif
