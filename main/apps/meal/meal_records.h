// main/apps/meal/meal_records.h —— 吃饭记录(写 NVS,只留最近 10 条)。
#pragma once

#include "esp_err.h"

#include "apps/meal/meal_core.h"

#ifdef __cplusplus
extern "C" {
#endif

// 追加一条记录。内部按"最新在前"维护,超过 10 条丢最旧的。
esp_err_t meal_records_add(const meal_record_t *rec);

// 读出记录(最新在前)。返回实际条数(<= max)。无记录返回 0。
int meal_records_load(meal_record_t *out, int max);

// 清空(设置里的"清除记录"用)。
esp_err_t meal_records_clear(void);

#ifdef __cplusplus
}
#endif
