// main/launcher/deep_sleep.cc —— 定时深睡执行层。
//
// 三条不能忘的前提(每一条都是踩出来的):
//  1. 调度权不在 sys_mon。sys_mon 的栈是 2560 B,只够"置标志";入睡要跑
//     esp_wifi_stop()、6 个 BSP 端口(I2C 事务 / codec 删除 / SPI / NVS 写)和
//     esp_deep_sleep_start(),必须由 input 任务(9 KB)执行。
//  2. 硬件关断序列**不可回滚**。display 停了 LEDC、audio 删了 codec、i2c 已交回,
//     就没有"点亮提示"的能力了。所以拆成阶段 A(可回滚)+ 阶段 B(不可逆提交,
//     失败记错误位图后 esp_restart())。
//  3. 分段睡眠的漂移必须跟"本段期望醒来时刻"比。跟最终目标比会算出 -8h15m,
//     连续 3 段把自愈闸顶爆,自己把自己的降级逻辑触发。
#include "launcher/deep_sleep.h"

#include "apps/home/home_clock.h"
#include "apps/pomodoro/app_pomodoro.h"
#include "apps/school_alarm/school_alarm.h"
#include "apps/voice/time_sync.h"
#include "launcher/settings.h"
#include "bsp_audio.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "launcher/app_registry.h"
#include "launcher/deep_audit.h"
#include "launcher/sleep_schedule.h"
#include "offline_voice/offline_voice.h"
#include "nvs.h"

#include <atomic>
#include <cstring>
#include <ctime>

namespace {

constexpr char kTag[] = "deep_sleep";
constexpr uint32_t kMagic = 0x44534C50u;  // 'DSLP'
// v2:新增 selftest 字段。改布局必须动 version,否则旧 RTC 内容会被当成
// 新结构解析(字段错位比直接失效更难查)。
constexpr uint16_t kVersion = 2;
constexpr gpio_num_t kWakePin = GPIO_NUM_0;

// 上电后 3 分钟内不自动入睡:留出人工/自动干预窗口。分段续睡不受此限。
constexpr int64_t kFirstEntryUptimeUs = 180LL * 1000000LL;
// 一晚 34 次左右;超过这个数说明在打转(比如计划点算不出来),强制正常启动。
constexpr uint16_t kMaxChunkWakes = 400;
// 续睡的最小片段:再短就没有意义,而且能让"快到点"时精确落在计划点上。
constexpr int32_t kChunkMinSec = 5;

constexpr char kNvsNamespace[] = "dsleep";
constexpr char kNvsKey[] = "audit";

// RTC_NOINIT:深睡与软复位都保留,只有上电才失效(magic 校验)。
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t timer_wake_count;   // 连续被 RTC timer 唤醒的次数(期间没有人工按键)
    uint8_t  fail_streak;        // 连续"本段漂移异常 / 端口失败"的次数
    uint8_t  fail_bitmap;        // 阶段 B 里哪一步失败(位图),0 = 正常
    uint8_t  target_type;        // sleep_target_t
    uint8_t  user_off;           // 1 = 上次是用户主动关机或无定时目标(timed=false)
    uint8_t  selftest;           // 1 = 这次是串口 'n' 的定时自检,醒来必须回桌面
    // 诊断:上一次唤醒的真实原因与复位原因。真机出问题时 USB 早断了,只能靠
    // 这两个值回来复盘 —— "以为是 GPIO 唤醒,其实是 TIMER" 这种必须能看见。
    uint8_t  last_cause;
    uint8_t  last_reset;
    int32_t  worst_drift_sec;    // 本次睡眠列车上最差的漂移(带符号,取绝对值最大的那次)
    int64_t  slept_at_epoch;     // 入睡墙钟
    int64_t  chunk_wake_epoch;   // 本段 RTC timer 期望的醒来时刻
    int64_t  target_epoch;       // 业务目标时刻(如 06:30),与上面分开存
} deep_state_t;

RTC_NOINIT_ATTR deep_state_t s_state;

std::atomic<bool> s_request{false};
std::atomic<bool> s_school_hint{false};
std::atomic<bool> s_in_sleep{false};

// deep_sleep_boot() 跑在 nvs_flash_init() 之前,不能直接写 Flash,先攒在 RAM。
// 每次启动最多一条(失败位图 / 按键开机二选一,自检自己写完就刷),2 个够用;
// 这块是 .bss,SRAM 预算本来就紧,不要随手放大。
constexpr unsigned kPendingMax = 2;
deep_audit_record_t s_pending[kPendingMax];
unsigned s_pending_count = 0;

bool state_valid() { return s_state.magic == kMagic && s_state.version == kVersion; }

