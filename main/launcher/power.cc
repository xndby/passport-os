#include "launcher/power.h"

#include "launcher/app_registry.h"
#include "launcher/battery_guard.h"
#include "launcher/deep_sleep.h"
#include "launcher/settings.h"
#include "launcher/system_overlay.h"
#include "apps/home/home_clock.h"
#include "apps/reminders/reminder_service.h"
#include "ui_sfx.h"
#include "bsp_audio.h"
#include "bsp_battery.h"
#include "bsp_display.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <algorithm>

namespace {

constexpr char kTag[] = "power";
constexpr gpio_num_t kWakePin = GPIO_NUM_0;  // shared button ADC node
bool s_hold_hint;

void wake_pin_input() {
    const gpio_config_t pin = {
        .pin_bit_mask = 1ULL << kWakePin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,  // external 10k pull-up
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pin);
}

void show_notice(const char *text, uint32_t ms) {
    if (bsp_lvgl_lock(500)) {
        app_registry_wake_for_notice();
        bsp_lvgl_unlock();
    }
    system_overlay_show(text, ms);
}

// 短按 UP = "碰了一下"：点亮屏幕给一句怎么开机的提示，然后自己熄掉回睡。
// 这条路径上 BSP 全部没初始化（正常开机要等 app_main 后面的 bsp_display_init），
// 所以得把显示和 LVGL 临时拉起来，代价约 90 KB 堆 + 300 ms。只有误触才会走到
// 这里，一次几秒的背光，比"按了完全没反应"清楚得多。
// 熄屏不在这里做：紧接着的 power_enter_deep_sleep() 会走 bsp_display_prepare_deep_sleep()。
void show_power_on_hint(void) {
    if (bsp_display_init() != ESP_OK) {
        ESP_LOGW(kTag, "power-on hint skipped: display init failed");
        return;
    }
    if (!bsp_lvgl_init()) {
        ESP_LOGW(kTag, "power-on hint skipped: lvgl init failed");
        return;
    }
    bsp_display_backlight(60);
    system_overlay_show("按住上键 1 秒开机", 900);
    // 让 LVGL 任务把这帧刷进 GRAM，再回睡。
    vTaskDelay(pdMS_TO_TICKS(900));
}

}  // namespace

