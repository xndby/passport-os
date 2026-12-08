// tests/test_deep_audit.c —— 深睡黑匣子与自证闸的纯逻辑回归。
//
// 这两块逻辑一旦错了,后果都是"没人值守时设备悄悄不工作":审计环丢记录会让
// 回来插上线看不到昨晚发生了什么;自证闸算错会要么永远不降级(一直睡不好),
// 要么一睡就降级(定时唤醒形同虚设)。所以必须有断言钉住。
#include "launcher/deep_audit.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static deep_audit_record_t rec(int64_t planned, int32_t drift, uint8_t bitmap) {
    deep_audit_record_t r;
    memset(&r, 0, sizeof(r));
    r.planned_epoch = planned;
    r.actual_epoch = planned + drift;
    r.drift_sec = drift;
    r.wake = DEEP_WAKE_TIMER;
    r.fail_bitmap = bitmap;
    r.target_type = 1;
    return r;
}

static void test_ring_empty(void) {
    deep_audit_ring_t ring;
    deep_audit_init(&ring);
    assert(deep_audit_count(&ring) == 0);
    assert(deep_audit_newest(&ring, 0) == NULL);
    assert(deep_audit_newest(&ring, 99) == NULL);
}

static void test_ring_order_and_wrap(void) {
    deep_audit_ring_t ring;
    deep_audit_init(&ring);

    // 写 3 条:newest 必须是最后写的那条。
    for (int i = 0; i < 3; ++i) {
        deep_audit_record_t r = rec(1000 + i, i, 0);
        deep_audit_append(&ring, &r);
    }
    assert(deep_audit_count(&ring) == 3);
    assert(deep_audit_newest(&ring, 0)->planned_epoch == 1002);
    assert(deep_audit_newest(&ring, 1)->planned_epoch == 1001);
    assert(deep_audit_newest(&ring, 2)->planned_epoch == 1000);
    assert(deep_audit_newest(&ring, 3) == NULL);

    // 写满并溢出 4 条:count 封顶在 16,最新的是最后一条,最旧的是被挤掉之后的。
    for (int i = 0; i < DEEP_AUDIT_MAX + 4; ++i) {
        deep_audit_record_t r = rec(2000 + i, 0, 0);
        deep_audit_append(&ring, &r);
    }
    assert(deep_audit_count(&ring) == DEEP_AUDIT_MAX);
    assert(deep_audit_newest(&ring, 0)->planned_epoch == 2000 + DEEP_AUDIT_MAX + 3);
    assert(deep_audit_newest(&ring, DEEP_AUDIT_MAX - 1)->planned_epoch == 2000 + 4);
    assert(deep_audit_newest(&ring, DEEP_AUDIT_MAX) == NULL);
}

static void test_fail_streak(void) {
    // 正常漂移 → 清零(即使之前攒了几次)。
    assert(deep_audit_next_fail_streak(2, 0, 0) == 0);
    assert(deep_audit_next_fail_streak(2, 90, 0) == 0);    // 边界含 90
    assert(deep_audit_next_fail_streak(2, -90, 0) == 0);

    // 超限 → +1,正负都算。
    assert(deep_audit_next_fail_streak(0, 91, 0) == 1);
    assert(deep_audit_next_fail_streak(1, -91, 0) == 2);

    // 端口失败位图非 0 → 无论漂移多少都 +1。
    assert(deep_audit_next_fail_streak(0, 0, 0x04) == 1);

    // 饱和到 255,不能回绕成 0(回绕会让"永久降级"自己解除)。
    assert(deep_audit_next_fail_streak(255, 500, 0) == 255);
    assert(deep_audit_next_fail_streak(254, 500, 0) == 255);
}

static void test_downgrade_threshold(void) {
    assert(!deep_audit_downgraded(0));
    assert(!deep_audit_downgraded(DEEP_FAIL_LIMIT - 1));
    assert(deep_audit_downgraded(DEEP_FAIL_LIMIT));
    assert(deep_audit_downgraded(200));
}

static void test_format(void) {
    char buf[80];
    deep_audit_record_t r = rec(1796682540, -12, 0x02);
    r.wake = DEEP_WAKE_RESTART;
    int n = deep_audit_format(&r, buf, sizeof(buf));
    assert(n > 0);
    assert(strstr(buf, "restart") != NULL);
    assert(strstr(buf, "-12") != NULL);
    assert(strstr(buf, "0x02") != NULL);

    // 缓冲太小:必须截断且仍然以 0 结尾,不能越界。
    char tiny[8];
    memset(tiny, 'x', sizeof(tiny));
    n = deep_audit_format(&r, tiny, sizeof(tiny));
    assert(n == (int)sizeof(tiny) - 1);
    assert(tiny[sizeof(tiny) - 1] == 0);

    // cap < 2:什么都不写也不崩。
    char one[1] = { 'z' };
    assert(deep_audit_format(&r, one, sizeof(one)) == 0);
    assert(one[0] == 'z');
    assert(deep_audit_format(NULL, buf, sizeof(buf)) == 0);
    assert(deep_audit_format(&r, NULL, 10) == 0);
}

int main(void) {
    test_ring_empty();
    test_ring_order_and_wrap();
    test_fail_streak();
    test_downgrade_threshold();
    test_format();
    printf("deep-audit: ring order/wrap, fail streak saturation, downgrade "
           "threshold and bounded formatting PASS\n");
    return 0;
}