void state_reset() {
    memset(&s_state, 0, sizeof(s_state));
    s_state.magic = kMagic;
    s_state.version = kVersion;
}

// ---------------------------------------------------------------- 审计环(NVS)

void load_ring(deep_audit_ring_t *ring) {
    deep_audit_init(ring);
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(*ring);
    if (nvs_get_blob(h, kNvsKey, ring, &len) != ESP_OK || len != sizeof(*ring)) {
        deep_audit_init(ring);
    }
    nvs_close(h);
}

void save_ring(const deep_audit_ring_t *ring) {
    nvs_handle_t h;
    if (nvs_open(kNvsNamespace, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, kNvsKey, ring, sizeof(*ring)) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

// 只在"异常 / 到达目标点 / 按键开机"时记录。正常分段醒来只累加 RTC_NOINIT 计数器,
// 不碰 Flash —— 一晚 34 次都写的话,一年多出一万多次擦写,还拖长每次唤醒的耗电。
void queue_record(deep_wake_t wake, int64_t planned, int64_t actual, int32_t drift,
                  uint8_t bitmap) {
    if (s_pending_count >= kPendingMax) return;
    deep_audit_record_t rec = {};
    rec.planned_epoch = planned;
    rec.actual_epoch = actual;
    rec.drift_sec = drift;
    rec.wake = static_cast<uint8_t>(wake);
    rec.fail_bitmap = bitmap;
    rec.target_type = s_state.target_type;
    s_pending[s_pending_count++] = rec;
}

// ---------------------------------------------------------------- 安全闸

bool timed_sleep_enabled() {
#if CONFIG_PASSPORT_TIMED_SLEEP
    return true;
#else
    return false;
#endif
}

bool usb_host_attached() { return usb_serial_jtag_is_connected(); }

// 深睡的基础闸门。require_clock=true 时（需要算 06:30 计划点）额外要求时钟可信；
// 寒暑假关闭上学提醒、只走纯 GPIO 深睡时，不需要算计划点，不必被时钟闸门挡死。
bool deep_sleep_allowed(bool require_clock) {
    if (!timed_sleep_enabled()) return false;
    if (state_valid() && deep_audit_downgraded(s_state.fail_streak)) return false;
    if (require_clock && !home_clock_valid()) return false;
    if (usb_host_attached()) return false;      // 插着线永不睡(过去两次"设备静默"的根因)
    return true;
}

constexpr uint16_t kButtonRanges[BSP_BTN_COUNT][2] = BSP_BTN_MV_TABLE;

// 朝 target 睡一段:不超过单段上限,落地就是 target 本身(±漂移)。
// 注意不能用 sleep_schedule_plan() 返回的 sleep_sec —— 它减掉了 90 s 余量,
// 照它睡会在 target-90 s 醒一次、再补睡 90 s,白醒一趟且余量形同虚设。
int32_t chunk_toward(int64_t now, int64_t target, int32_t max_sec) {
    int64_t remain = target - now;
    if (remain <= 0) return 0;
    if (remain > max_sec) remain = max_sec;
    if (remain < kChunkMinSec) remain = kChunkMinSec;
    return static_cast<int32_t>(remain);
}

bool wake_key_released() {
    // 判据必须是"三个键全部松开",不是"UP 没按着"。
    // 三键共用一路 ADC:UP 0 mV / DOWN ≈300 mV / OK ≈595 mV,而 GPIO0 的数字
    // 低阈值约 0.8 V —— **DOWN 和 OK 按着时 `gpio_get_level()` 同样是 0**。
    // 只要还有一个键没松,armed 的低电平唤醒条件在入睡瞬间就成立,设备会立刻
    // 醒过来(长按 OK 关机 → 立刻重启 → 被当成"兜里误触"再睡一次)。
    // 松开态是上拉到 3300 mV,所以 >= 1000 mV 才算真的没人碰。
    const int mv = bsp_button_read_mv();
    if (mv < 0) return true;   // 读不到(未初始化/抑制窗):交给阶段 B 的数字回读兜底
    return mv >= kButtonRanges[BSP_BTN_COUNT - 1][1];
}

// ---------------------------------------------------------------- 入睡

[[noreturn]] void commit_failed(unsigned step, esp_err_t err) {
    // 阶段 B 失败:已经没有"点亮提示"的能力了,只能记位图再重启,
    // 由 deep_sleep_boot() 读位图降级。不追求原地恢复,只追求能重新起来。
    // 只记位图,不在这里累加 fail_streak —— 由 deep_sleep_boot() 消费位图时统一加,
    // 否则一次失败会被记两次,三次就能把设备降级。
    s_state.fail_bitmap = static_cast<uint8_t>(1u << step);
    ESP_LOGE(kTag, "deep sleep port %u failed: %s -> restart", step, esp_err_to_name(err));
    esp_restart();
}

// sleep_sec <= 0 表示只挂 GPIO(关机式)。成功即睡到重启,不会返回。
[[noreturn]] void enter_sleep(const char *reason, int32_t sleep_sec, bool timed) {
    if (!state_valid()) state_reset();

    // ---------------- 阶段 A:可回滚 ----------------
    // ① 按键检查必须在停 Wi-Fi / 写黑匣子之前:一旦因为"键还按着"取消入睡,
    //    网络已经断了、状态块也已经被写脏,下次醒来会读到一份不属于它的记录。
    // 等三个键全部松开再武装低电平唤醒。长按 OK 关机时用户通常在看"已关机"
    // 提示,1.8 s 之后松手,3 s 的窗口够用。
    for (int waited = 0; !wake_key_released(); waited += 20) {
        if (waited >= 3000) {
            // 还在按:睡下去会被自己的低电平立刻叫醒,然后 power_boot_check()
            // 看到"键一直按着"就当成正常开机。这里**不重启** —— 重启比"没关成机"
            // 更糟(用户会以为设备坏了),而且重启还会再走一遍开机流程。
            ESP_LOGW(kTag, "%s: key still held after 3 s; sleeping anyway", reason);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    const int64_t now = static_cast<int64_t>(time(nullptr));
    s_state.slept_at_epoch = now;
    s_state.chunk_wake_epoch = sleep_sec > 0 ? now + sleep_sec : 0;
    // 记下这次是"定时深睡"还是"用户主动关机":误触唤醒回睡时必须沿用同一个
    // 意图,不能把用户关掉的机器偷偷挂上 06:30 的定时唤醒。
    s_state.user_off = timed ? 0 : 1;

    // ② 关 Wi-Fi。已经关了就忽略错误。
    esp_wifi_stop();

    ESP_LOGW(kTag, "deep sleep: %s timed=%d sleep=%d s target=%d (streak=%u wakes=%u)",
             reason, timed ? 1 : 0, sleep_sec, s_state.target_type,
             static_cast<unsigned>(s_state.fail_streak),
             static_cast<unsigned>(s_state.timer_wake_count));

    // ---------------- 阶段 B:不可逆提交 ----------------
    // 顺序不能换:battery/audio 走 I2C,必须在引脚交回之前写完寄存器。
    esp_err_t e = bsp_battery_sleep();
    if (e != ESP_OK) commit_failed(0, e);
    e = bsp_audio_sleep();
    if (e != ESP_OK) commit_failed(1, e);
    e = bsp_audio_prepare_deep_sleep();
    if (e != ESP_OK) commit_failed(2, e);
    e = bsp_i2c_prepare_deep_sleep();
    if (e != ESP_OK) commit_failed(3, e);

    // LVGL 还活着的话必须持锁再睡:之后不能有任何 flush 写进已 SLPIN 的面板。
    // 分段续睡时 LVGL 根本没建,lvgl_port_lock() 会碰到未创建的互斥量。
    if (bsp_lvgl_ready()) bsp_lvgl_lock(1000);

    e = bsp_display_prepare_deep_sleep();
    if (e != ESP_OK) commit_failed(4, e);

    int level = 1;
    e = bsp_button_prepare_deep_sleep(&level);
    if (e != ESP_OK) commit_failed(5, e);
    // level == 0 只告警不中止:本机三键共用一路 ADC,DOWN(300 mV)/OK(595 mV)
    // 的数字电平同样是 0,但只有 UP 能把脚拉到 0 V。真正的"UP 是否按着"已经在
    // 阶段 A 用 ADC 电压判过了;这里回读只用于日志。
    if (level == 0) {
        ESP_LOGW(kTag, "GPIO%d still reads low after hand-back (DOWN/OK held?)",
                 (int)GPIO_NUM_0);
    }

    // 唤醒源必须先清空再按需武装。
    // CONFIG_PM_ENABLE + light_sleep_enable=true 时,Tickless Idle 每次进浅睡
    // 都会在内部调 esp_sleep_enable_timer_wakeup() 挂一个几十 ms~1 s 的 RTC
    // timer(用来按 tick 唤醒);浅睡醒来它**不会清零**。关机式深睡
    // (timed=false)只跳过自己的 timer 武装,于是直接继承了那条残留 →
    // 刚睡下不到 1 s 就被 ESP_SLEEP_WAKEUP_TIMER 叫醒。真机 2026-12-08:
    // 长按 OK 关机 → 黑屏约 1 s → 自己启动到桌面,审计里 cause=4 reset=8。
    // 没激活过唤醒源时它会返回 ESP_ERR_INVALID_STATE,那不算错。
    const esp_err_t cleared = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (cleared != ESP_OK && cleared != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(kTag, "clear wakeup sources: %s", esp_err_to_name(cleared));
    }

    // 唤醒源必须检查返回值:武装失败就等于"没有唤醒源",睡下去只能拔电。
    // 上一版直接忽略返回值,真机出问题时只能靠猜。
    esp_err_t arm = ESP_OK;
    if (timed && sleep_sec > 0) {
        arm = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(sleep_sec) * 1000000ULL);
        if (arm != ESP_OK) ESP_LOGE(kTag, "arm timer wakeup failed: %s", esp_err_to_name(arm));
    }
    esp_err_t arm_gpio = esp_deep_sleep_enable_gpio_wakeup(1ULL << kWakePin,
                                                           ESP_GPIO_WAKEUP_GPIO_LOW);
    if (arm_gpio != ESP_OK) {
        ESP_LOGE(kTag, "arm gpio wakeup failed: %s", esp_err_to_name(arm_gpio));
        if (arm == ESP_OK) arm = arm_gpio;
    }
    if (arm != ESP_OK) commit_failed(7, arm);

    // 入睡前最后一刻的电平:低电平唤醒条件下,这里为 0 就等于"立刻醒"。
    ESP_LOGW(kTag, "entering sleep: gpio%d level=%d sleep=%d s timer=%d",
             (int)kWakePin, gpio_get_level(kWakePin), sleep_sec, timed ? 1 : 0);

    s_in_sleep.store(true);
    esp_deep_sleep_start();   // 不返回
    __builtin_unreachable();
}

}  // namespace

// -------------------------------------------------------------------- 公开 API

deep_boot_t deep_sleep_boot(void) {
    const int boot_cause = static_cast<int>(esp_sleep_get_wakeup_cause());
    const int boot_reset = static_cast<int>(esp_reset_reason());
    if (state_valid()) {
        s_state.last_cause = static_cast<uint8_t>(boot_cause);
        s_state.last_reset = static_cast<uint8_t>(boot_reset);
    }
    ESP_LOGW(kTag, "boot: cause=%d reset=%d magic=%s", boot_cause, boot_reset,
             state_valid() ? "ok" : "bad");

    if (!state_valid()) {
        // 上电:RTC_NOINIT 内容无意义。也可能上次是关机式深睡后拔了电。
        state_reset();
        return DEEP_BOOT_NONE;
    }

    // ① 先收尾"失败的深睡"。esp_restart() 是软件复位,
    //    esp_sleep_get_wakeup_cause() 返回 UNDEFINED 而不是 TIMER/GPIO ——
    //    只按 TIMER/GPIO 分流的话 fail_bitmap 永远不会被消费,自证降级形同虚设。
    if (s_state.fail_bitmap) {
        const uint8_t bitmap = s_state.fail_bitmap;
        s_state.fail_bitmap = 0;
        s_state.fail_streak = deep_audit_next_fail_streak(s_state.fail_streak, 0, bitmap);
        queue_record(DEEP_WAKE_RESTART, s_state.chunk_wake_epoch,
                     static_cast<int64_t>(time(nullptr)), 0, bitmap);
        ESP_LOGE(kTag, "previous sleep failed (bitmap=0x%02x reset=%d streak=%u)",
                 bitmap, static_cast<int>(esp_reset_reason()),
                 static_cast<unsigned>(s_state.fail_streak));
        return DEEP_BOOT_NONE;
    }

    const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

    if (cause == ESP_SLEEP_WAKEUP_GPIO) {
        // 用户按键:分段列车结束,重新计数。记一条,方便回来看"是不是误触"。
        s_state.timer_wake_count = 0;
        s_state.worst_drift_sec = 0;
        queue_record(DEEP_WAKE_GPIO, s_state.chunk_wake_epoch,
                     static_cast<int64_t>(time(nullptr)), 0, 0);
        return DEEP_BOOT_NONE;
    }

    if (cause != ESP_SLEEP_WAKEUP_TIMER) return DEEP_BOOT_NONE;

    const int64_t now = static_cast<int64_t>(time(nullptr));

    // 走漂移判定之前必须先按"这次唤醒该不该发生"分流。
    // 顺序错了会连锁:关机式深睡(chunk_wake_epoch=0)一旦被残留 timer 叫醒,
    // drift 会被算成 now-0 ≈ 1.79e9 s,必然判成漂移异常 → fail_streak 三次
    // 就触发 deep_audit_downgraded(),在下面几行的降级分支里提前 return
    // DEEP_BOOT_NONE,**把"没有计划点就回睡"那条兜底整个绕过** → 关机变开机。
    // 真机 2026-12-08:streak 一路涨到 6,每次长按 OK 关机都黑 1 s 后自启。

    // ① 串口 'n' 的定时自检:只验"睡得着、醒得来、漂多少",醒来必须回桌面。
    //    没有这个标志时,target_type=NONE 会把它当成"无计划点"再睡回去,
    //    而在 user_off=0 下那就是直接睡到下一个正式计划点(06:30)。
    if (s_state.selftest) {
        s_state.selftest = 0;
        const bool clock_ok = now >= 1700000000LL && s_state.chunk_wake_epoch > 0;
        const int32_t d = clock_ok
                              ? static_cast<int32_t>(now - s_state.chunk_wake_epoch) : 0;
        queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, d, 0);
        ESP_LOGW(kTag, "timer self-test done: drift=%+ld s (clock=%d)",
                 static_cast<long>(d), clock_ok ? 1 : 0);
        return DEEP_BOOT_NONE;
    }

    // ② 用户主动关机(只挂了 GPIO)却醒在 timer 上:这是残留唤醒源,不是漂移。
    //    记账可以,但**不能碰 fail_streak / worst_drift** —— 它跟"定时睡不准"
    //    是两回事,记进去只会把定时深睡永久降级。
    if (s_state.user_off) {
        queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, 0, 0);
        ESP_LOGW(kTag, "timer wake while user_off (stale wakeup source?); sleeping again");
        return DEEP_BOOT_CONTINUE;
    }

    // ③ 剩下的才可能是正常定时唤醒。没有本段/没有目标都不算漂移。
    if (s_state.chunk_wake_epoch <= 0 || s_state.target_type == SLEEP_TARGET_NONE) {
        queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, 0, 0);
        ESP_LOGW(kTag, "timer wake without a plan point; sleeping again");
        return DEEP_BOOT_CONTINUE;
    }

    if (now < 1700000000LL) {
        // 时间没恢复(RTC 掉过电):算不出漂移,分段也失去意义。
        // 直接正常启动,让 time_guard 的补对时逻辑接管。
        ESP_LOGW(kTag, "timer wake but clock invalid; booting normally");
        return DEEP_BOOT_NONE;
    }
    const int32_t drift = static_cast<int32_t>(now - s_state.chunk_wake_epoch);
    if (s_state.timer_wake_count < 0xFFFF) s_state.timer_wake_count++;
    // 必须比绝对值:上一版写成 `drift > worst || -drift > worst`,worst 为 -5
    // 时下一段 +1 也会满足条件,把 -5 覆盖成 +1,最差值就丢了。
    const int32_t drift_mag = drift < 0 ? -drift : drift;
    const int32_t worst_mag = s_state.worst_drift_sec < 0
                                  ? -s_state.worst_drift_sec : s_state.worst_drift_sec;
    if (drift_mag > worst_mag) s_state.worst_drift_sec = drift;
    s_state.fail_streak = deep_audit_next_fail_streak(s_state.fail_streak, drift, 0);
    ESP_LOGI(kTag, "timer wake #%u drift=%+ld s streak=%u target=%u",
             static_cast<unsigned>(s_state.timer_wake_count), static_cast<long>(drift),
             static_cast<unsigned>(s_state.fail_streak),
             static_cast<unsigned>(s_state.target_type));

    if (deep_audit_downgraded(s_state.fail_streak)) {
        // 连续 3 次漂移异常:不再信任定时唤醒,退化成熄屏浅睡。
        queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, drift, 0);
        ESP_LOGE(kTag, "drift out of range %u times; timed sleep disabled",
                 static_cast<unsigned>(s_state.fail_streak));
        return DEEP_BOOT_NONE;
    }
    if (s_state.timer_wake_count > kMaxChunkWakes) {
        queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, drift, 0);
        ESP_LOGE(kTag, "%u chunk wakes in a row; giving up for this train",
                 static_cast<unsigned>(s_state.timer_wake_count));
        return DEEP_BOOT_NONE;
    }

    if (s_state.target_type == SLEEP_TARGET_NONE) {
        // 理论上走不到这里(上面 ③ 已经拦过),留着是为了将来加新的返回路径时
        // 别把"没有计划点却亮屏"这个真机事故放回来。
        ESP_LOGW(kTag, "timer wake without a plan point (user_off=%u); sleeping again",
                 (unsigned)s_state.user_off);
        return DEEP_BOOT_CONTINUE;
    }

    if (now >= s_state.target_epoch) {
        // 到了计划点 = 一次"里程碑":把连续分段计数清零。这样 kMaxChunkWakes
        // 量的是"连续多少段没到达任何计划点",才真的能抓到打转;否则正常待机
        // 一天 96 段,四天就把上限顶了。
        s_state.timer_wake_count = 0;
        if (s_state.target_type == SLEEP_TARGET_SCHOOL) {
            // ADR-008:工作日 06:30-07:15 是唯一允许定时唤醒自动亮屏的例外。
            queue_record(DEEP_WAKE_TIMER, s_state.chunk_wake_epoch, now, drift, 0);
            s_school_hint.store(true, std::memory_order_release);
            return DEEP_BOOT_WOKE_TARGET;
        }
        // 其他计划点只决定"睡到什么时候",到点不亮屏、不进 UI(ADR-008)。
        // 交给 power_continue_deep_sleep() 重新排到下一个计划点继续睡。
        return DEEP_BOOT_CONTINUE;
    }
    return DEEP_BOOT_CONTINUE;
}

