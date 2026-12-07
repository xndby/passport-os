// 定时深睡调度的宿主测试:只验证时间算术,不碰硬件。
#include "launcher/sleep_schedule.h"

#include <assert.h>
#include <stdio.h>

#define TZ_CN (8 * 3600)

// days-from-civil(Howard Hinnant 算法),避免依赖 mktime/本地时区。
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

// 本地时间 -> UTC epoch。
static int64_t local_epoch(int y, int mo, int d, int h, int mi, int s) {
    return days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + s - TZ_CN;
}

static const char *target_name(sleep_target_t t) {
    switch (t) {
        case SLEEP_TARGET_SCHOOL: return "SCHOOL";
        case SLEEP_TARGET_MEAL_NOON: return "MEAL_NOON";
        case SLEEP_TARGET_MEAL_EVENING: return "MEAL_EVENING";
        default: return "NONE";
    }
}

static void expect(int64_t now, sleep_target_t want_target, int64_t want_wake,
                   int32_t want_sleep) {
    const sleep_plan_t p = sleep_schedule_plan(now, TZ_CN, 0);
    if (p.target != want_target || p.wake_epoch != want_wake || p.sleep_sec != want_sleep) {
        fprintf(stderr, "FAIL now=%lld -> target=%s wake=%lld sleep=%d (want %s/%lld/%d)\n",
               (long long)now, target_name(p.target), (long long)p.wake_epoch, p.sleep_sec,
               target_name(want_target), (long long)want_wake, want_sleep);
        assert(0);
    }
}

int main(void) {
    // 2026-12-08 是周二。
    assert(sleep_schedule_weekday(local_epoch(2026, 12, 8, 2, 0, 0), TZ_CN) == 2);
    // 东八区的周二凌晨 = UTC 周一晚上,星期必须按本地算。
    assert(sleep_schedule_weekday(local_epoch(2026, 12, 8, 0, 30, 0), TZ_CN) == 2);
    assert(sleep_schedule_weekday(local_epoch(2026, 12, 12, 9, 0, 0), TZ_CN) == 6);  // 周六
    assert(sleep_schedule_weekday(local_epoch(2026, 12, 13, 9, 0, 0), TZ_CN) == 0); // 周日

    // 周二凌晨 02:00:最近的是当天 06:28 的上班提醒(4h28m 之后),单次睡满 15 分钟。
    expect(local_epoch(2026, 12, 8, 2, 0, 0), SLEEP_TARGET_SCHOOL,
           local_epoch(2026, 12, 8, 6, 30, 0), 900);

    // 周二 06:00:还剩 30 分钟,先睡满 15 分钟。
    expect(local_epoch(2026, 12, 8, 6, 0, 0), SLEEP_TARGET_SCHOOL,
           local_epoch(2026, 12, 8, 6, 30, 0), 900);

    // 周二 06:19:余量不足一整段 -> 只睡到"计划点 - 90 s"(660 - 90 = 570)。
    expect(local_epoch(2026, 12, 8, 6, 19, 0), SLEEP_TARGET_SCHOOL,
           local_epoch(2026, 12, 8, 6, 30, 0), 570);

    // 周二 06:29:已在 90 s 窗口内,不要再睡(该准备进提醒了)。
    expect(local_epoch(2026, 12, 8, 6, 29, 0), SLEEP_TARGET_SCHOOL,
           local_epoch(2026, 12, 8, 6, 30, 0), 0);
    assert(sleep_schedule_near_target(local_epoch(2026, 12, 8, 6, 29, 0),
                                      local_epoch(2026, 12, 8, 6, 30, 0)));
    assert(!sleep_schedule_near_target(local_epoch(2026, 12, 8, 6, 27, 0),
                                      local_epoch(2026, 12, 8, 6, 30, 0)));

    // 周二 06:30:30:上学点已过,当天晚上还有 17:45 的晚饭 —— 晚饭必须比第二天的
    // 上学提醒更近,否则夜里那一觉的醒来时刻会算错。
    expect(local_epoch(2026, 12, 8, 6, 30, 30), SLEEP_TARGET_MEAL_EVENING,
           local_epoch(2026, 12, 8, 17, 45, 0), 900);

    // 周六 10:00:周末不安排上学提醒,最近的是 12:00 的午饭。
    expect(local_epoch(2026, 12, 12, 10, 0, 0), SLEEP_TARGET_MEAL_NOON,
           local_epoch(2026, 12, 12, 12, 0, 0), 900);

    // 周日 13:00:午饭已过,接下来是当天 17:45 的晚饭(周末的上学点要等到下周一)。
    expect(local_epoch(2026, 12, 13, 13, 0, 0), SLEEP_TARGET_MEAL_EVENING,
           local_epoch(2026, 12, 13, 17, 45, 0), 900);

    // 周五 23:00:下周一 06:30 太远,中间还有周六 12:00 的午饭。
    expect(local_epoch(2026, 12, 11, 23, 0, 0), SLEEP_TARGET_MEAL_NOON,
           local_epoch(2026, 12, 12, 12, 0, 0), 900);

    // 周日 20:00:晚饭已过,下一次是周一 06:30。
    expect(local_epoch(2026, 12, 13, 20, 0, 0), SLEEP_TARGET_SCHOOL,
           local_epoch(2026, 12, 14, 6, 30, 0), 900);

    // 周一 17:44:30:30 秒后就是晚饭点,醒着等,不要睡 30 秒再醒。
    expect(local_epoch(2026, 12, 14, 17, 44, 30), SLEEP_TARGET_MEAL_EVENING,
           local_epoch(2026, 12, 14, 17, 45, 0), 0);

    // 分段上限可调:上限 300 s 时按 300 s 睡。
    {
        const sleep_plan_t p = sleep_schedule_plan(local_epoch(2026, 12, 8, 2, 0, 0), TZ_CN, 300);
        assert(p.sleep_sec == 300 && p.target == SLEEP_TARGET_SCHOOL);
    }

    // 负时区(UTC-5)也要落在本地 06:28。
    {
        const int32_t tz = -5 * 3600;
        const int64_t now = days_from_civil(2026, 12, 8) * 86400 + 0 - tz;  // 本地 00:00
        const sleep_plan_t p = sleep_schedule_plan(now, tz, 0);
        assert(p.target == SLEEP_TARGET_SCHOOL);
        assert(p.wake_epoch == days_from_civil(2026, 12, 8) * 86400 + SLEEP_TOD_SCHOOL - tz);
    }

    puts("sleep_schedule: PASS");
    return 0;
}
