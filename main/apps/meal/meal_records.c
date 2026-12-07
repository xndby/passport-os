// main/apps/meal/meal_records.c —— 吃饭记录存储。
//
// 一条 blob 存整个环形数组(10 条 × 16 B = 160 B),比 10 个 key 更省 NVS 空间,
// 也避免"计数器和内容不同步"。每次追加写一次,吃饭一天最多 2~3 次,擦写压力可忽略。
#include "apps/meal/meal_records.h"

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include <string.h>

#define TAG "meal_rec"
#define NS "meal"
#define KEY "recent"

typedef struct {
    uint8_t count;                        // 有效条数(<= MEAL_RECORD_MAX)
    uint8_t reserved[3];
    meal_record_t items[MEAL_RECORD_MAX];  // [0] 最新
} blob_t;

esp_err_t meal_records_add(const meal_record_t *rec) {
    if (!rec) return ESP_ERR_INVALID_ARG;

    blob_t blob;
    memset(&blob, 0, sizeof(blob));
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        // 命名空间不存在时 nvs_open(READWRITE) 会自动创建;失败只可能是 NVS 没初始化。
        ESP_LOGW(TAG, "nvs_open failed: %s", esp_err_to_name(e));
        return e;
    }

    size_t len = sizeof(blob);
    if (nvs_get_blob(h, KEY, &blob, &len) != ESP_OK || len != sizeof(blob) ||
        blob.count > MEAL_RECORD_MAX) {
        memset(&blob, 0, sizeof(blob));
    }

    // 整体后移一格,新的放最前;满了就丢掉最旧的。
    const int keep = blob.count < MEAL_RECORD_MAX ? blob.count : MEAL_RECORD_MAX - 1;
    for (int i = keep; i > 0; --i) blob.items[i] = blob.items[i - 1];
    blob.items[0] = *rec;
    blob.count = (uint8_t)(keep + 1);

    e = nvs_set_blob(h, KEY, &blob, sizeof(blob));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) ESP_LOGW(TAG, "write failed: %s", esp_err_to_name(e));
    return e;
}

int meal_records_load(meal_record_t *out, int max) {
    if (!out || max <= 0) return 0;

    blob_t blob;
    memset(&blob, 0, sizeof(blob));
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return 0;
    size_t len = sizeof(blob);
    const esp_err_t e = nvs_get_blob(h, KEY, &blob, &len);
    nvs_close(h);
    if (e != ESP_OK || len != sizeof(blob) || blob.count > MEAL_RECORD_MAX) return 0;

    const int n = blob.count < max ? blob.count : max;
    memcpy(out, blob.items, (size_t)n * sizeof(meal_record_t));
    return n;
}

esp_err_t meal_records_clear(void) {
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return e;
    e = nvs_erase_key(h, KEY);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}