bool deep_sleep_keep_timer_on_bump(void) {
    // 上次是用户主动关机 → 误触回睡也必须保持"关机式"(只挂 GPIO)。
    return state_valid() && !s_state.user_off;
}

bool deep_sleep_take_school_hint(void) {
    return s_school_hint.exchange(false, std::memory_order_acq_rel);
}

void deep_sleep_flush_audit(void) {
    if (!s_pending_count) return;
    deep_audit_ring_t ring;
    load_ring(&ring);
    for (unsigned i = 0; i < s_pending_count; ++i) deep_audit_append(&ring, &s_pending[i]);
    s_pending_count = 0;
    save_ring(&ring);
}

void deep_sleep_request(void) {
    if (!timed_sleep_enabled()) return;
    if (s_request.load(std::memory_order_acquire)) return;
    if (s_in_sleep.load(std::memory_order_acquire)) return;
    if (app_registry_screen_is_on()) return;             // 亮着不睡
    if (!app_registry_screen_off_for(300)) return;       // 熄屏满 5 分钟
    // 前台可能正在听书/电台/小智:屏幕熄了但音频还在跑,睡下去等于把人家的
    // 播放直接掐断。background_idle 就是"熄屏且没有流媒体在前台"。
    if (!app_registry_background_idle()) return;
    if (offline_voice_busy()) return;                    // 提醒正在播报
    if (pomodoro_is_active()) return;                    // 番茄钟在计时,睡下去就没了
    const bool need_timer = settings_get_school_alarm();
    if (!deep_sleep_allowed(need_timer)) return;
    if (esp_timer_get_time() < kFirstEntryUptimeUs &&
        (!state_valid() || s_state.timer_wake_count == 0)) {
        return;                                          // 上电 3 分钟内不睡
    }
    // 寒暑假关闭上学提醒时,没有需要定时自动唤醒的业务(吃饭只靠按键唤醒),
    // 直接进入纯 GPIO 深睡(0 次定时唤醒,最省电),不再每 15 分钟冷启动空转。
    if (need_timer) {
        const sleep_plan_t plan = sleep_schedule_plan(static_cast<int64_t>(time(nullptr)),
                                                      time_sync_tz_offset_sec(), 0);
        if (plan.sleep_sec <= 0) return;                     // 已在余量窗口里,醒着等
    }
    s_request.store(true, std::memory_order_release);
}

