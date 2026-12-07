#include "launcher/sleep_schedule.h"

#define SECS_PER_DAY (24 * 3600)

static int32_t floor_div(int64_t a, int32_t b) {
    int64_t q = a / b;
    if ((a % b) && ((a < 0) != (b < 0))) --q;
    return (int32_t)q;
}

// 1970-01-01 是周四(tm_wday = 4)。
static int weekday_of_day_index(int32_t day_index) {
    int32_t w = (day_index + 4) % 7;
    if (w < 0) w += 7;
    return (int)w;
}

int sleep_schedule_weekday(int64_t epoch, int32_t tz_offset_sec) {
    const int32_t day = floor_div(epoch + tz_offset_sec, SECS_PER_DAY);
    return weekday_of_day_index(day);
}

// 从 day_index 起(含)最早一个满足条件的日子,返回该日 index;找不到返回 INT32_MIN。
typedef bool (*day_filter_t)(int wday);

static bool school_day(int wday) { return wday >= 1 && wday <= 5; }
static bool weekend(int wday) { return wday == 0 || wday == 6; }
static bool every_day(int wday) { (void)wday; return true; }

static bool next_target(int64_t now_epoch, int32_t tz_offset_sec, day_filter_t filter,
                        int32_t tod, int64_t *out_epoch) {
    const int32_t today = floor_div(now_epoch + tz_offset_sec, SECS_PER_DAY);
    for (int off = 0; off <= 7; ++off) {
        const int32_t day = today + off;
        if (!filter(weekday_of_day_index(day))) continue;
        const int64_t epoch = (int64_t)day * SECS_PER_DAY + tod - tz_offset_sec;
        if (epoch > now_epoch) {
            *out_epoch = epoch;
            return true;
        }
    }
    return false;
}

bool sleep_schedule_near_target(int64_t now_epoch, int64_t wake_epoch) {
    if (wake_epoch <= 0) return false;
    const int64_t remain = wake_epoch - now_epoch;
    return remain >= 0 && remain <= SLEEP_SCHEDULE_MARGIN_SEC;
}

sleep_plan_t sleep_schedule_plan(int64_t now_epoch, int32_t tz_offset_sec,
                                 int32_t chunk_max_sec) {
    sleep_plan_t plan = {0, 0, SLEEP_TARGET_NONE};

    int64_t best = 0;
    sleep_target_t best_target = SLEEP_TARGET_NONE;

    int64_t cand = 0;
    if (next_target(now_epoch, tz_offset_sec, school_day, SLEEP_TOD_SCHOOL, &cand)) {
        best = cand;
        best_target = SLEEP_TARGET_SCHOOL;
    }
    if (next_target(now_epoch, tz_offset_sec, weekend, SLEEP_TOD_MEAL_NOON, &cand) &&
        (best == 0 || cand < best)) {
        best = cand;
        best_target = SLEEP_TARGET_MEAL_NOON;
    }
    if (next_target(now_epoch, tz_offset_sec, every_day, SLEEP_TOD_MEAL_EVENING, &cand) &&
        (best == 0 || cand < best)) {
        best = cand;
        best_target = SLEEP_TARGET_MEAL_EVENING;
    }

    if (best == 0) return plan;

    plan.wake_epoch = best;
    plan.target = best_target;

    const int64_t remain = best - now_epoch;
    const int32_t chunk = chunk_max_sec > 0 ? chunk_max_sec : SLEEP_SCHEDULE_CHUNK_MAX;
    int64_t sleep = remain - SLEEP_SCHEDULE_MARGIN_SEC;
    if (sleep > chunk) sleep = chunk;
    if (sleep < SLEEP_SCHEDULE_CHUNK_MIN) sleep = 0;  // 快到了,醒着等
    plan.sleep_sec = (int32_t)sleep;
    return plan;
}
