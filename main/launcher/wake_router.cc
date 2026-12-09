// main/launcher/wake_router.cc —— 唤醒路由固件侧接线。
//
// 统一收敛 app_registry::dispatch_key（浅睡亮屏）和 app_main（深睡冷启动）
// 两条唤醒路径：发起 8h 对时守卫、按来源探测上学/吃饭窗口、并清理未命中
// 模块的挂起状态，避免某一条路径漏判或残留脏标志。
#include "launcher/wake_router.h"

#include "apps/app_base.h"
#include "apps/meal/meal.h"
#include "apps/school_alarm/school_alarm.h"
#include "esp_log.h"
#include "launcher/settings.h"
#include "launcher/time_guard.h"

namespace {
constexpr char kTag[] = "wake_router";
}

wake_decision_t wake_router_on_wake(wake_source_t source, bool xiaozhi_shortcut, int active_id) {
    // 每次有效唤醒都触发一次 8h 对时守卫（后台异步，不阻塞按键/启动）。
    time_guard_on_wake();

    if (xiaozhi_shortcut) {
        if (active_id != APP_ID_SCHOOL_ALARM) school_alarm_cancel_pending();
        if (active_id != APP_ID_MEAL) meal_cancel_pending();
        return WAKE_DECISION_NONE;
    }

    const bool school_enabled = settings_get_school_alarm();
    const bool already_in_school = (active_id == APP_ID_SCHOOL_ALARM);
    const bool already_in_meal = (active_id == APP_ID_MEAL);

    int school_probe = SCHOOL_ALARM_WAKE_NONE;
    if (school_enabled && !already_in_school) {
        school_probe = static_cast<int>(school_alarm_on_wake());
    }

    bool meal_probe = false;
    if (source != WAKE_SRC_TIMER_SCHOOL && !already_in_meal &&
        school_probe == SCHOOL_ALARM_WAKE_NONE) {
        meal_probe = meal_on_wake();
    }

    const wake_route_input_t in = {
        .source = source,
        .xiaozhi_shortcut = false,
        .already_in_school = already_in_school,
        .already_in_meal = already_in_meal,
        .school_enabled = school_enabled,
        .school_probe = school_probe,
        .meal_probe = meal_probe,
    };
    const wake_decision_t decision = wake_route_decide(&in);

    // 清理未命中分支的挂起标志，防止下次手动打开卡片时误自动开始会话。
    // 注意：如果当前前台已经是目标应用（例如上学/吃饭暗屏被按键唤醒），
    // 不得清掉它自身的 pending 状态，由应用自己管理。
    if (!already_in_school &&
        decision != WAKE_DECISION_SCHOOL_ALARM &&
        decision != WAKE_DECISION_WAIT_CLOCK) {
        school_alarm_cancel_pending();
    }
    if (!already_in_meal && decision != WAKE_DECISION_MEAL) {
        meal_cancel_pending();
    }

    ESP_LOGI(kTag, "src=%d school_en=%d probe=(s:%d,m:%d) -> decision=%d",
             static_cast<int>(source), school_enabled ? 1 : 0,
             school_probe, meal_probe ? 1 : 0, static_cast<int>(decision));
    return decision;
}