void deep_sleep_process(void) {
    if (!s_request.exchange(false, std::memory_order_acq_rel)) return;
    const bool need_timer = settings_get_school_alarm();
    if (!deep_sleep_allowed(need_timer)) return;
    // 置标志到现在最多 1 秒,但这 1 秒里完全可能刚开始播报/开始放音频。
    if (!app_registry_background_idle() || offline_voice_busy() ||
        pomodoro_is_active()) {
        return;
    }
    if (!need_timer) {
        power_enter_deep_sleep("idle-no-alarm", false);
    }
    // 置标志到现在最多 1 秒,但计划点可能刚好在这期间滑进余量窗口。
    // 重新算一次:sleep_sec 为 0 就不睡 —— 否则 power_enter_deep_sleep() 会退化成
    // "只挂 GPIO 的关机式深睡",设备再也不自己醒。
    const sleep_plan_t plan = sleep_schedule_plan(static_cast<int64_t>(time(nullptr)),
                                                 time_sync_tz_offset_sec(), 0);
    if (plan.sleep_sec <= 0) return;
    power_enter_deep_sleep("idle", true);
}

void power_enter_deep_sleep(const char *reason, bool timed) {
    if (!state_valid()) state_reset();

    int32_t sleep_sec = 0;
    if (timed) {
        const int64_t now = static_cast<int64_t>(time(nullptr));
        const sleep_plan_t plan = sleep_schedule_plan(now, time_sync_tz_offset_sec(), 0);
        sleep_sec = chunk_toward(now, plan.wake_epoch, SLEEP_SCHEDULE_CHUNK_MAX);
        if (plan.target == SLEEP_TARGET_NONE || sleep_sec <= 0) {
            // 没有可睡的计划点:退化成只挂 GPIO 的关机式深睡(不会自己醒)。
            // 宁可不动,也不要睡到天荒地老。
            ESP_LOGW(kTag, "%s: no plan point, falling back to GPIO-only", reason);
            timed = false;
        } else {
            s_state.target_epoch = plan.wake_epoch;
            s_state.target_type = static_cast<uint8_t>(plan.target);
        }
    }
    if (!timed) {
        s_state.target_epoch = 0;
        s_state.target_type = SLEEP_TARGET_NONE;
        s_state.timer_wake_count = 0;   // 用户主动关机,分段列车结束
        s_state.worst_drift_sec = 0;
        sleep_sec = 0;
    }
    enter_sleep(reason, sleep_sec, timed);
}