void power_boot_check(void) {
    // 无论这次是深睡唤醒、浅睡唤醒还是正常上电,先把上一次留下的 pad hold 清掉。
    // bsp_display_prepare_deep_sleep() 给 LCD 五脚 gpio_hold_en 过,并调了
    // gpio_deep_sleep_hold_en();bsp_display_init() 也会逐个 gpio_hold_dis,这里
    // 只是兜底 —— 漏一次就是"屏幕黑着但 CPU 在跑"。正常上电时调用无害。
    gpio_deep_sleep_hold_dis();

    // 第一件事不是看唤醒原因,是让深睡层消费上一次留下的失败位图与漂移。
    // esp_restart() 是软件复位,esp_sleep_get_wakeup_cause() 返回 UNDEFINED
    // 而不是 TIMER/GPIO —— 只按 TIMER/GPIO 分流的话,错误记录永远不会被读到。
    const deep_boot_t boot = deep_sleep_boot();

    if (boot == DEEP_BOOT_CONTINUE) {
        // 定时器把我叫醒,但还没到计划点:什么都别初始化,直接接着睡。
        // 这条路径上 BSP 全部未初始化,6 个端口会退化成"只做引脚安全处理",
        // 单次醒来-入睡只要几十毫秒,比分段睡眠的收益更划算。
        if (power_continue_deep_sleep()) return;   // 成功时不返回
        ESP_LOGW(kTag, "cannot continue sleeping; booting normally");
    }

    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_GPIO) return;

    // 按键脚本身没有被 gpio_hold_en 过,这里再单独清一次是为了"从任何残留状态
    // 恢复成普通输入"。上一版把"按住 UP 2 s 仍被判松手"归因于全局 hold 冻住了
    // GPIO0,那是错的(评审 2026-12-08 P1-2):hold 只作用于 gpio_hold_en 过的脚,
    // 作用于 pad 的输出/配置,不影响输入读数。真正的原因见下面的判定规则。
    gpio_hold_dis(kWakePin);
    wake_pin_input();

    // 判定规则:连续按住 500 ms 就开机,只有连续读到 60 ms 高才认定"真的松手"。
    // 旧写法是"800 ms 窗口里任何一次读到高就回睡",两个毛病:
    //   ① boot 本身已经吃掉 0.3-1.0 s,再等 800 ms,用户得按住 2 s 以上;
    //   ② 按住时的接触抖动只要抖出一次高电平就当场回睡 —— 越按越像没按。
    // 循环正常跑完(中途没有连续 3 次高电平)就按"仍然按着"处理,这样单次抖动
    // 不再一票否决;上一版要求 low_run 连续 20 次,抖一下就永远凑不满。
    const int64_t wake_us = esp_timer_get_time();
    int high_run = 0;
    bool released = false;
    for (int i = 0; i < 25; ++i) {          // 最多 500 ms
        if (gpio_get_level(kWakePin)) {
            if (++high_run >= 3) {          // 连续 60 ms 高 = 真的松手了
                released = true;
                break;
            }
        } else {
            high_run = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (released) {
        // 误触(兜里碰一下):先点亮屏幕告诉用户怎么开机,再回睡。
        ESP_LOGI(kTag, "Wake key released early (held %lld ms); showing hint",
                 (long long)((esp_timer_get_time() - wake_us) / 1000));
        show_power_on_hint();
        // 回睡并**沿用上一次的意图** —— 上次是定时深睡就保留 06:30 的 RTC
        // 定时器;上次是用户主动关机就仍然只挂 GPIO,不能偷偷把机器叫醒。
        power_enter_deep_sleep("bump", deep_sleep_keep_timer_on_bump());
    }
    ESP_LOGI(kTag, "Powered on by UP key (confirmed in %lld ms)",
             (long long)((esp_timer_get_time() - wake_us) / 1000));
}

namespace {

// 关机时的产品规则:
// - 低电量自动关机(allow_school_alarm=false):绝不挂定时唤醒,保护电芯不过放。
// - 长按 OK 关机 / 睡眠定时关机(allow_school_alarm=true):只要设置里开启了上学
//   提醒且当前时钟可信,仍保留工作日 06:30 的 RTC 定时唤醒;寒暑假关闭上学提醒
//   或时钟不可信时,退化为纯 GPIO 深睡。
[[noreturn]] void power_off_impl(const char *message, bool allow_school_alarm) {
    ESP_LOGW(kTag, "Power off: %s (keep_alarm=%d)", message ? message : "(silent)",
             allow_school_alarm ? 1 : 0);
    bsp_audio_set_master_volume(0);
    // Alarms ignore master volume; stop any ringing before shutting down.
    reminders::dismiss_for_navigation();
    ui_sfx_cancel_alarm();
    if (message) {
        show_notice(message, 0);
        vTaskDelay(pdMS_TO_TICKS(1800));
    }
    const bool keep_timer = allow_school_alarm &&
                            settings_get_school_alarm() &&
                            home_clock_valid();
    // 之后的关断序列(电量计 / ES8311 / I2S / I2C / 面板 / 按键)全部由
    // power_enter_deep_sleep() 按固定顺序执行,不再在这里各做一半。
    power_enter_deep_sleep(message ? message : "power off", keep_timer);
}

}  // namespace

void power_off(const char *message) {
    power_off_impl(message, true);
}

bool power_battery_tick(void) {
    static battery_guard_t guard;
    const int soc = bsp_battery_soc();
    switch (battery_guard_step(&guard, soc, bsp_battery_mv())) {
        case BATTERY_WARN:
        case BATTERY_CRITICAL: {
            const bool critical = soc <= BATTERY_CRITICAL_SOC;
            ESP_LOGW(kTag, "Low battery: %d%%", soc);
            // Session-only dimming; the saved brightness returns after a charge and reboot.
            bsp_display_set_master_brightness(battery_brightness(soc, bsp_display_get_master_brightness()));
            // Silent by user request (2026-11-21): on-screen notice and dimming only, no beep.
            show_notice(critical ? "电量低于 5%\n即将自动关机，请立即充电"
                                 : "电量低于 10%\n已调暗屏幕，请尽快充电", 4000);
            return false;
        }
        case BATTERY_SHUTDOWN:
            ESP_LOGW(kTag, "Battery empty: %d%% %dmV", soc, bsp_battery_mv());
            return true;
        default:
            return false;
    }
}

void power_hold(uint8_t stage) {
    switch (stage) {
        case 0:
            if (s_hold_hint) system_overlay_hide();
            s_hold_hint = false;
            break;
        case 1:
            s_hold_hint = true;
            show_notice("继续按住关机\n松开取消", 0);
            break;
        case 2: {
            const bool keep = settings_get_school_alarm() && home_clock_valid();
            power_off_impl(keep ? "已关机，6:30 自动提醒\n按住上键 1 秒开机"
                                : "已关机\n按住上键 1 秒开机",
                           true);
        }
        case 4:
            // 定时关机(电台/有声书):调用方已经显示过自己的提示,这里不再提示。
            power_off_impl(nullptr, true);
        default:
            // 电量耗尽自动关机:禁止挂 06:30 定时唤醒,防止过放伤电池。
            power_off_impl("电量耗尽，已关机\n充电后按住上键开机", false);
    }
}
