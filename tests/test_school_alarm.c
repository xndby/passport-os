// 上学提醒时间表回归测试(宿主可跑,无 ESP-IDF 依赖)。
// 覆盖 2026-12-07 追加需求:进入功能时立刻触发一次,且不与排程点重复。
#include "apps/school_alarm/school_alarm_core.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define TOD(h, m, s) ((h) * 3600 + (m) * 60 + (s))

static int count_triggers(int32_t from_tod, int32_t to_tod, int32_t *out_tods,
                          unsigned cap, school_alarm_trigger_t *out_kinds) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, from_tod);
    int n = 0;
    for (int32_t tod = from_tod; tod <= to_tod; ++tod) {
        const school_alarm_trigger_t k = school_alarm_poll(&s, tod);
        if (k == SCHOOL_ALARM_TRIGGER_NONE) continue;
        if ((unsigned)n < cap) {
            out_tods[n] = tod;
            if (out_kinds) out_kinds[n] = k;
        }
        ++n;
    }
    return n;
}

static void test_weekday(void) {
    assert(!school_alarm_weekday_ok(0));  // 周日
    assert(school_alarm_weekday_ok(1));   // 周一
    assert(school_alarm_weekday_ok(5));   // 周五
    assert(!school_alarm_weekday_ok(6));  // 周六
    assert(!school_alarm_weekday_ok(7));
}

static void test_window_and_phase(void) {
    assert(!school_alarm_in_window(TOD(6, 29, 59)));
    assert(school_alarm_in_window(TOD(6, 30, 0)));
    assert(school_alarm_in_window(TOD(7, 14, 59)));
    assert(!school_alarm_in_window(TOD(7, 15, 0)));

    assert(school_alarm_phase_at(TOD(6, 29, 59)) == SCHOOL_ALARM_PHASE_NONE);
    assert(school_alarm_phase_at(TOD(6, 30, 0)) == SCHOOL_ALARM_PHASE_GRID);
    assert(school_alarm_phase_at(TOD(7, 0, 59)) == SCHOOL_ALARM_PHASE_GRID);
    assert(school_alarm_phase_at(TOD(7, 1, 0)) == SCHOOL_ALARM_PHASE_EVERY_MIN);
    assert(school_alarm_phase_at(TOD(7, 9, 59)) == SCHOOL_ALARM_PHASE_EVERY_MIN);
    assert(school_alarm_phase_at(TOD(7, 10, 0)) == SCHOOL_ALARM_PHASE_LOOP);
    assert(school_alarm_phase_at(TOD(7, 14, 59)) == SCHOOL_ALARM_PHASE_LOOP);
    assert(school_alarm_phase_at(TOD(7, 15, 0)) == SCHOOL_ALARM_PHASE_FINAL);
    assert(school_alarm_phase_at(TOD(7, 16, 59)) == SCHOOL_ALARM_PHASE_FINAL);
    assert(school_alarm_phase_at(TOD(7, 17, 0)) == SCHOOL_ALARM_PHASE_NONE);
}

static void test_remaining(void) {
    assert(school_alarm_remaining_sec(TOD(6, 30, 0)) == 2700);
    assert(school_alarm_remaining_sec(TOD(7, 10, 0)) == 300);
    assert(school_alarm_remaining_sec(TOD(7, 14, 59)) == 1);
    assert(school_alarm_remaining_sec(TOD(7, 15, 0)) == 0);
    assert(school_alarm_remaining_sec(TOD(7, 20, 0)) == 0);
    int32_t m = -1, s = -1;
    school_alarm_split_remaining(TOD(6, 50, 7), &m, &s);
    assert(m == 24 && s == 53);
    school_alarm_split_remaining(TOD(7, 14, 58), &m, &s);
    assert(m == 0 && s == 2);
}

