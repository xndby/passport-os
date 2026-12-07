/* tests/test_voice_bank.c —— 离线语音库与句子拼接的宿主测试。
 *
 * 语音库是预生成的二进制,最容易出的问题是"生成器改了、枚举没跟着改",
 * 或者"索引与数据区错位",烧到板子上表现为播报串句/杂音。这里把两件事
 * 全部钉死:
 *   1. 枚举顺序与 bank 索引一一对应(bank 里的片段数 == VOICE_CLIP_COUNT);
 *   2. 每个片段的 AD 数据都落在数据区内、长度自洽(能按块解码)。
 * 另外校验句子拼接规则(6:05 读"六点零五分"、7:00 读"七点整"等)。
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "apps/voice/adpcm.h"
#include "offline_voice/offline_voice.h"
#include "offline_voice/voice_clips.h"
#include "offline_voice/voice_lines.h"

typedef struct {
    char magic[4];
    uint8_t version;
    uint8_t clips;
    uint16_t flags;
    uint32_t data_offset;
} bank_header_t;

typedef struct {
    uint32_t offset;
    uint32_t samples;
} bank_entry_t;

static uint8_t s_bank[512 * 1024];

static void check_bank(const char *path) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    const size_t size = fread(s_bank, 1, sizeof(s_bank), f);
    fclose(f);
    assert(size > sizeof(bank_header_t));

    bank_header_t header;
    memcpy(&header, s_bank, sizeof(header));
    assert(memcmp(header.magic, "PVB1", 4) == 0);
    assert(header.version == 1);
    /* 关键一致性:银行里的片段数必须等于枚举条数,否则索引会错位。 */
    assert((unsigned)header.clips == (unsigned)VOICE_CLIP_COUNT);
    assert(header.data_offset >= sizeof(header) + header.clips * sizeof(bank_entry_t));

    for (unsigned i = 0; i < header.clips; ++i) {
        bank_entry_t entry;
        memcpy(&entry, s_bank + sizeof(header) + i * sizeof(entry), sizeof(entry));
        assert(entry.samples > 0);
        /* 片段时长 0.2-6 s:再短说明合成失败,再长说明拼错了整句。 */
        assert(entry.samples >= 3200 && entry.samples <= 96000);
        const uint32_t start = header.data_offset + entry.offset;
        assert((size_t)start < size);
        uint32_t remaining = entry.samples;
        uint32_t cursor = start;
        int16_t pcm[ADPCM_BLOCK_SAMPLES];
        while (remaining) {
            const uint32_t n = remaining > ADPCM_BLOCK_SAMPLES ? ADPCM_BLOCK_SAMPLES : remaining;
            const uint32_t bytes = ADPCM_HEADER_BYTES + n / 2;
            assert((size_t)cursor + bytes <= size);
            assert(adpcm_decode_block(s_bank + cursor, bytes, n, pcm, ADPCM_BLOCK_SAMPLES) == n);
            cursor += bytes;
            remaining -= n;
        }
    }
    printf("bank OK: %u clips, %zu bytes\n", (unsigned)header.clips, size);
}

static void expect(const voice_clip_t *got, unsigned count, const voice_clip_t *want, unsigned want_count) {
    if (count != want_count) {
        fprintf(stderr, "count mismatch: got %u want %u\n", count, want_count);
    }
    assert(count == want_count);
    for (unsigned i = 0; i < count; ++i) assert(got[i] == want[i]);
}

