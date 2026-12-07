// main/apps/meal/meal_core.h —— 吃饭计时/催促的纯逻辑(宿主可测)。
//
// 进入条件:
//   周六/周日 12:00–13:00、或任意日期 17:45–18:45,被按键唤醒(或从卡片手动进入)。
// 计时起点 = 会话开始的时刻,用单调时间算,不依赖墙钟(墙钟可能在吃饭中途被对时改掉)。
//
// 提醒节奏(分钟,从开吃算起):
//   10 / 15 / 20,然后 22 / 24 / 26 / 28(每 2 分钟),**29 不提醒**,
//   30 起每分钟(30/31/…/59),60 分钟自动结束。
// 停止:长按 OK 立刻停止,或满 60 分钟自动停止。
// 停止后:总结 15 秒 + 最近 10 次记录 15 秒,然后退出熄屏。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEAL_NOON_START (12 * 3600)
#define MEAL_NOON_END (13 * 3600)
#define MEAL_EVENING_START (17 * 3600 + 45 * 60)
#define MEAL_EVENING_END (18 * 3600 + 45 * 60)
#define MEAL_LIMIT_MIN 60
#define MEAL_SHOW_SEC 10         // 每次提醒亮屏 10 秒(前 5 秒时间,后 5 秒已吃时长)
#define MEAL_SHOW_SPLIT_SEC 5
#define MEAL_SUMMARY_SEC 15
#define MEAL_RECORD_SEC 15
#define MEAL_RECORD_MAX 10

typedef enum {
    MEAL_EVENT_NONE = 0,
    MEAL_EVENT_REMIND,     // 该提醒了,out_min 给出分钟数
    MEAL_EVENT_STOP_AUTO,  // 满 60 分钟,自动结束
} meal_event_t;

typedef struct {
    bool active;
    int32_t next_min;  // 下一个该提醒的分钟数
    uint8_t fired;     // 已提醒次数
} meal_state_t;

#define MEAL_STATE_INITIALIZER {false, 10, 0}

// 是否落在"唤醒即进入吃饭计时"的窗口内。
bool meal_in_window(int32_t tod, int wday);  // wday: 0=周日

// 判断某一天是不是周末(0=周日,6=周六)。
bool meal_weekend(int wday);

// 开始一次会话(单调计时起点由调用方自己保存)。
void meal_begin(meal_state_t *s);

// 推进:elapsed_sec 为会话已进行的秒数。
// 返回 MEAL_EVENT_REMIND 时 out_min 为本次提醒对应的分钟数,并把 next_min 推到下一个。
meal_event_t meal_poll(meal_state_t *s, int32_t elapsed_sec, int32_t *out_min);

// 给定已提醒到 m 分钟,下一个该提醒的分钟数(m=0 时返回 10)。
int meal_next_reminder_min(int m);

// 语音文案用的分钟数:60 分钟读成"1 小时"(返回 true 表示按小时读,out_hours=1)。
bool meal_split_hours(int minutes, int *out_hours, int *out_minutes);

// 会话结束后的记录(写 NVS,只留最近 MEAL_RECORD_MAX 条)。
typedef struct {
    int64_t start_epoch;   // 开始时刻(UTC epoch,未校时填 0)
    uint16_t minutes;      // 实际计时分钟
    uint8_t stopped_by_user;  // 1 = 用户长按停止,0 = 到点自动结束
    uint8_t reserved;
} meal_record_t;

#ifdef __cplusplus
}
#endif
