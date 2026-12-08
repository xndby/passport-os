// main/offline_voice/offline_voice.c —— 从 voice 分区流式播放预生成的语音。
//
// 关键约束(踩过的坑都在这):
//   1. bank 在独立 `voice` 分区,用 esp_partition_mmap 映射成只读指针,
//      不占堆、不拷贝 —— ESP32-C3 的 4 MB app 分区已经放不下这 144 KB。
//      映射前先用 esp_partition_read 读头与索引,只映射真正用到的那几页,
//      不整片映射 896 KB(那会白占 MMU 页)。
//   2. ADPCM 分块按 samples 计数,末块是短块(生成器写的就是短块),
//      绝不能按 ADPCM_BLOCK_SAMPLES 硬解,否则最后一块会读出越界噪声。
//   3. 只走 bsp_audio_init_feedback():codec 被别的 App 占用时它返回
//      ESP_ERR_INVALID_STATE,此处必须让位退出,不能抢别人的音频。
//   4. 提醒音量用 bsp_audio_set_alert_volume():主音量为 0 也要响。
#include "offline_voice/offline_voice.h"

#include "apps/voice/adpcm.h"
#include "bsp_audio.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace {

constexpr char kTag[] = "offline_voice";
constexpr char kPartitionLabel[] = "voice";
constexpr char kBankMagic[4] = {'P', 'V', 'B', '1'};
constexpr uint8_t kBankVersion = 1;
constexpr uint8_t kMaxClips = 32;
constexpr uint32_t kBlockSamples = ADPCM_BLOCK_SAMPLES;
constexpr uint32_t kBankSampleRate = 16000;
constexpr uint32_t kMmapPage = 0x10000;
// 提醒输出电平:与 ui_sfx 告警同一档(-2 dB),保证主音量 0 时仍可听见。
constexpr uint8_t kAlertVolume = 90;
constexpr unsigned kMaxClipsPerLine = OFFLINE_VOICE_MAX_CLIPS;

struct BankHeader {
    char magic[4];
    uint8_t version;
    uint8_t clips;
    uint16_t flags;
    uint32_t data_offset;
};
static_assert(sizeof(BankHeader) == 12, "bank header layout is a wire format");

struct BankEntry {
    uint32_t offset;
    uint32_t samples;
};

struct Request {
    voice_clip_t clips[kMaxClipsPerLine];
    unsigned count;
    uint32_t generation;
};

StaticSemaphore_t s_mutex_buf;
SemaphoreHandle_t s_mutex;   // 保护 s_request;调度不放临界区(拷贝 100+ 字节)
const uint8_t *s_bank;
uint32_t s_data_offset;
uint8_t s_clip_count;
BankEntry s_entries[kMaxClips];
bool s_bank_checked;
TaskHandle_t s_task;
bool s_creating;     // 已有 caller 在 xTaskCreate,别人别再建第二个 worker
Request s_request;
std::atomic<uint32_t> s_generation{0};
std::atomic<bool> s_busy{false};
std::atomic<unsigned> s_spoken{0}, s_failed{0}, s_cancelled{0};
// 解码缓冲按需 malloc:1600 样本 = 3.2 KB,放进 .bss 会吃掉
// verify_sram_budget 给首个堆区留的全部余量(CI 恰好卡在 73728 上限)。

SemaphoreHandle_t mutex() {
    if (!s_mutex) s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_buf);
    return s_mutex;
}