bool power_continue_deep_sleep(void) {
    // 这里的每个 return false 都会让调用方"正常启动到桌面",是"关机后自己亮了"
    // 的最后一道出口。以前四条全是静默的,真机上只能靠猜 —— 全部带上原因。
    if (!state_valid()) {
        ESP_LOGE(kTag, "continue sleep: state invalid (magic/version mismatch)");
        return false;
    }
    // 用户主动关掉的机器:续睡也只能是关机式(只挂 GPIO),绝不重新武装定时器。
    if (s_state.user_off) enter_sleep("chunk-off", 0, false);

    const int64_t now = static_cast<int64_t>(time(nullptr));

    // ① 还朝着已存的业务目标:直接算到 target,最后一段会短于上限、精确落点。
    int32_t sleep_sec = 0;
    if (s_state.target_type != SLEEP_TARGET_NONE) {
        sleep_sec = chunk_toward(now, s_state.target_epoch, SLEEP_SCHEDULE_CHUNK_MAX);
    }
    // ② 目标已经过了(或本来就没有):重新排程。非上学目标到点只静默记账,
    //    不亮屏、不进 UI(ADR-008),这里顺手换到下一个计划点。
    if (sleep_sec <= 0) {
        const sleep_plan_t plan = sleep_schedule_plan(now, time_sync_tz_offset_sec(), 0);
        if (plan.target == SLEEP_TARGET_NONE) {
            ESP_LOGW(kTag, "continue sleep: no plan point left; booting normally");
            return false;
        }
        s_state.target_epoch = plan.wake_epoch;
        s_state.target_type = static_cast<uint8_t>(plan.target);
        sleep_sec = chunk_toward(now, plan.wake_epoch, SLEEP_SCHEDULE_CHUNK_MAX);
        if (sleep_sec <= 0) {
            ESP_LOGW(kTag, "continue sleep: chunk_toward=%d s; booting normally",
                     (int)sleep_sec);
            return false;
        }
    }
    enter_sleep("chunk", sleep_sec, true);
}

