// main/launcher/wake_router.h —— 统一的唤醒路由决策。
//
// 所有"设备醒来后要不要自动进提醒应用"的入口（熄屏浅睡按键亮屏、深睡按 UP
// 冷启动、深睡 06:30 定时唤醒）全部收敛到这里，不再在 main.cc 和
// app_registry.cc 里各自维护一份平行的 if/else。
//
// 纯逻辑可宿主单测；ESP32 侧的接线由 wake_router.cc 完成。
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WAKE_SRC_KEY_LIGHT = 0,  // 熄屏浅睡中被按键点亮（app_registry::dispatch_key）
    WAKE_SRC_GPIO_DEEP,      // 深睡中按 UP 键冷启动（app_main）
    WAKE_SRC_TIMER_SCHOOL,   // 06:30 定时深睡唤醒（app_main）
} wake_source_t;

typedef enum {
    WAKE_DECISION_NONE = 0,          // 正常留在桌面/当前页
    WAKE_DECISION_SCHOOL_ALARM,      // 自动进入上学提醒
    WAKE_DECISION_MEAL,              // 自动进入吃饭计时
    WAKE_DECISION_WAIT_CLOCK,        // 时钟未校准，等后台 SNTP 完成后由 sys_mon 补判
} wake_decision_t;

typedef struct {
    wake_source_t source;
    bool xiaozhi_shortcut;           // 双击 OK 直达小智，最高优先级，不拦截
    bool already_in_school;          // 当前前台已是上学提醒
    bool already_in_meal;            // 当前前台已是吃饭计时
    bool school_enabled;             // 设置里的"上学提醒"开关（寒暑假可关）
    int school_probe;                // 0=NONE, 1=ENTER, 2=WAIT_CLOCK（与 school_alarm_wake_t 一致）
    bool meal_probe;                 // true=吃饭窗口命中
} wake_route_input_t;

// 纯逻辑决策：只看输入结构体，零副作用，便于宿主单测锁死所有组合。
wake_decision_t wake_route_decide(const wake_route_input_t *in);

// 固件侧统一入口：触发后台对时检查 + 按需探测上学/吃饭提醒 + 清理未命中的挂起态。
// - source: 唤醒来源
// - xiaozhi_shortcut: 双击 OK 直达小智时传 true
// - active_id: 当前前台 app（冷启动阶段传 APP_ID_COUNT）
// 返回最终路由决策。
wake_decision_t wake_router_on_wake(wake_source_t source, bool xiaozhi_shortcut, int active_id);

#ifdef __cplusplus
}
#endif