int main(int argc, char **argv) {
    voice_clip_t out[OFFLINE_VOICE_MAX_CLIPS];

    /* 6:05 -> 六 点 零 五 分 */
    unsigned n = voice_line_clock(6, 5, VOICE_CLIP_COUNT, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_605[] = {VOICE_CLIP_D6, VOICE_CLIP_DIAN, VOICE_CLIP_D0, VOICE_CLIP_D5,
                                     VOICE_CLIP_FEN};
    expect(out, n, want_605, 5);

    /* 7:00 -> 七 点 整 */
    n = voice_line_clock(7, 0, VOICE_CLIP_COUNT, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_700[] = {VOICE_CLIP_D7, VOICE_CLIP_DIAN, VOICE_CLIP_ZHENG};
    expect(out, n, want_700, 3);

    /* 6:35 -> 六 点 三十 五 分 */
    n = voice_line_clock(6, 35, VOICE_CLIP_COUNT, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_635[] = {VOICE_CLIP_D6, VOICE_CLIP_DIAN, VOICE_CLIP_THIRTY,
                                     VOICE_CLIP_D5, VOICE_CLIP_FEN};
    expect(out, n, want_635, 5);

    /* 7:12 + 催促尾巴 -> …十 二 分 时间不多了哦 */
    n = voice_line_clock(7, 12, VOICE_CLIP_URGENT, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_712[] = {VOICE_CLIP_D7, VOICE_CLIP_DIAN, VOICE_CLIP_TEN,
                                     VOICE_CLIP_D2, VOICE_CLIP_FEN, VOICE_CLIP_URGENT};
    expect(out, n, want_712, 6);

    /* 10 分钟整:十 分 钟了哦(不能读成"一十分") */
    n = voice_line_minutes(VOICE_CLIP_EAT, 10, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_eat10[] = {VOICE_CLIP_EAT, VOICE_CLIP_TEN, VOICE_CLIP_MIN_TAIL};
    expect(out, n, want_eat10, 3);

    /* 22 分钟:已经开吃 二十 二 分钟了哦 */
    n = voice_line_minutes(VOICE_CLIP_EAT, 22, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_eat22[] = {VOICE_CLIP_EAT, VOICE_CLIP_TWENTY, VOICE_CLIP_D2,
                                       VOICE_CLIP_MIN_TAIL};
    expect(out, n, want_eat22, 4);

    /* 整句:6:30 -> 现在是 六 点 三十 分(句首补"现在是") */
    n = voice_line_clock_sentence(6, 30, VOICE_CLIP_COUNT, true, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_now630[] = {VOICE_CLIP_NOW, VOICE_CLIP_D6, VOICE_CLIP_DIAN,
                                        VOICE_CLIP_THIRTY, VOICE_CLIP_FEN};
    expect(out, n, want_now630, 5);

    /* 7:13 + 赶紧出门了 -> 现在是 七 点 十三 分 赶紧出门了 */
    n = voice_line_clock_sentence(7, 13, VOICE_CLIP_HURRY, true, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_hurry713[] = {VOICE_CLIP_NOW, VOICE_CLIP_D7, VOICE_CLIP_DIAN,
                                         VOICE_CLIP_TEN, VOICE_CLIP_D3, VOICE_CLIP_FEN,
                                         VOICE_CLIP_HURRY};
    expect(out, n, want_hurry713, 7);

    /* 7:03 + 时间不多了哦 -> 不说"现在是" */
    n = voice_line_clock_sentence(7, 3, VOICE_CLIP_URGENT, false, out, OFFLINE_VOICE_MAX_CLIPS);
    const voice_clip_t want_urgent703[] = {VOICE_CLIP_D7, VOICE_CLIP_DIAN, VOICE_CLIP_D0,
                                          VOICE_CLIP_D3, VOICE_CLIP_FEN, VOICE_CLIP_URGENT};
    expect(out, n, want_urgent703, 6);

    /* 容量只有 1 时至少保留"现在是",不越界。 */
    voice_clip_t one[1] = {VOICE_CLIP_COUNT};
    n = voice_line_clock_sentence(7, 13, VOICE_CLIP_HURRY, true, one, 1);
    assert(n == 1 && one[0] == VOICE_CLIP_NOW);

    /* 容量不够时必须截断而不是越界写。 */
    voice_clip_t tiny[2] = {VOICE_CLIP_COUNT, VOICE_CLIP_COUNT};
    n = voice_line_clock(6, 35, VOICE_CLIP_HURRY, tiny, 2);
    assert(n == 2 && tiny[0] == VOICE_CLIP_D6 && tiny[1] == VOICE_CLIP_DIAN);

    if (argc > 1) check_bank(argv[1]);
    printf("voice lines OK\n");
    return 0;
}