// 分区只解析一次;失败(未烧录/魔数不符)永久降级为不可用,避免每句话重扫分区表。
bool ensure_bank() {
    if (s_bank_checked) return s_bank != nullptr;
    s_bank_checked = true;

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, kPartitionLabel);
    if (!part) {
        ESP_LOGW(kTag, "no '%s' partition; offline voice disabled", kPartitionLabel);
        return false;
    }

    BankHeader header{};
    if (esp_partition_read(part, 0, &header, sizeof(header)) != ESP_OK) {
        ESP_LOGW(kTag, "cannot read '%s' header", kPartitionLabel);
        return false;
    }
    if (std::memcmp(header.magic, kBankMagic, sizeof(kBankMagic)) != 0 ||
        header.version != kBankVersion || header.clips == 0 || header.clips > kMaxClips) {
        ESP_LOGW(kTag, "'%s' has no valid bank (magic=%.4s ver=%u clips=%u)",
                 kPartitionLabel, header.magic, (unsigned)header.version, (unsigned)header.clips);
        return false;
    }

    const size_t index_bytes = (size_t)header.clips * sizeof(BankEntry);
    if (sizeof(BankHeader) + index_bytes > part->size ||
        esp_partition_read(part, sizeof(BankHeader), s_entries, index_bytes) != ESP_OK) {
        ESP_LOGW(kTag, "cannot read '%s' index", kPartitionLabel);
        return false;
    }

    // 只映射真正用到的范围,向上取整到 MMU 页。
    uint32_t payload_end = header.data_offset;
    for (unsigned i = 0; i < header.clips; ++i) {
        const uint32_t samples = s_entries[i].samples;
        if (!samples) continue;
        // 每 1600 样本一块、每块自带 4 字节头。之前按"整段只有一块"算
        // (只加一个 ADPCM_HEADER_BYTES),对 9 块的片段会少算 32 字节。
        // 现在总量只差几十字节看不出来,但语音库一旦扩容把末尾推到 64 KB
        // 页边界附近,mmap 就会短一截,解最后一块时越界读。
        const uint32_t blocks = (samples + ADPCM_BLOCK_SAMPLES - 1) / ADPCM_BLOCK_SAMPLES;
        const uint32_t end = header.data_offset + s_entries[i].offset +
                             blocks * ADPCM_HEADER_BYTES + samples / 2;
        if (end > payload_end) payload_end = end;
    }
    if (payload_end > part->size) {
        ESP_LOGW(kTag, "bank claims %u bytes but partition is %u",
                 (unsigned)payload_end, (unsigned)part->size);
        return false;
    }
    const size_t span = (payload_end + kMmapPage - 1) & ~(size_t)(kMmapPage - 1);

    const void *mapped = nullptr;
    esp_partition_mmap_handle_t handle = 0;
    if (esp_partition_mmap(part, 0, span, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
        ESP_LOGW(kTag, "mmap %u bytes failed", (unsigned)span);
        return false;
    }
    s_bank = static_cast<const uint8_t *>(mapped);
    s_data_offset = header.data_offset;
    s_clip_count = header.clips;
    ESP_LOGI(kTag, "voice bank ready: %u clips, %u bytes mapped", (unsigned)header.clips,
             (unsigned)span);
    return true;
}

const BankEntry *clip_entry(voice_clip_t id) {
    if ((unsigned)id >= s_clip_count) return nullptr;
    return s_entries[(unsigned)id].samples ? &s_entries[(unsigned)id] : nullptr;
}

bool stream_clip(const BankEntry *entry, uint32_t generation, int16_t *pcm) {
    const uint8_t *cursor = s_bank + s_data_offset + entry->offset;
    uint32_t remaining = entry->samples;
    while (remaining) {
        if (s_generation.load(std::memory_order_acquire) != generation) return false;
        const uint32_t n = remaining > kBlockSamples ? kBlockSamples : remaining;
        const size_t bytes = ADPCM_HEADER_BYTES + n / 2;
        if (adpcm_decode_block(cursor, bytes, n, pcm, kBlockSamples) != n) {
            ESP_LOGW(kTag, "decode shortfall at %u samples", (unsigned)n);
            return false;
        }
        if (bsp_audio_write(pcm, n * sizeof(int16_t)) != ESP_OK) return false;
        cursor += bytes;
        remaining -= n;
    }
    return true;
}

void play_request(const Request &request) {
    const uint32_t generation = request.generation;
    bool owned = false;
    // codec 可能正被小智/听书占用:给最多 500 ms 让位窗口,抢不到就放弃
    // (提醒是"再说一遍就行"的场景,不值得为抢占把别人的对话切碎)。
    for (int attempt = 0; attempt < 25 && !owned; ++attempt) {
        if (s_generation.load(std::memory_order_acquire) != generation) return;
        if (bsp_audio_init_feedback() == ESP_OK) {
            owned = true;
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    if (!owned) {
        s_failed.fetch_add(1);
        ESP_LOGW(kTag, "codec busy; dropped %u clips", request.count);
        return;
    }
    bsp_audio_set_alert_volume(kAlertVolume);
    if (bsp_audio_set_format(kBankSampleRate, 16, 1) != ESP_OK) {
        s_failed.fetch_add(1);
        bsp_audio_deinit();
        return;
    }
    int16_t *pcm = static_cast<int16_t *>(std::malloc(kBlockSamples * sizeof(int16_t)));
    if (!pcm) {
        s_failed.fetch_add(1);
        ESP_LOGW(kTag, "no memory for the decode buffer");
        bsp_audio_deinit();
        return;
    }
    bool complete = true;
    for (unsigned i = 0; i < request.count && complete; ++i) {
        const BankEntry *entry = clip_entry(request.clips[i]);
        if (!entry) {
            ESP_LOGW(kTag, "clip %u missing", (unsigned)request.clips[i]);
            continue;
        }
        complete = stream_clip(entry, generation, pcm);
    }
    if (complete) {
        // 紧凑 DMA 环只容 40 ms:补一块静音让它排空,再等 60 ms 才拆 codec,
        // 否则 TTS 尾巴会被截断(用户听起来像"说到一半没了")。
        std::memset(pcm, 0, kBlockSamples * sizeof(int16_t));
        bsp_audio_write(pcm, kBlockSamples * sizeof(int16_t));
        vTaskDelay(pdMS_TO_TICKS(60));
    }
    std::free(pcm);
    bsp_audio_deinit();
    if (complete) {
        s_spoken.fetch_add(1);
    } else if (s_generation.load(std::memory_order_acquire) == generation) {
        s_failed.fetch_add(1);
    } else {
        s_cancelled.fetch_add(1);
    }
}

void worker(void *) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            Request request;
            xSemaphoreTake(mutex(), portMAX_DELAY);
            request = s_request;
            xSemaphoreGive(mutex());
            if (!request.count) break;
            s_busy.store(true, std::memory_order_release);
            play_request(request);
            xSemaphoreTake(mutex(), portMAX_DELAY);
            const bool more = s_request.generation != request.generation;
            xSemaphoreGive(mutex());
            if (!more) {
                s_busy.store(false, std::memory_order_release);
                break;
            }
        }
    }
}

}  // namespace

