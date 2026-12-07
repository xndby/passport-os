// main/launcher/time_guard.h —— "上次对时是否超过 8 小时"的守卫。
// 2026-12-07 定制:设备平时不连 Wi-Fi,时间靠 RTC 走;RTC 会漂,
// 所以每次按键唤醒亮屏时检查一次,超龄就补一次 SNTP,完成即断网。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 非阻塞。若从未对时 / 未校准 / 超过 8h,后台起 Wi-Fi + SNTP,完成即断网。
// 已在刷新中则直接返回,不会叠加任务。
void time_guard_on_wake(void);

// 阻塞调用方,最多 wait_ms 毫秒。提醒类功能进入前用它保证时间可信;
// 返回 true 表示时间已新鲜(无需刷新或刷新成功)。
bool time_guard_refresh_blocking(uint32_t wait_ms);

#ifdef __cplusplus
}
#endif
