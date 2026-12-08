#include "apps/home/home_clock.h"

#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include <stdio.h>
#include <time.h>

#include "apps/voice/time_sync.h"
#include "apps/voice/nvs_settings.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "home_clock";

#define CLOCK_EPOCH_MIN 1700000000LL /* 2023-11;早于此视为未校时 */

#ifndef CONFIG_PASSPORT_SNTP_SERVER
#define CONFIG_PASSPORT_SNTP_SERVER "ntp.aliyun.com"
#endif

// 2026-12-07 定制:记录最近一次 SNTP 成功时刻(epoch 秒),掉电保留。
// "超过 8h 未对时"的判断只依赖这个值与当前时间之差,与时区设置无关。
//
// int64 在 32 位 RISC-V 上是两条 32 位访存,写方(SNTP 回调任务)与读方
// (sys_mon / time_guard)并发时可能读到"高半新、低半旧"的撕裂值 —— 那个值
// 会落在一个荒唐的时间上,让 stale() 判错。volatile 只挡住编译器重排,
// 不提供原子性,所以这里用临界区把读写都包起来。
static portMUX_TYPE s_sync_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_last_sync; /* 只在 s_sync_lock 内访问 */

static int64_t last_sync_get(void) {
    taskENTER_CRITICAL(&s_sync_lock);
    const int64_t v = s_last_sync;
    taskEXIT_CRITICAL(&s_sync_lock);
    return v;
}

static void last_sync_set(int64_t v) {
    taskENTER_CRITICAL(&s_sync_lock);
    s_last_sync = v;
    taskEXIT_CRITICAL(&s_sync_lock);
}

static void on_time_sync(struct timeval *tv) {
    if (tv && tv->tv_sec >= CLOCK_EPOCH_MIN) {
        const int64_t now_sec = (int64_t)tv->tv_sec;
        time_sync_set_epoch(now_sec);
        last_sync_set(now_sec);
        nvs_settings_set_last_sync(now_sec);
        ESP_LOGI(TAG, "Time synced, last_sync=%lld", (long long)now_sec);
    }
}

int64_t home_clock_last_sync(void) {
    const int64_t cached = last_sync_get();
    if (cached > 0) return cached;
    int64_t v = 0;
    if (nvs_settings_get_last_sync(&v) == ESP_OK) last_sync_set(v);
    return last_sync_get();
}

void home_clock_start(void) {
    if (esp_sntp_enabled()) return;
    // 单服务器(LWIP_SNTP_MAX_SERVERS=1);默认阿里云,可在本地 sdkconfig
    // 改成本机 NTP。解析失败由 SNTP 自身按间隔重试,无需外层重试任务。
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, CONFIG_PASSPORT_SNTP_SERVER);
    esp_sntp_set_time_sync_notification_cb(on_time_sync);
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP started (%s)", CONFIG_PASSPORT_SNTP_SERVER);
}

void home_clock_stop(void) {
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
        ESP_LOGI(TAG, "SNTP stopped");
    }
}

bool home_clock_valid(void) {
    time_t now = time(NULL);
    return now > CLOCK_EPOCH_MIN;
}

void home_clock_format_time(char *buf, size_t cap) {
    if (!buf || cap < 6) return;
    if (!home_clock_valid()) {
        snprintf(buf, cap, "--:--");
        return;
    }
    time_t t = time(NULL) + (time_t)time_sync_tz_offset_sec();
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(buf, cap, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

void home_clock_format_date(char *buf, size_t cap) {
    if (!buf || cap < 16) return;
    if (!home_clock_valid()) {
        snprintf(buf, cap, "----");
        return;
    }
    time_t t = time(NULL) + (time_t)time_sync_tz_offset_sec();
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(buf, cap, "%02d月%02d日", tm.tm_mon + 1, tm.tm_mday);
}

void home_clock_format_weekday(char *buf, size_t cap) {
    static const char *kWeek[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    if (!buf || cap < 8) return;
    if (!home_clock_valid()) {
        snprintf(buf, cap, "----");
        return;
    }
    time_t t = time(NULL) + (time_t)time_sync_tz_offset_sec();
    struct tm tm;
    gmtime_r(&t, &tm);
    snprintf(buf, cap, "%s", kWeek[tm.tm_wday % 7]);
}