bool offline_voice_available(void) { return ensure_bank(); }

bool offline_voice_say(const voice_clip_t *clips, unsigned count) {
    if (!clips || !count || !ensure_bank()) return false;
    if (count > kMaxClipsPerLine) count = kMaxClipsPerLine;

    xSemaphoreTake(mutex(), portMAX_DELAY);
    for (unsigned i = 0; i < count; ++i) s_request.clips[i] = clips[i];
    s_request.count = count;
    const uint32_t generation = s_generation.fetch_add(1) + 1;
    s_request.generation = generation;
    TaskHandle_t handle = s_task;
    // 只有第一个 caller 拿到"创建权"。两条播报请求几乎同时到达时,如果都看到
    // s_task == nullptr 就各自 xTaskCreate,会拉出两个 worker 抢同一个 codec。
    const bool create = handle == nullptr && !s_creating;
    if (create) s_creating = true;
    xSemaphoreGive(mutex());

    if (create) {
        // 优先级 5:与 ui_sfx 同档,高于 LVGL(4),低于按键轮询(6)。
        // 注意不能在持锁时创建:新任务优先级可能高于调用者,它一启动就去抢
        // 同一把锁,会把创建者自己锁死。
        const BaseType_t rc = xTaskCreate(worker, "offline_voice", 3584, nullptr, 5, &handle);
        xSemaphoreTake(mutex(), portMAX_DELAY);
        s_task = rc == pdPASS ? handle : nullptr;
        s_creating = false;
        xSemaphoreGive(mutex());
        if (rc != pdPASS) {
            s_failed.fetch_add(1);
            ESP_LOGW(kTag, "no memory for voice task");
            return false;
        }
    }
    // 拿到句柄就敲一下。没有句柄说明别人正在创建:request 里已经是最新的句子,
    // 它建好后的那一次 notify 会把最新内容带走,这里不用等。
    if (handle) xTaskNotifyGive(handle);
    return true;
}

uint32_t offline_voice_duration_ms(const voice_clip_t *clips, unsigned count) {
    if (!clips || !count || !ensure_bank()) return 0;
    if (count > kMaxClipsPerLine) count = kMaxClipsPerLine;
    uint64_t samples = 0;
    for (unsigned i = 0; i < count; ++i) {
        const BankEntry *entry = clip_entry(clips[i]);
        if (entry) samples += entry->samples;
    }
    // 每句收尾还有一块静音 + 60 ms 排空(见 play_request)。
    return (uint32_t)(samples * 1000 / kBankSampleRate) + 100 + 60;
}

bool offline_voice_busy(void) { return s_busy.load(std::memory_order_acquire); }

void offline_voice_stop(void) {
    s_generation.fetch_add(1);
    xSemaphoreTake(mutex(), portMAX_DELAY);
    s_request.count = 0;
    TaskHandle_t handle = s_task;
    xSemaphoreGive(mutex());
    if (handle) xTaskNotifyGive(handle);
}

void offline_voice_log_diagnostics(void) {
    ESP_LOGI(kTag, "Voice: spoken=%u failed=%u cancelled=%u available=%d",
             s_spoken.load(), s_failed.load(), s_cancelled.load(), (int)(s_bank != nullptr));
}