// 追加需求:进入功能立刻触发一次提醒。
static void test_immediate_trigger_on_begin(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    // 6:41:23 进入 —— 不在 5 分钟格上,也必须立刻响一次。
    school_alarm_begin(&s, TOD(6, 41, 23));
    assert(s.active);
    assert(school_alarm_poll(&s, TOD(6, 41, 23)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(s.fired == 1 && s.last_fire_tod == TOD(6, 41, 23));
    // 同一秒再 poll 不重复。
    assert(school_alarm_poll(&s, TOD(6, 41, 23)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(school_alarm_poll(&s, TOD(6, 41, 30)) == SCHOOL_ALARM_TRIGGER_NONE);
    // 下一次仍是 5 分钟格 6:45。
    assert(school_alarm_poll(&s, TOD(6, 45, 0)) == SCHOOL_ALARM_TRIGGER_NOW);
}

// 进入点正好压在排程点上:只响一次(立刻提醒吃掉该排程)。
static void test_enter_on_grid_point_no_duplicate(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(6, 35, 0));
    assert(school_alarm_poll(&s, TOD(6, 35, 0)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(school_alarm_poll(&s, TOD(6, 35, 1)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(school_alarm_poll(&s, TOD(6, 35, 5)) == SCHOOL_ALARM_TRIGGER_NONE);
    // 6:35 这一格已被吃掉,下一次是 6:40。
    assert(school_alarm_poll(&s, TOD(6, 39, 59)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(school_alarm_poll(&s, TOD(6, 40, 0)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(s.fired == 2);
}

// 进入点贴着排程点(2 秒):跳过该格,避免两段 10 秒展示首尾相撞。
static void test_enter_just_before_grid_point_skips(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(6, 34, 58));
    assert(school_alarm_poll(&s, TOD(6, 34, 58)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(school_alarm_poll(&s, TOD(6, 35, 0)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(school_alarm_poll(&s, TOD(6, 35, 9)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(school_alarm_poll(&s, TOD(6, 40, 0)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(s.fired == 2);
}

// 一整场 6:30-7:17 逐秒推进,核对完整触发序列。
static void test_full_morning_sequence(void) {
    int32_t tods[64];
    school_alarm_trigger_t kinds[64];
    const int n = count_triggers(TOD(6, 30, 0), TOD(7, 17, 0), tods, 64, kinds);

    // 5 分钟格 6:30..7:00(7 次) + 每分钟 7:01..7:09(9 次)
    // + 循环段每 30 秒 7:10:00..7:14:30(10 次) + 收尾 7:15:00(1 次)
    assert(n == 27);

    int idx = 0;
    for (int m = 30; m <= 60; m += 5, ++idx) {
        assert(tods[idx] == TOD(6, 0, 0) + m * 60);
        assert(kinds[idx] == SCHOOL_ALARM_TRIGGER_NOW);
    }
    assert(idx == 7 && tods[6] == TOD(7, 0, 0));

    for (int m = 1; m <= 9; ++m, ++idx) {
        assert(tods[idx] == TOD(7, m, 0));
        assert(kinds[idx] == SCHOOL_ALARM_TRIGGER_URGENT);
    }
    assert(idx == 16);

    for (int k = 0; k < 10; ++k, ++idx) {
        assert(tods[idx] == TOD(7, 10, 0) + k * 30);
        assert(kinds[idx] == SCHOOL_ALARM_TRIGGER_HURRY);
    }
    assert(idx == 26);

    assert(tods[26] == TOD(7, 15, 0));
    assert(kinds[26] == SCHOOL_ALARM_TRIGGER_FINAL);

    // 收尾只播一次。
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(6, 30, 0));
    for (int32_t tod = TOD(6, 30, 0); tod <= TOD(7, 17, 0); ++tod) {
        (void)school_alarm_poll(&s, tod);
    }
    assert(s.fired == 27);
}

// 7:12 进入:立刻进入循环段,语音按该段口径("赶紧出门了")。
static void test_enter_during_loop_phase(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(7, 12, 7));
    assert(school_alarm_poll(&s, TOD(7, 12, 7)) == SCHOOL_ALARM_TRIGGER_HURRY);
    assert(school_alarm_poll(&s, TOD(7, 12, 20)) == SCHOOL_ALARM_TRIGGER_NONE);
    // 循环段的播报对齐 30 秒整点(7:12:30 / 7:13:00 ...),而非"进入后每 30 秒"。
    assert(school_alarm_poll(&s, TOD(7, 12, 30)) == SCHOOL_ALARM_TRIGGER_HURRY);
    assert(school_alarm_poll(&s, TOD(7, 13, 0)) == SCHOOL_ALARM_TRIGGER_HURRY);
    assert(school_alarm_poll(&s, TOD(7, 15, 0)) == SCHOOL_ALARM_TRIGGER_FINAL);
}

// 过窗口自动失活。
static void test_deactivate_after_window(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(7, 15, 10));
    assert(school_alarm_poll(&s, TOD(7, 15, 10)) == SCHOOL_ALARM_TRIGGER_FINAL);
    assert(s.active);
    assert(school_alarm_poll(&s, TOD(7, 17, 0)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(!s.active);
    assert(school_alarm_poll(&s, TOD(8, 0, 0)) == SCHOOL_ALARM_TRIGGER_NONE);
}

static void test_voice_text(void) {
    char buf[80];
    school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_NOW, TOD(6, 30, 0), buf, sizeof(buf));
    assert(strcmp(buf, "现在是6点30分") == 0);
    school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_NOW, TOD(7, 5, 0), buf, sizeof(buf));
    assert(strcmp(buf, "现在是7点5分") == 0);
    school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_URGENT, TOD(7, 3, 0), buf, sizeof(buf));
    assert(strcmp(buf, "7点3分，时间不多了哦") == 0);
    school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_HURRY, TOD(7, 12, 0), buf, sizeof(buf));
    assert(strcmp(buf, "现在是7点12分，赶紧出门了") == 0);
    school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_FINAL, TOD(7, 15, 0), buf, sizeof(buf));
    assert(strcmp(buf, "如果还没出门的话，你可能要完蛋了哦") == 0);
    assert(school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_NONE, 0, buf, sizeof(buf)) == 0);
    assert(buf[0] == '\0');
    // 截断时不越界。
    char tiny[5];
    const size_t need = school_alarm_voice_text(SCHOOL_ALARM_TRIGGER_FINAL, 0, tiny, sizeof(tiny));
    assert(need > sizeof(tiny) - 1);
    assert(tiny[sizeof(tiny) - 1] == '\0');
}

static void test_readout_format(void) {
    char buf[16];
    // 分钟必须对 60 取模:tod/60 是"当天第几分钟",对 100 取模会得到 06:90。
    school_alarm_format_clock(TOD(6, 30, 12), buf, sizeof(buf));
    assert(strcmp(buf, "06:30") == 0);
    school_alarm_format_clock(TOD(6, 5, 0), buf, sizeof(buf));
    assert(strcmp(buf, "06:05") == 0);
    school_alarm_format_clock(TOD(7, 15, 0), buf, sizeof(buf));
    assert(strcmp(buf, "07:15") == 0);
    school_alarm_format_clock(0, buf, sizeof(buf));
    assert(strcmp(buf, "00:00") == 0);
    school_alarm_format_clock(TOD(23, 59, 59), buf, sizeof(buf));
    assert(strcmp(buf, "23:59") == 0);
    // 每小时第 60 分钟不该出现。
    school_alarm_format_clock(TOD(9, 7, 0), buf, sizeof(buf));
    assert(strcmp(buf, "09:07") == 0);
    // 容量不足 6 字节时不写。
    char tiny[5] = "xxxx";
    school_alarm_format_clock(TOD(6, 30, 0), tiny, sizeof(tiny));
    assert(strcmp(tiny, "xxxx") == 0);

    // 倒计时:距 07:15 的 mm:ss。
    school_alarm_format_countdown(TOD(6, 30, 12), buf, sizeof(buf));
    assert(strcmp(buf, "44:48") == 0);
    school_alarm_format_countdown(TOD(7, 14, 30), buf, sizeof(buf));
    assert(strcmp(buf, "00:30") == 0);
    school_alarm_format_countdown(TOD(7, 16, 0), buf, sizeof(buf));
    assert(strcmp(buf, "00:00") == 0);
}

static void test_state_size(void) {
    assert(sizeof(school_alarm_state_t) <= 24);
}

// SNTP 把偏快的 RTC 往回拨:06:30 报完第一声后时钟变成 06:29:xx,
// 会话不能被判成"窗口关闭",要活着等时间走回 06:30(否则整个早上只报一次)。
static void test_clock_rollback_keeps_session(void) {
    school_alarm_state_t s = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s, TOD(6, 30, 3));
    assert(school_alarm_poll(&s, TOD(6, 30, 3)) == SCHOOL_ALARM_TRIGGER_NOW);
    // 时钟被拨回 06:29:30 → 仍在容忍窗内,保持 active
    assert(school_alarm_poll(&s, TOD(6, 29, 30)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(s.active);
    // 走回 06:30:00 → 距上次触发太近,顺延到 06:35,不重复报
    assert(school_alarm_poll(&s, TOD(6, 30, 0)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(s.active);
    assert(s.next_due_tod == TOD(6, 35, 0));
    // 早于 06:20 才算真离窗
    school_alarm_state_t s2 = SCHOOL_ALARM_INITIALIZER;
    school_alarm_begin(&s2, TOD(6, 30, 3));
    assert(school_alarm_poll(&s2, TOD(6, 30, 3)) == SCHOOL_ALARM_TRIGGER_NOW);
    assert(school_alarm_poll(&s2, TOD(6, 19, 59)) == SCHOOL_ALARM_TRIGGER_NONE);
    assert(!s2.active);
}

int main(void) {
    test_weekday();
    test_window_and_phase();
    test_remaining();
    test_immediate_trigger_on_begin();
    test_enter_on_grid_point_no_duplicate();
    test_enter_just_before_grid_point_skips();
    test_full_morning_sequence();
    test_enter_during_loop_phase();
    test_deactivate_after_window();
    test_clock_rollback_keeps_session();
    test_voice_text();
    test_readout_format();
    test_state_size();
    puts("school_alarm_core: PASS");
    return 0;
}
