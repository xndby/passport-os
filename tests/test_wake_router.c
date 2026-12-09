// tests/test_wake_router.c —— 唤醒路由纯逻辑单测（宿主 GCC 可直接跑）。
#include "launcher/wake_router.h"

#include <assert.h>
#include <stdio.h>

static wake_route_input_t base_input(wake_source_t src) {
    wake_route_input_t in = {
        .source = src,
        .xiaozhi_shortcut = false,
        .already_in_school = false,
        .already_in_meal = false,
        .school_enabled = true,
        .school_probe = 0,
        .meal_probe = false,
    };
    return in;
}

int main(void) {
    // 1. 双击 OK 进小智具有最高优先级，不被任何提醒拦截。
    {
        wake_route_input_t in = base_input(WAKE_SRC_KEY_LIGHT);
        in.xiaozhi_shortcut = true;
        in.school_probe = 1;
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);
    }

    // 2. 浅睡按键 / 深睡按 UP / 06:30 定时唤醒：上学窗口命中 → 进上学提醒。
    {
        wake_route_input_t in = base_input(WAKE_SRC_KEY_LIGHT);
        in.school_probe = 1;
        assert(wake_route_decide(&in) == WAKE_DECISION_SCHOOL_ALARM);

        in = base_input(WAKE_SRC_GPIO_DEEP);
        in.school_probe = 1;
        assert(wake_route_decide(&in) == WAKE_DECISION_SCHOOL_ALARM);

        in = base_input(WAKE_SRC_TIMER_SCHOOL);
        in.school_probe = 1;
        assert(wake_route_decide(&in) == WAKE_DECISION_SCHOOL_ALARM);
    }

    // 3. 寒暑假关闭上学提醒：即使 probe 命中也不进上学提醒；
    //    按键唤醒仍可按吃饭窗口进吃饭，定时唤醒绝不进吃饭（ADR-008）。
    {
        wake_route_input_t in = base_input(WAKE_SRC_GPIO_DEEP);
        in.school_enabled = false;
        in.school_probe = 1;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);

        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_MEAL);

        in = base_input(WAKE_SRC_TIMER_SCHOOL);
        in.school_enabled = false;
        in.school_probe = 1;
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);
    }

    // 4. 吃饭催促：浅睡按键与深睡按 UP 均可进入；定时唤醒永不进入（ADR-008）。
    {
        wake_route_input_t in = base_input(WAKE_SRC_KEY_LIGHT);
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_MEAL);

        in = base_input(WAKE_SRC_GPIO_DEEP);
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_MEAL);

        in = base_input(WAKE_SRC_TIMER_SCHOOL);
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);
    }

    // 5. 时钟未校准 → WAIT_CLOCK（寒暑假关掉时不等时钟）。
    {
        wake_route_input_t in = base_input(WAKE_SRC_GPIO_DEEP);
        in.school_probe = 2;
        assert(wake_route_decide(&in) == WAKE_DECISION_WAIT_CLOCK);

        in.school_enabled = false;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);
    }

    // 6. 已在目标应用内不重复触发。
    {
        wake_route_input_t in = base_input(WAKE_SRC_KEY_LIGHT);
        in.already_in_school = true;
        in.school_probe = 1;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);

        in = base_input(WAKE_SRC_KEY_LIGHT);
        in.already_in_meal = true;
        in.meal_probe = true;
        assert(wake_route_decide(&in) == WAKE_DECISION_NONE);
    }

    puts("WakeRouter: all routing rules (light/deep/timer/school-off/meal/ADR-008) PASS");
    return 0;
}
