#include "launcher/power.h"

#include "launcher/app_registry.h"
#include "launcher/battery_guard.h"
#include "launcher/deep_sleep.h"
#include "launcher/system_overlay.h"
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

}  // namespace

void power_boot_check(void) {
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

    // 上一次深睡在 bsp_display_prepare_deep_sleep() 里调过
    // gpio_deep_sleep_hold_en(),这是**全局**开关:按键脚 GPIO0 也被一起冻在
    // 深睡那一刻的电平上。真机 2026-12-08 按住 UP 整整 2 s 仍被判"已松开"→
    // 回睡,根因就是这条。先解除全局 hold,再把唤醒脚恢复成普通输入。
    // LCD 引脚在 prepare 里已经写过安全电平(背光 LEDC 已 stop、duty=0),
    // 解除 hold 不会让它们浮空点亮。
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(kWakePin);
    wake_pin_input();

    // 判定规则:连续按住 400 ms 就开机,连续读到 60 ms 高才认定"真的松手"。
    // 旧写法是"800 ms 窗口里任何一次读到高就回睡",两个毛病:
    //   ① boot 本身已经吃掉 0.3-1.0 s,再等 800 ms,用户得按住 2 s 以上;
    //   ② 按住时的接触抖动只要抖出一次高电平就当场回睡 —— 越按越像没按。
    // 400 ms 是防"兜里误触"的下限(boot 时间本身也算在按住时长里),再短就会
    // 随手碰一下就开机。
    const int64_t wake_us = esp_timer_get_time();
    int low_run = 0;
    int high_run = 0;
    bool stay_awake = false;
    for (int i = 0; i < 20; ++i) {          // 最多 400 ms
        if (gpio_get_level(kWakePin)) {
            ++high_run;
            low_run = 0;
        } else {
            ++low_run;
            high_run = 0;
        }
        if (high_run >= 3) break;           // 连续 60 ms 高 = 真的松手了
        if (low_run >= 20) { stay_awake = true; break; }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!stay_awake) {
        // 误触(兜里碰一下):立刻回睡,并**沿用上一次的意图** ——
        // 上次是定时深睡就保留 06:30 的 RTC 定时器;上次是用户主动关机就
        // 仍然只挂 GPIO,不能偷偷把机器叫醒。
        ESP_LOGI(kTag, "Wake key released early (held %lld ms); back to sleep",
                 (long long)((esp_timer_get_time() - wake_us) / 1000));
        power_enter_deep_sleep("bump", deep_sleep_keep_timer_on_bump());
    }
    ESP_LOGI(kTag, "Powered on by UP key (confirmed in %lld ms)",
             (long long)((esp_timer_get_time() - wake_us) / 1000));
    // 用户此刻多半还压着 UP(习惯按到屏幕亮)。按键驱动初始化后会把这段残留
    // 按压判成"UP 长按",而首页的 UP 长按是上传/配网 —— 开机直接跳配网页。
    // 先登记一次"吞掉",松手了也无副作用(那一次长按根本不会来)。
    if (gpio_get_level(kWakePin) == 0) app_registry_swallow_next_up_long();
}

void power_off(const char *message) {
    ESP_LOGW(kTag, "Power off: %s", message ? message : "(silent)");
    bsp_audio_set_master_volume(0);
    // Alarms ignore master volume; stop any ringing before shutting down.
    reminders::dismiss_for_navigation();
    ui_sfx_cancel_alarm();
    if (message) {
        show_notice(message, 0);
        vTaskDelay(pdMS_TO_TICKS(1800));
    }
    // 之后的关断序列(电量计 / ES8311 / I2S / I2C / 面板 / 按键)全部由
    // power_enter_deep_sleep() 按固定顺序执行,不再在这里各做一半。
    power_enter_deep_sleep(message ? message : "power off", false);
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
        case 2:
            power_off("已关机\n按住上键 1 秒开机");
        case 4:
            // 定时关机(电台/有声书):调用方已经显示过自己的提示,这里不再提示。
            power_off(nullptr);
        default:
            power_off("电量耗尽，已关机\n充电后按住上键开机");
    }
}
