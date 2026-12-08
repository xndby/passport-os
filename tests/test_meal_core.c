// 吃饭计时的宿主测试:窗口、提醒节奏、停止条件、记录格式。
#include "apps/meal/meal_core.h"

#include <assert.h>
#include <stdio.h>

static void expect_in_window(int32_t tod, int wday, bool want) {
    const bool got = meal_in_window(tod, wday);
    if (got != want) {
        printf("FAIL window tod=%d wday=%d got=%d want=%d\n", (int)tod, wday, (int)got,
               (int)want);
        assert(0);
    }
}

int main(void) {
    // ---- 窗口 ----
    const int32_t noon = 12 * 3600, noon_end = 13 * 3600;
    const int32_t eve = 17 * 3600 + 45 * 60, eve_end = 18 * 3600 + 45 * 60;
    expect_in_window(noon, 6, true);              // 周六 12:00
    expect_in_window(noon_end - 1, 0, true);      // 周日 12:59:59
    expect_in_window(noon_end, 0, false);         // 13:00 不在窗口内
    expect_in_window(noon, 2, false);             // 周二 12:00 不算(工作日中午不管)
    expect_in_window(eve, 2, true);               // 周二 17:45 每天都有
    expect_in_window(eve_end - 1, 4, true);
    expect_in_window(eve_end, 4, false);
    expect_in_window(eve - 1, 6, false);
    expect_in_window(17 * 3600, 6, false);        // 17:00 太早
    assert(meal_weekend(0) && meal_weekend(6) && !meal_weekend(1));

    // ---- 提醒节奏:10 / 15 / 20 / 22 / 24 / 26 / 28 / 30 / 31 ... 59 ----
    assert(meal_next_reminder_min(0) == 10);
    assert(meal_next_reminder_min(9) == 10);
    assert(meal_next_reminder_min(10) == 15);
    assert(meal_next_reminder_min(15) == 20);
    assert(meal_next_reminder_min(20) == 22);
    assert(meal_next_reminder_min(22) == 24);
    assert(meal_next_reminder_min(24) == 26);
    assert(meal_next_reminder_min(26) == 28);
    assert(meal_next_reminder_min(23) == 24);   // 非提醒分钟也按"下一个偶数"算
    assert(meal_next_reminder_min(27) == 28);
    assert(meal_next_reminder_min(28) == 30);   // 29 不提醒
    assert(meal_next_reminder_min(29) == 30);
    assert(meal_next_reminder_min(30) == 31);
    assert(meal_next_reminder_min(58) == 59);
    assert(meal_next_reminder_min(59) == MEAL_LIMIT_MIN);

    // ---- 逐秒推进整场:核对提醒分钟序列与自动停止 ----
    {
        static const int want_min[] = {10, 15, 20, 22, 24, 26, 28, 30, 31, 32, 33};
        meal_state_t s = MEAL_STATE_INITIALIZER;
        meal_begin(&s);
        int fired = 0;
        int stop_at = -1;
        for (int32_t t = 0; t <= MEAL_LIMIT_MIN * 60 + 5; ++t) {
            int32_t m = 0;
            const meal_event_t ev = meal_poll(&s, t, &m);
            if (ev == MEAL_EVENT_REMIND) {
                if (fired < (int)(sizeof(want_min) / sizeof(want_min[0]))) {
                    assert(m == want_min[fired]);
                }
                ++fired;
            } else if (ev == MEAL_EVENT_STOP_AUTO) {
                stop_at = t;
            }
        }
        // 10/15/20 (3) + 22/24/26/28 (4) + 30..59 (30) = 37 次;
        // 60 分钟那一下是 STOP_AUTO,不算提醒。
        assert(fired == 37);
        assert(stop_at == MEAL_LIMIT_MIN * 60);
        assert(!s.active);
    }

    // ---- 中途醒来不要连珠炮:直接跳到当前分钟 ----
    {
        meal_state_t s = MEAL_STATE_INITIALIZER;
        meal_begin(&s);
        int32_t m = 0;
        // 一次跳到 20 分 30 秒:报"现在 20 分钟",而不是"错过的 10 分钟"。
        assert(meal_poll(&s, 20 * 60 + 30, &m) == MEAL_EVENT_REMIND && m == 20);
        // 再来已过 27 分钟:报 27,不补 15/20/22/24/26。
        assert(meal_poll(&s, 27 * 60, &m) == MEAL_EVENT_REMIND && m == 27);
        assert(s.next_min == 28);
    }

    // ---- 一次跳到 29 分钟(需求:这一分钟不提醒)----
    {
        meal_state_t s = MEAL_STATE_INITIALIZER;
        meal_begin(&s);
        int32_t m = 0;
        assert(meal_poll(&s, 29 * 60, &m) == MEAL_EVENT_NONE && m == 0);
        assert(s.next_min == 30);            // 档位吃掉,不重复触发
        assert(meal_poll(&s, 30 * 60, &m) == MEAL_EVENT_REMIND && m == 30);
    }

    // ---- 用户停止后不再有任何事件 ----
    {
        meal_state_t s = MEAL_STATE_INITIALIZER;
        meal_begin(&s);
        s.active = false;
        int32_t m = 0;
        assert(meal_poll(&s, 30 * 60, &m) == MEAL_EVENT_NONE && m == 0);
    }

    // ---- 60 分钟读成 1 小时 ----
    {
        int h = 0, mm = 0;
        assert(meal_split_hours(60, &h, &mm) && h == 1 && mm == 0);
        assert(!meal_split_hours(45, &h, &mm) && mm == 45);
        assert(!meal_split_hours(0, &h, &mm) && mm == 0);
    }

    puts("meal_core: PASS");
    return 0;
}
