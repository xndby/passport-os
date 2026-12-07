// main/launcher/sleep_schedule.h —— 定时深睡的"什么时候醒"纯逻辑。
//
// 只做时间算术:输入当前 UTC epoch + 时区偏移,输出"下一次该醒的时刻"和"这次该睡多久"。
// 不碰 GPIO/时钟/电源,宿主测试可直接跑。
//
// 计划点(本地时间,即"提醒该响的时刻"),执行层保证在它之前 MARGIN 秒醒来:
//   工作日 06:30 —— 上学提醒进窗口
//   周末   12:00 —— 周末午饭
//   每天   17:45 —— 晚饭
// 留余量是为了:① RTC 漂移;② 进入提醒前补一次 SNTP(需求 A4)。
//
// 为什么提前量必须存在:RTC_SLOW_CLK 是内部 RC 振荡器,深睡漂移实测 ±20 s/小时
// (温漂占大头),没法靠"睡一次准一次"解决。所以要分段睡 + 到点前醒来补对时,
// 详见 firmware/deep-sleep-design.md。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SLEEP_TARGET_NONE = 0,
    SLEEP_TARGET_SCHOOL,        // 工作日 06:28(为 06:30 上学提醒做准备)
    SLEEP_TARGET_MEAL_NOON,     // 周末 12:00 吃饭催促
    SLEEP_TARGET_MEAL_EVENING,  // 每天 17:45 吃饭催促
} sleep_target_t;

typedef struct {
    // 计划点的 UTC epoch 秒(提醒该响的时刻)。SLEEP_TARGET_NONE 时为 0。
    int64_t wake_epoch;
    // 这次建议睡多久(秒)。0 表示"现在不该睡":已经在计划点前的 MARGIN 窗口内(该准备进提醒了),
    // 或者没有计划点。
    int32_t sleep_sec;
    sleep_target_t target;
} sleep_plan_t;

#define SLEEP_SCHEDULE_MARGIN_SEC 90     // 计划点前 90 s 必须已经醒着(0.5% × 15 min ≈ 4.5 s,余量 20 倍)
#define SLEEP_SCHEDULE_CHUNK_MAX 900     // 单次睡眠上限 15 分钟
#define SLEEP_SCHEDULE_CHUNK_MIN 60      // 不足 60 s 就别睡了,醒着等更划算

// 本地时间(秒)的固定计划点 = 提醒该响的时刻。
#define SLEEP_TOD_SCHOOL (6 * 3600 + 30 * 60)
#define SLEEP_TOD_MEAL_NOON (12 * 3600)
#define SLEEP_TOD_MEAL_EVENING (17 * 3600 + 45 * 60)

// 计算下一次计划点。tz_offset_sec 为本地 = UTC + 该值(东八区 = 28800)。
// chunk_max_sec 为单次睡眠上限(<= 0 时用 SLEEP_SCHEDULE_CHUNK_MAX)。
sleep_plan_t sleep_schedule_plan(int64_t now_epoch, int32_t tz_offset_sec,
                                 int32_t chunk_max_sec);

// 判断某个计划点是否"正处于提前量窗口内"(now 已经接近但还没过 target)。
// 执行层用它决定"醒来后是继续睡,还是开始准备进入提醒"。
bool sleep_schedule_near_target(int64_t now_epoch, int64_t wake_epoch);

// 星期:0=周日(与 struct tm 的 tm_wday 一致)。
int sleep_schedule_weekday(int64_t epoch, int32_t tz_offset_sec);

#ifdef __cplusplus
}
#endif
