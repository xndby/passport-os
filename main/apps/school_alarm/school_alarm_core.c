#include "apps/school_alarm/school_alarm_core.h"

#include <stdio.h>

// 两次离散提醒之间的最小间隔。等于一次亮屏展示时长(前 5 秒时间 + 后 5 秒倒计时)。
// 进入时若恰好贴着排程点(如 6:34:58),立刻提醒之后距 6:35 只有 2 秒,
// 此时跳过该排程点,避免两段 10 秒展示首尾相撞。
#define SCHOOL_ALARM_MIN_GAP_SEC 10

static const char *const kFinalText = "如果还没出门的话，你可能要完蛋了哦";

bool school_alarm_weekday_ok(int wday) {
    return wday >= 1 && wday <= 5;
}

bool school_alarm_in_window(int32_t tod) {
    return tod >= SCHOOL_ALARM_START_TOD && tod < SCHOOL_ALARM_DEADLINE;
}

school_alarm_phase_t school_alarm_phase_at(int32_t tod) {
    if (tod < SCHOOL_ALARM_START_TOD || tod >= SCHOOL_ALARM_FINAL_END) {
        return SCHOOL_ALARM_PHASE_NONE;
    }
    if (tod < SCHOOL_ALARM_GRID_END) return SCHOOL_ALARM_PHASE_GRID;
    if (tod < SCHOOL_ALARM_LOOP_START) return SCHOOL_ALARM_PHASE_EVERY_MIN;
    if (tod < SCHOOL_ALARM_DEADLINE) return SCHOOL_ALARM_PHASE_LOOP;
    return SCHOOL_ALARM_PHASE_FINAL;
}

int32_t school_alarm_remaining_sec(int32_t tod) {
    const int32_t left = SCHOOL_ALARM_DEADLINE - tod;
    return left > 0 ? left : 0;
}

void school_alarm_split_remaining(int32_t tod, int32_t *out_min, int32_t *out_sec) {
    int32_t left = school_alarm_remaining_sec(tod);
    if (out_min) *out_min = left / 60;
    if (out_sec) *out_sec = left % 60;
}

void school_alarm_format_clock(int32_t tod, char *buf, size_t cap) {
    if (!buf || cap < 6) return;
    if (tod < 0) tod = 0;
    // 无符号实参 + 取模:避免 -Wformat-truncation 把最坏情况算进长度。
    snprintf(buf, cap, "%02u:%02u", (unsigned)(tod / 3600) % 24u,
             (unsigned)(tod / 60) % 60u);
}

void school_alarm_format_countdown(int32_t tod, char *buf, size_t cap) {
    if (!buf || cap < 6) return;
    int32_t min = 0;
    int32_t sec = 0;
    school_alarm_split_remaining(tod, &min, &sec);
    snprintf(buf, cap, "%02u:%02u", (unsigned)(min % 100), (unsigned)(sec % 60));
}

// "严格晚于 tod"的下一个排程点。跨相位时自动切到下一段的节奏。
static int32_t next_due_after(int32_t tod) {
    if (tod < SCHOOL_ALARM_GRID_END) {
        const int32_t grid = ((tod / 300) + 1) * 300;
        if (grid < SCHOOL_ALARM_GRID_END) return grid;
        // 6:55 之后的下一个 5 分钟格是 7:00,再之后就是 7:01 起的每分钟节奏。
        return ((tod / 60) + 1) * 60;
    }
    if (tod < SCHOOL_ALARM_LOOP_START) {
        const int32_t minute = ((tod / 60) + 1) * 60;
        return minute < SCHOOL_ALARM_LOOP_START ? minute : SCHOOL_ALARM_LOOP_START;
    }
    if (tod < SCHOOL_ALARM_DEADLINE) {
        const int32_t half = ((tod / 30) + 1) * 30;
        return half < SCHOOL_ALARM_DEADLINE ? half : SCHOOL_ALARM_DEADLINE;
    }
    return SCHOOL_ALARM_DEADLINE;
}

