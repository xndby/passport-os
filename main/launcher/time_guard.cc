// main/launcher/time_guard.cc —— 8 小时对时守卫实现。
//
// 判据(只看 epoch,与时区无关):
//   1. 系统时间 < 2023-11  → RTC 丢失,必须对时
//   2. NVS 里没有 last_sync → 从未对时,必须对时
//   3. now - last_sync > 8h → 超龄,补一次
//
// 刷新流程:StartStation → 连上才启动 SNTP → 等 last_sync 变化或超时
// → home_clock_stop() + StopStation()。全程不阻塞按键路径(默认走后台任务)。
#include "launcher/time_guard.h"

#include "apps/home/home_clock.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "launcher/app_registry.h"
#include "wifi_manager.h"

#include <atomic>
#include <ctime>

namespace {

constexpr char kTag[] = "timeguard";
constexpr int64_t kMaxAgeSec = 8 * 3600;
constexpr int64_t kMinValidEpoch = 1700000000LL;
constexpr int kPollStepMs = 250;

std::atomic<bool> s_busy{false};

bool stale() {
    const time_t now = time(nullptr);
    const int64_t last = home_clock_last_sync();
    if ((int64_t)now < kMinValidEpoch) return true;
    if (last <= 0) return true;
    // 双向判断:时钟被往回拨(now < last)也要重对,只判 now-last > 8h 的话
    // 倒拨之后差值恒为负,永远补不回来。
    const int64_t diff = (int64_t)now - last;
    return diff > kMaxAgeSec || diff < -kMaxAgeSec;
}

// 返回 true 表示时间已新鲜。
bool do_refresh(int wait_ms) {
    if (!stale()) return true;

    // 前台正在用网(或正在关联/DHCP,此时 IsConnected() 还是 false)就让路:
    // 这种情况下即便只调 StopStation() 也会把那次连接打断。少对一次时的代价
    // 只是 RTC 多漂几十秒,掐掉用户正在用的网是实打实的功能故障。
    if (app_registry_active_uses_wifi()) {
        ESP_LOGI(kTag, "refresh skipped: foreground app owns the network");
        return false;
    }

    auto &wifi = WifiManager::GetInstance();
    const int64_t before = home_clock_last_sync();
    // 已经在线 = 还有别的持有者。这时只借它的连接跑一次 SNTP,不关它。
    const bool owned = !wifi.IsConnected();
    if (owned) wifi.StartStation();

    bool ok = false;
    int waited = 0;
    for (; waited < wait_ms; waited += kPollStepMs) {
        // SNTP 需要 lwIP 就绪;连上再起,避免解析器空转。
        if (wifi.IsConnected()) home_clock_start();
        vTaskDelay(pdMS_TO_TICKS(kPollStepMs));
        if (home_clock_last_sync() != before) {
            ok = true;
            break;
        }
    }

    home_clock_stop();
    // 这 15 秒里用户可能已经切进小智/听书并开始连网:关之前再查一次。
    if (owned && !app_registry_active_uses_wifi()) wifi.StopStation();
    ESP_LOGI(kTag, "refresh %s after %d ms (last_sync=%lld, wifi %s)", ok ? "ok" : "timeout",
             waited, (long long)home_clock_last_sync(), owned ? "owned" : "borrowed");
    return ok;
}

void refresh_task(void *) {
    do_refresh(15000);
    s_busy.store(false, std::memory_order_release);
    vTaskDelete(nullptr);
}

}  // namespace

void time_guard_on_wake(void) {
    if (!stale()) return;
    if (s_busy.exchange(true, std::memory_order_acq_rel)) return;
    if (xTaskCreate(refresh_task, "time_guard", 4096, nullptr, 4, nullptr) != pdPASS) {
        s_busy.store(false, std::memory_order_release);
        ESP_LOGW(kTag, "no memory for time guard task");
    }
}

bool time_guard_refresh_blocking(uint32_t wait_ms) {
    if (s_busy.exchange(true, std::memory_order_acq_rel)) {
        // 后台任务正在刷新:等它把 s_busy 放掉,最多等到 wait_ms 结束。
        for (uint32_t waited = 0; waited < wait_ms; waited += kPollStepMs) {
            vTaskDelay(pdMS_TO_TICKS(kPollStepMs));
            if (!s_busy.load(std::memory_order_acquire)) break;
        }
        return !stale();
    }
    const bool ok = do_refresh((int)wait_ms);
    s_busy.store(false, std::memory_order_release);
    return ok;
}