void deep_sleep_log_state(void) {
    ESP_LOGI(kTag, "last wake: cause=%u reset=%u user_off=%u selftest=%u chunk=%lld target=%lld type=%u",
             (unsigned)s_state.last_cause, (unsigned)s_state.last_reset,
             (unsigned)s_state.user_off, (unsigned)s_state.selftest,
             (long long)s_state.chunk_wake_epoch,
             (long long)s_state.target_epoch, (unsigned)s_state.target_type);
    ESP_LOGI(kTag, "enabled=%d usb=%d clock=%d state=%d streak=%u wakes=%u worst_drift=%ld",
             timed_sleep_enabled() ? 1 : 0, usb_host_attached() ? 1 : 0,
             home_clock_valid() ? 1 : 0, state_valid() ? 1 : 0,
             static_cast<unsigned>(s_state.fail_streak),
             static_cast<unsigned>(s_state.timer_wake_count),
             static_cast<long>(s_state.worst_drift_sec));
    deep_audit_ring_t ring;
    load_ring(&ring);
    const unsigned n = deep_audit_count(&ring);
    ESP_LOGI(kTag, "audit ring: %u record(s)", n);
    for (unsigned i = 0; i < n; ++i) {
        const deep_audit_record_t *rec = deep_audit_newest(&ring, i);
        char line[80];
        deep_audit_format(rec, line, sizeof(line));
        ESP_LOGI(kTag, "  [%u] %s", i, line);
    }
    if (timed_sleep_enabled()) {
        const sleep_plan_t plan = sleep_schedule_plan(static_cast<int64_t>(time(nullptr)),
                                                     time_sync_tz_offset_sec(), 0);
        ESP_LOGI(kTag, "next plan: target=%d wake=%lld sleep=%d s",
                 static_cast<int>(plan.target), static_cast<long long>(plan.wake_epoch),
                 static_cast<int>(plan.sleep_sec));
    }
    // 诊断(临时): 上学提醒 tick 的 RTC 快照 —— 暗屏待机/light sleep 后
    // tick_count 有没有继续涨、last_tod 停在哪一秒。
    school_alarm_diag_t sd;
    school_alarm_diag_get(&sd);
    ESP_LOGI(kTag, "school diag: tick=%u last_tod=%d next=%d active=%u screen=%u up=%u end=%u/%u",
             static_cast<unsigned>(sd.tick_count), static_cast<int>(sd.last_tod),
             static_cast<int>(sd.next_due), static_cast<unsigned>(sd.active),
             static_cast<unsigned>(sd.screen_on), static_cast<unsigned>(sd.last_uptime_s),
             static_cast<unsigned>(sd.end_count), static_cast<unsigned>(sd.last_end_reason));
}

