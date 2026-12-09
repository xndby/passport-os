// main/launcher/wake_router_core.c —— 唤醒路由纯逻辑（零 ESP-IDF 依赖，可宿主单测）。
#include "launcher/wake_router.h"

// 与 school_alarm_wake_t 的枚举值对齐：0=NONE, 1=ENTER, 2=WAIT_CLOCK。
enum {
    PROBE_SCHOOL_NONE = 0,
    PROBE_SCHOOL_ENTER = 1,
    PROBE_SCHOOL_WAIT_CLOCK = 2,
};

wake_decision_t wake_route_decide(const wake_route_input_t *in) {
    if (!in || in->xiaozhi_shortcut) return WAKE_DECISION_NONE;

    // 1. 上学提醒（工作日 06:30-07:15）：
    //    - 定时深睡（WAKE_SRC_TIMER_SCHOOL）只服务于上学提醒（ADR-008 唯一例外）
    //    - 按键唤醒（浅睡/深睡）优先判上学提醒
    if (in->school_enabled && !in->already_in_school) {
        if (in->school_probe == PROBE_SCHOOL_ENTER) return WAKE_DECISION_SCHOOL_ALARM;
        if (in->school_probe == PROBE_SCHOOL_WAIT_CLOCK) return WAKE_DECISION_WAIT_CLOCK;
    }

    // 2. 吃饭催促（周末 12:00-13:00 / 每天 17:45-18:45）：
    //    仅用户主动按键唤醒时触发（浅睡按键 或 深睡按 UP 冷启动）；
    //    绝不由定时深睡自动拉起（严格遵守 ADR-008）。
    if (in->source != WAKE_SRC_TIMER_SCHOOL && !in->already_in_meal && in->meal_probe) {
        return WAKE_DECISION_MEAL;
    }

    return WAKE_DECISION_NONE;
}