void school_alarm_begin(school_alarm_state_t *s, int32_t tod) {
    if (!s) return;
    s->next_due_tod = tod;  // 首个排程点 = 进入时刻 → 立刻触发
    s->last_fire_tod = -1;
    s->fired = 0;
    s->final_fired = false;
    s->active = school_alarm_phase_at(tod) != SCHOOL_ALARM_PHASE_NONE;
}

school_alarm_trigger_t school_alarm_poll(school_alarm_state_t *s, int32_t tod) {
    if (!s || !s->active || tod < 0) return SCHOOL_ALARM_TRIGGER_NONE;

    const school_alarm_phase_t phase = school_alarm_phase_at(tod);
    if (phase == SCHOOL_ALARM_PHASE_NONE) {
        // SNTP 校时可能把偏快的 RTC 往回拨:06:30 刚报完第一声,时间被拨回
        // 06:29:xx → phase 变 NONE。这时不能关会话(否则整个早上只剩一次报时,
        // 2026-12-16 真机实测到的"只报一次"根因)。落在 06:30 前 10 分钟内就
        // 保持 active,回到窗口后照常继续;真正离窗(>= 07:17 或早于 06:20)才结束。
        if (tod < SCHOOL_ALARM_START_TOD &&
            tod >= SCHOOL_ALARM_START_TOD - SCHOOL_ALARM_BACKWARD_GRACE_SEC) {
            if (s->next_due_tod < SCHOOL_ALARM_START_TOD) s->next_due_tod = SCHOOL_ALARM_START_TOD;
            return SCHOOL_ALARM_TRIGGER_NONE;
        }
        s->active = false;
        return SCHOOL_ALARM_TRIGGER_NONE;
    }

    if (phase == SCHOOL_ALARM_PHASE_FINAL) {
        if (s->final_fired) return SCHOOL_ALARM_TRIGGER_NONE;
        s->final_fired = true;
        s->last_fire_tod = tod;
        if (s->fired < 0xFF) s->fired++;
        return SCHOOL_ALARM_TRIGGER_FINAL;
    }

    if (tod < s->next_due_tod) return SCHOOL_ALARM_TRIGGER_NONE;

    // 与上一次触发贴得太近:放弃当前排程点,顺延到下一个,不补播。
    if (s->last_fire_tod >= 0 && (tod - s->last_fire_tod) < SCHOOL_ALARM_MIN_GAP_SEC) {
        s->next_due_tod = next_due_after(tod);
        return SCHOOL_ALARM_TRIGGER_NONE;
    }

    school_alarm_trigger_t out = SCHOOL_ALARM_TRIGGER_NONE;
    switch (phase) {
        case SCHOOL_ALARM_PHASE_GRID: out = SCHOOL_ALARM_TRIGGER_NOW; break;
        case SCHOOL_ALARM_PHASE_EVERY_MIN: out = SCHOOL_ALARM_TRIGGER_URGENT; break;
        case SCHOOL_ALARM_PHASE_LOOP: out = SCHOOL_ALARM_TRIGGER_HURRY; break;
        default: break;
    }

    s->last_fire_tod = tod;
    if (s->fired < 0xFF) s->fired++;
    s->next_due_tod = next_due_after(tod);
    return out;
}

size_t school_alarm_voice_text(school_alarm_trigger_t kind, int32_t tod,
                               char *buf, size_t cap) {
    if (tod < 0) tod = 0;
    const int hour = tod / 3600;
    const int minute = (tod / 60) % 60;

    switch (kind) {
        case SCHOOL_ALARM_TRIGGER_NOW:
            return (size_t)snprintf(buf, cap, "现在是%d点%d分", hour, minute);
        case SCHOOL_ALARM_TRIGGER_URGENT:
            return (size_t)snprintf(buf, cap, "%d点%d分，时间不多了哦", hour, minute);
        case SCHOOL_ALARM_TRIGGER_HURRY:
            return (size_t)snprintf(buf, cap, "现在是%d点%d分，赶紧出门了", hour, minute);
        case SCHOOL_ALARM_TRIGGER_FINAL:
            return (size_t)snprintf(buf, cap, "%s", kFinalText);
        default:
            if (buf && cap) buf[0] = '\0';
            return 0;
    }
}