void deep_sleep_timed_selftest(uint32_t seconds) {
    // 只验"能不能真的睡着、到点能不能自己醒、RTC 漂多少"。不碰计划点,
    // 醒来自动回到正常启动(串口看 cause=TIMER 与 drift)。
    if (!state_valid()) state_reset();
    s_state.target_type = SLEEP_TARGET_NONE;
    s_state.target_epoch = 0;
    s_state.user_off = 0;
    // 自检标志:醒来后 deep_sleep_boot() 要据此直接回桌面,而不是把
    // target_type=NONE 当成"无计划点"再睡到下一个正式计划点。
    s_state.selftest = 1;
    ESP_LOGW(kTag, "timed self-test: sleeping %u s", (unsigned)seconds);
    enter_sleep("timed-test", static_cast<int32_t>(seconds), true);
}

void deep_sleep_port_selftest(void) {
    // 第 2 步验收:依次调 6 个端口 → 记位图 → 重启。
    // 不走真实深睡,但走完全相同的冷启动路径(power_boot_check 读位图),
    // 所以既能验证端口,又能验证"睡下去 → 起来 → 黑匣子还在"。
    ESP_LOGW(kTag, "port self-test: running the 6 deep-sleep ports");
    if (!state_valid()) state_reset();
    // 与真实入睡一致:先把网络停掉,别让 lwIP 在关断序列里继续发包。
    esp_wifi_stop();
    // 与真实入睡保持一致:面板 DISPOFF/SLPIN 是 SPI 事务,不能和 LVGL 的
    // DMA 刷屏撞车。
    if (bsp_lvgl_ready()) bsp_lvgl_lock(1000);
    uint8_t bitmap = 0;
    if (bsp_battery_sleep() != ESP_OK) bitmap |= 1u << 0;
    if (bsp_audio_sleep() != ESP_OK) bitmap |= 1u << 1;
    if (bsp_audio_prepare_deep_sleep() != ESP_OK) bitmap |= 1u << 2;
    if (bsp_i2c_prepare_deep_sleep() != ESP_OK) bitmap |= 1u << 3;
    if (bsp_display_prepare_deep_sleep() != ESP_OK) bitmap |= 1u << 4;
    int level = 1;
    if (bsp_button_prepare_deep_sleep(&level) != ESP_OK) bitmap |= 1u << 5;
    // level == 0 不算失败:DOWN/OK 按下时数字电平同样是 0(见 enter_sleep 的注释)。
    ESP_LOGW(kTag, "port self-test: wake pin level=%d", level);
    s_state.fail_bitmap = bitmap;
    // 只在成功时自写一条:失败的那条由 deep_sleep_boot() 消费位图时写,
    // 两边都写会变成"一次自检两条记录",还把正常测试算进 fail_streak。
    if (bitmap == 0) {
        queue_record(DEEP_WAKE_RESTART, 0, static_cast<int64_t>(time(nullptr)), 0, 0);
        deep_sleep_flush_audit();
    }
    ESP_LOGW(kTag, "port self-test done, bitmap=0x%02x -> restart", bitmap);
    esp_restart();
}

void deep_sleep_clear_faults(void) {
    if (state_valid()) {
        s_state.fail_streak = 0;
        s_state.fail_bitmap = 0;
        s_state.timer_wake_count = 0;
        s_state.worst_drift_sec = 0;
        s_state.selftest = 0;
    }
    deep_audit_ring_t ring;
    deep_audit_init(&ring);
    save_ring(&ring);
    s_pending_count = 0;
    ESP_LOGW(kTag, "deep sleep faults cleared");
}
