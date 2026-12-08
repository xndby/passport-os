#include "apps/meal/meal_core.h"

bool meal_weekend(int wday) { return wday == 0 || wday == 6; }

bool meal_in_window(int32_t tod, int wday) {
    if (tod < 0) return false;
    if (tod >= MEAL_EVENING_START && tod < MEAL_EVENING_END) return true;
    if (meal_weekend(wday) && tod >= MEAL_NOON_START && tod < MEAL_NOON_END) return true;
    return false;
}

int meal_next_reminder_min(int m) {
    if (m < 10) return 10;
    if (m < 15) return 15;
    if (m < 20) return 20;
    if (m < 22) return 22;
    if (m < 28) {
        // 22/24/26/28 每两分钟。入参不一定是提醒分钟(设备可能刚醒),
        // 所以按"严格大于 m 的下一个偶数分钟"算:23 -> 24,27 -> 28。
        return (m % 2 == 0) ? m + 2 : m + 1;
    }
    if (m < 30) return 30;      // 28->30(29 分钟不提醒)
    if (m < MEAL_LIMIT_MIN) return m + 1;  // 30..58 -> 下一分钟
    return MEAL_LIMIT_MIN;      // 59 -> 60(由 STOP_AUTO 收尾)
}

void meal_begin(meal_state_t *s) {
    if (!s) return;
    s->active = true;
    s->next_min = 10;
    s->fired = 0;
}

meal_event_t meal_poll(meal_state_t *s, int32_t elapsed_sec, int32_t *out_min) {
    if (out_min) *out_min = 0;
    if (!s || !s->active || elapsed_sec < 0) return MEAL_EVENT_NONE;

    if (elapsed_sec >= MEAL_LIMIT_MIN * 60) {
        s->active = false;
        if (out_min) *out_min = MEAL_LIMIT_MIN;
        return MEAL_EVENT_STOP_AUTO;
    }

    const int32_t minute = elapsed_sec / 60;
    if (minute < s->next_min) return MEAL_EVENT_NONE;

    s->next_min = meal_next_reminder_min(minute);
    // 29 分钟按需求不提醒。跳跃正好落在这一分钟时只推进档位、不出声。
    if (minute == 29) return MEAL_EVENT_NONE;

    // 只报当前这一分钟,不补播之前错过的(设备可能刚从深睡醒来,不要连珠炮)。
    // 报的是"现在实际吃了几分钟",不是"刚跨过的那个档位":一次跨过多档时,
    // 报 10 分钟是错的(实际已经 20 分钟了)。
    if (s->fired < 0xFF) s->fired++;
    if (out_min) *out_min = minute;
    return MEAL_EVENT_REMIND;
}

bool meal_split_hours(int minutes, int *out_hours, int *out_minutes) {
    if (minutes < MEAL_LIMIT_MIN) {
        if (out_hours) *out_hours = 0;
        if (out_minutes) *out_minutes = minutes > 0 ? minutes : 0;
        return false;
    }
    if (out_hours) *out_hours = minutes / 60;
    if (out_minutes) *out_minutes = minutes % 60;
    return true;
}
