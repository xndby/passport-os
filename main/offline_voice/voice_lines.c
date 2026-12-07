// main/offline_voice/voice_lines.c —— 片段拼接规则(纯函数,宿主测试可跑)。
#include "offline_voice/voice_lines.h"

#include <stdbool.h>

static const voice_clip_t kDigits[10] = {
    VOICE_CLIP_D0, VOICE_CLIP_D1, VOICE_CLIP_D2, VOICE_CLIP_D3, VOICE_CLIP_D4,
    VOICE_CLIP_D5, VOICE_CLIP_D6, VOICE_CLIP_D7, VOICE_CLIP_D8, VOICE_CLIP_D9,
};

typedef struct {
    voice_clip_t *out;
    unsigned cap;
    unsigned count;
} builder_t;

static bool push(builder_t *b, voice_clip_t clip) {
    if (b->count >= b->cap) return false;
    b->out[b->count++] = clip;
    return true;
}

// 0-99。10 读"十"、11-19 读"十X"、20/30/40/50 有整十片段、60 单独一段;
// 70-99 不会出现在任何提醒文案里(时 0-23 / 分 0-59 / 计时 0-60),
// 真到了那里就退化成逐位读,至少不会静音。
static bool push_number(builder_t *b, int value) {
    if (value < 0 || value > 99) return false;
    if (value < 10) return push(b, kDigits[value]);
    if (value == 60) return push(b, VOICE_CLIP_SIXTY);
    if (value < 20) {
        if (!push(b, VOICE_CLIP_TEN)) return false;
        return value == 10 || push(b, kDigits[value - 10]);
    }
    const int tens = value / 10;
    const int ones = value % 10;
    switch (tens) {
        case 2: if (!push(b, VOICE_CLIP_TWENTY)) return false; break;
        case 3: if (!push(b, VOICE_CLIP_THIRTY)) return false; break;
        case 4: if (!push(b, VOICE_CLIP_FORTY)) return false; break;
        case 5: if (!push(b, VOICE_CLIP_FIFTY)) return false; break;
        case 6: if (!push(b, VOICE_CLIP_SIXTY)) return false; break;
        default: if (!push(b, kDigits[tens])) return false; break;
    }
    return ones == 0 || push(b, kDigits[ones]);
}

unsigned voice_line_number(int value, voice_clip_t *out, unsigned cap) {
    if (!out || !cap) return 0;
    builder_t b = {out, cap, 0};
    push_number(&b, value);
    return b.count;
}

unsigned voice_line_clock(int hour, int minute, voice_clip_t tail,
                          voice_clip_t *out, unsigned cap) {
    if (!out || !cap) return 0;
    builder_t b = {out, cap, 0};
    if (!push_number(&b, hour)) return b.count;
    if (!push(&b, VOICE_CLIP_DIAN)) return b.count;
    if (minute == 0) {
        // 7:00 读"七点整" —— 不带"分",否则会读成"七点整分"。
        if (!push(&b, VOICE_CLIP_ZHENG)) return b.count;
    } else {
        if (minute < 10) {
            // 6:05 读"六点零五分",补"零"。
            if (!push(&b, VOICE_CLIP_D0)) return b.count;
        }
        if (!push_number(&b, minute)) return b.count;
        if (!push(&b, VOICE_CLIP_FEN)) return b.count;
    }
    if (tail != VOICE_CLIP_COUNT) push(&b, tail);
    return b.count;
}

unsigned voice_line_clock_sentence(int hour, int minute, voice_clip_t tail,
                                   bool leading_now, voice_clip_t *out, unsigned cap) {
    if (!out || !cap) return 0;
    if (!leading_now) return voice_line_clock(hour, minute, tail, out, cap);
    out[0] = VOICE_CLIP_NOW;
    const unsigned rest = voice_line_clock(hour, minute, tail, out + 1, cap - 1);
    return rest + 1;  // 即使时间部分被截断,至少还有"现在是"
}

unsigned voice_line_minutes(voice_clip_t prefix, int minutes,
                            voice_clip_t *out, unsigned cap) {
    if (!out || !cap) return 0;
    builder_t b = {out, cap, 0};
    if (!push(&b, prefix)) return b.count;
    if (!push_number(&b, minutes)) return b.count;
    if (!push(&b, VOICE_CLIP_MIN_TAIL)) return b.count;
    return b.count;
}
