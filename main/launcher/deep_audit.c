// main/launcher/deep_audit.c —— 见 deep_audit.h。纯 C,不依赖 ESP-IDF。
#include "launcher/deep_audit.h"

#include <stdio.h>
#include <string.h>

void deep_audit_init(deep_audit_ring_t *ring) {
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
}

void deep_audit_append(deep_audit_ring_t *ring, const deep_audit_record_t *rec) {
    if (!ring || !rec) return;
    ring->items[ring->next] = *rec;
    ring->next = (uint16_t)((ring->next + 1u) % DEEP_AUDIT_MAX);
    if (ring->count < DEEP_AUDIT_MAX) ring->count++;
}

unsigned deep_audit_count(const deep_audit_ring_t *ring) {
    if (!ring) return 0;
    return ring->count > DEEP_AUDIT_MAX ? DEEP_AUDIT_MAX : ring->count;
}

const deep_audit_record_t *deep_audit_newest(const deep_audit_ring_t *ring,
                                             unsigned index) {
    if (!ring || index >= deep_audit_count(ring)) return NULL;
    // next 指向"下一条要写"的位置,所以最新的一条在它前面一格。
    const unsigned newest = (ring->next + DEEP_AUDIT_MAX - 1u) % DEEP_AUDIT_MAX;
    const unsigned slot = (newest + DEEP_AUDIT_MAX - index) % DEEP_AUDIT_MAX;
    return &ring->items[slot];
}

uint8_t deep_audit_next_fail_streak(uint8_t current, int32_t drift_sec,
                                    uint8_t fail_bitmap) {
    const int32_t magnitude = drift_sec < 0 ? -drift_sec : drift_sec;
    const bool bad = (fail_bitmap != 0) || (magnitude > DEEP_DRIFT_LIMIT_SEC);
    if (!bad) return 0;
    return current < 0xFF ? (uint8_t)(current + 1u) : 0xFF;
}

bool deep_audit_downgraded(uint8_t fail_streak) {
    return fail_streak >= DEEP_FAIL_LIMIT;
}

int deep_audit_format(const deep_audit_record_t *rec, char *buf, size_t cap) {
    if (!rec || !buf || cap < 2) return 0;
    static const char *const kWake[] = { "?", "timer", "gpio", "restart" };
    const char *wake = (rec->wake < sizeof(kWake) / sizeof(kWake[0])) ? kWake[rec->wake] : "?";
    const int n = snprintf(buf, cap, "wake=%-7s drift=%+5lds fail=0x%02X target=%u",
                           wake, (long)rec->drift_sec, (unsigned)rec->fail_bitmap,
                           (unsigned)rec->target_type);
    if (n < 0) { buf[0] = 0; return 0; }
    return (size_t)n >= cap ? (int)(cap - 1) : n;
}
