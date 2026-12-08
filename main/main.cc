#include "launcher/launcher.h"
#include "launcher/timer_resume.h"
#include "launcher/app_registry.h"
#include "apps/school_alarm/school_alarm.h"
#include "apps/voice/time_sync.h"
#include "apps/home/home_clock.h"
#include "launcher/deep_sleep.h"
#include "launcher/time_guard.h"
#include "launcher/sleep_schedule.h"
#include "offline_voice/offline_voice.h"
#include "offline_voice/voice_clips.h"
#include "launcher/ok_gesture.h"
#include "boot_chime.h"
#include "ui_sfx.h"
#include "boot_splash.h"
#include "launcher/settings.h"
#include "launcher/wifi_setup.h"
#include "launcher/power.h"
#include "apps/home/home_profile.h"
#include "wifi_manager.h"
#include "ssid_manager.h"
#include "bsp_battery.h"
#include "esp_pm.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_pins.h"
#include "driver/gpio.h"
#include "bsp_i2c.h"
#include "ui/ui_capture.h"
#include "apps/pomodoro/app_pomodoro.h"
#include "apps/reminders/reminder_service.h"
#include "device_control.h"
#include "apps/lists/list_service.h"
#include "esp_log.h"
#include "passport_muse.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "bsp_memory.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include <time.h>

#if !defined(CONFIG_PM_ENABLE) || !defined(CONFIG_FREERTOS_USE_TICKLESS_IDLE)
#error "Passport OS requires PM and tickless idle; regenerate sdkconfig from sdkconfig.defaults before building."
#endif

static const char *TAG = "main";

struct KeyMessage {
    uint8_t button;
    app_btn_event_t event;
    uint16_t mv;
};

static constexpr uint8_t kSerialCommand = 0xff;
// Power requests run on the input task: its stack fits LVGL and Wi-Fi teardown.
static constexpr uint8_t kPowerCommand = 0xfe;
static void handle_serial_command(int c);
static void dispatch_input_message(const KeyMessage &msg) {
    if (msg.button == kSerialCommand) handle_serial_command(msg.mv);
    else if (msg.button == kPowerCommand) power_hold(static_cast<uint8_t>(msg.mv));
    else {
        // 2026-12-07 定制:去掉了"任意按键在离线时触发 ScanNow"的旧逻辑 ——
        // 它会让每次按键都做一次全频段扫描,和"平时断网省电"的目标冲突。
        // 需要联网的场景(小智/听书/唤醒补对时)由各自入口显式 StartStation。
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    }
}

static QueueHandle_t s_key_queue = nullptr;
// These tasks live for the entire boot. Static storage keeps their stacks out
// of holes left by the first Home/setup screen: late heap allocation pinned
// those holes and prevented Xiaozhi from obtaining a contiguous decoder block.
// ESP-IDF task stack sizes are in bytes. The serial reader only queues bytes;
// all app entry, capture and diagnostics execute on the existing input stack.
alignas(16) static StackType_t s_button_stack[2048 / sizeof(StackType_t)];
// 2026-11-24: high-water mark was only 864 B free of 8192 (app start/stop,
// MCP device tools and reminders all run here). +1 KB keeps a real margin.
alignas(16) static StackType_t s_input_stack[9216 / sizeof(StackType_t)];
alignas(16) static StackType_t s_serial_stack[2048 / sizeof(StackType_t)];
alignas(16) static StackType_t s_monitor_stack[2560 / sizeof(StackType_t)];
static StaticTask_t s_system_tasks[4];
static StaticQueue_t s_key_queue_control;
static uint8_t s_key_queue_storage[16 * sizeof(KeyMessage)];

// 2026-09-13 修复(D5):原来 11 处 xQueueSend 全都不看返回值。队列满时
// (消费端 input_task 卡在 LVGL 锁或应用切换上)按键被静默丢弃,表现为
// "按了没反应"却查不到任何线索。集中到这一个函数:失败时限频告警,
// 一眼能看出是按键侧丢还是消费端卡住。
static void key_post(const KeyMessage &msg) {
    if (xQueueSend(s_key_queue, &msg, 0) == pdTRUE) return;
    static TickType_t s_last_warn = 0;
    const TickType_t now = xTaskGetTickCount();
    if (now - s_last_warn >= pdMS_TO_TICKS(2000)) {
        s_last_warn = now;
        ESP_LOGW(TAG, "key queue full: dropped btn=%u evt=%u", msg.button, (unsigned)msg.event);
    }
}

// 串口调试命令走同一条队列;这里允许短暂等待,避免手敲命令被瞬间突发挤掉。
static void key_post_wait(const KeyMessage &msg) {
    if (xQueueSend(s_key_queue, &msg, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGW(TAG, "key queue busy: dropped btn=%u evt=%u", msg.button, (unsigned)msg.event);
    }
}

// 由 launcher/power.h 声明。定时器任务(电台/有声书,2 KB 栈)用它把关机交给
// 本任务执行:关断序列要跑 Wi-Fi 关闭 + 6 个 BSP 端口,小栈上会溢出。
extern "C" bool power_request_off(uint8_t stage) {
    if (!s_key_queue) return false;
    const KeyMessage msg = { kPowerCommand, BTN_EVT_CLICK, stage };
    return xQueueSend(s_key_queue, &msg, pdMS_TO_TICKS(200)) == pdTRUE;
}

static int button_from_mv(int millivolts) {
    static constexpr uint16_t ranges[BSP_BTN_COUNT][2] = BSP_BTN_MV_TABLE;
    for (int button = 0; button < BSP_BTN_COUNT; ++button) {
        if (millivolts >= ranges[button][0] && millivolts < ranges[button][1]) return button;
    }
    return -1;
}

static void button_task(void *arg) {
    (void)arg;
    int candidate = -1;
    int stable = -1;
    uint8_t samples = 0;
    TickType_t pressed_at = 0;
    bool long_sent = false;
    uint8_t power_stage = 0;
    uint16_t last_mv = 0;
    OkGesture ok_gesture;
    const auto emit = [](uint8_t button, app_btn_event_t event, uint16_t mv) {
        key_post({button, event, mv});
    };
    const auto gesture_post = [&](const KeyMessage &msg) {
        ok_gesture.event(msg.button, msg.event, msg.mv, esp_timer_get_time(),
                         app_registry_get_active(), emit);
    };

    // A key still held from the power-on gesture is not input.
    for (int i = 0; i < 250 && bsp_button_read_mv() < 2500; ++i) vTaskDelay(pdMS_TO_TICKS(20));

    while (true) {
        int mv = bsp_button_read_mv();
        const int current = button_from_mv(mv);
        if (current >= 0) {
            last_mv = static_cast<uint16_t>(mv);
        }

        if (current == candidate) {
            if (samples < 3) ++samples;
        } else {
            candidate = current;
            samples = 1;
        }

        if (samples >= 3 && candidate != stable) {
            const int previous = stable;
            stable = candidate;
            ESP_LOGI(TAG, "Key Transition: stable=%d (prev=%d), mv=%u", stable, previous, last_mv);
            if (stable >= 0) {
                // 按下瞬间 (PRESS)
                pressed_at = xTaskGetTickCount();
                long_sent = false;
                KeyMessage msg = {
                    .button = static_cast<uint8_t>(stable),
                    .event = BTN_EVT_PRESS,
                    .mv = last_mv
                };
                gesture_post(msg);
            } else if (previous >= 0) {
                // 松开瞬间
                if (!long_sent) {
                    KeyMessage msg_click = {
                        .button = static_cast<uint8_t>(previous),
                        .event = BTN_EVT_CLICK,
                        .mv = last_mv
                    };
                    gesture_post(msg_click);
                } else {
                    KeyMessage msg_up = {
                        .button = static_cast<uint8_t>(previous),
                        .event = BTN_EVT_LONG_UP,
                        .mv = last_mv
                    };
                    gesture_post(msg_up);
                }
                KeyMessage msg_rel = {
                    .button = static_cast<uint8_t>(previous),
                    .event = BTN_EVT_RELEASE,
                    .mv = last_mv
                };
                gesture_post(msg_rel);
                if (power_stage) key_post({kPowerCommand, BTN_EVT_CLICK, 0});
            }
            power_stage = 0;
        }

        // Hold OK: 2 s shows "keep holding", 5 s powers off. The 0.8 s long
        // press has already gone back one level by then, which is harmless.
        if (stable == BSP_BTN_OK && power_stage < 2) {
            const TickType_t held = xTaskGetTickCount() - pressed_at;
            const uint8_t stage = held >= pdMS_TO_TICKS(5000) ? 2 : held >= pdMS_TO_TICKS(2000) ? 1 : 0;
            if (stage > power_stage) {
                power_stage = stage;
                key_post({kPowerCommand, BTN_EVT_CLICK, stage});
            }
        }

        // 长按判定 (800ms)
        if (stable >= 0 && !long_sent &&
            (xTaskGetTickCount() - pressed_at >= pdMS_TO_TICKS(800))) {
            KeyMessage msg_long = {
                .button = static_cast<uint8_t>(stable),
                .event = BTN_EVT_LONG,
                .mv = last_mv
            };
            gesture_post(msg_long);
            long_sent = true;
        }

        ok_gesture.poll(esp_timer_get_time(), app_registry_get_active(), emit);

        // Keep short taps detectable while the panel is off: three 50 ms
        // samples would otherwise miss a normal 80-100 ms waking press.
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void input_task(void *arg) {
    (void)arg;
    KeyMessage msg;
    while (true) {
        // Keys and serial commands arrive through the queue and wake this task at
        // once. The timeout only paces the polls below: use 20 ms while Xiaozhi or
        // a voice/cooperative switch is active so MCP handovers do not wait on a
        // 100 ms tick, 100 ms for normal foreground, and 500 ms while asleep/idle.
        const bool fast = app_registry_switch_pending() || device_control::pending() ||
                          (app_registry_get_active() == APP_ID_XIAOZHI && !app_registry_background_idle());
        const bool prompt = fast || !app_registry_background_idle() || reminders::alarm_active();
        if (xQueueReceive(s_key_queue, &msg, pdMS_TO_TICKS(fast ? 20 : prompt ? 100 : 500)) == pdTRUE) {
            dispatch_input_message(msg);
        }
        device_control::poll();
        // 入睡必须在本任务(9 KB 栈)上执行:sys_mon 只置标志。
        deep_sleep_process();
        app_registry_process_pending_switch();
        reminders::poll();
        settings_tick();
    }
}

static void system_monitor_task(void *arg) {
    (void)arg;
    unsigned battery_tick = 0;
    bool scan_idle_applied = false;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        bsp_memory_sample();
        if (++battery_tick >= 10) {
            battery_tick = 0;
            bsp_battery_poll();
            if (power_battery_tick()) key_post_wait({kPowerCommand, BTN_EVT_CLICK, 3});
        }
        wifi_setup_tick();

        const bool scan_idle = app_registry_background_idle();
        if (scan_idle != scan_idle_applied) {
            scan_idle_applied = scan_idle;
            WifiManager::GetInstance().SetScanIdle(scan_idle);
        }

        app_registry_tick();
        pomodoro_service_tick();
        // 只做纯算术判定并置请求标志;真正入睡由 input 任务执行。
        deep_sleep_request();
        // 唤醒时时钟还不可信(RTC 掉过电)→ 对时完成后补一次上学提醒判定。
        if (school_alarm_pending_enter() &&
            app_registry_get_active() != APP_ID_SCHOOL_ALARM) {
            // 判定可能刚好落在"唤醒后又放着不管"的暗屏期间,先把面板点亮再切。
            if (bsp_lvgl_lock(200)) {
                app_registry_wake_for_notice();
                bsp_lvgl_unlock();
            }
            // 这里只登记目标。sys_mon 的栈只有 2.5 KB,而 switch_to() 要 stop 旧
            // App、可能 clean_launch 软重启、再建整棵 LVGL 树 —— 在这么小的栈上
            // 跑会溢出。真正的切换交给 input 任务(9 KB)在下一轮执行。
            app_registry_request_switch(APP_ID_SCHOOL_ALARM);
        }
        if (app_registry_get_active() == APP_ID_LAUNCHER && app_registry_screen_is_on()) {
            bsp_lvgl_lock(-1);
            if (app_registry_screen_is_on()) launcher_ui_update_status();
            bsp_lvgl_unlock();
        }
    }
}

static void handle_serial_command(int c) {
    if (c == 'R') { app_registry_switch_to(APP_ID_REMINDERS); return; }
    if (c == 'N') { app_registry_switch_to(APP_ID_NETEASE); return; }
    // 上学提醒没有启动器卡片(B4),验收/排障需要一条直达入口。
    if (c == 'S') { app_registry_switch_to(APP_ID_SCHOOL_ALARM); return; }
    // 吃饭计时:卡片在启动器里要按好几下才能选中,验收直接给一条直达入口。
    // 进去是待命页,再发一次 'o'(确定)才开始计时。
    if (c == 'e') { app_registry_switch_to(APP_ID_MEAL); return; }
    // 离线语音自检:不依赖 6:30-7:15 窗口,直接播"现在是七点十五分",
    // 用来确认 voice 分区可映射、ADPCM 解码与喇叭通路正常。
    if (c == 'V') {
        static const voice_clip_t kDemo[] = {
            VOICE_CLIP_NOW, VOICE_CLIP_D7, VOICE_CLIP_DIAN,
            VOICE_CLIP_D1, VOICE_CLIP_D5, VOICE_CLIP_FEN,
        };
        const bool ok = offline_voice_say(kDemo, sizeof(kDemo) / sizeof(kDemo[0]));
        ESP_LOGI(TAG, "[SerialCmd] offline voice demo: %s (bank available=%d)",
                 ok ? "queued" : "skipped", (int)offline_voice_available());
        return;
    }
    // Diagnostic equivalent of the resolved physical double-click. It uses
    // the same wake/lifecycle/one-shot conversation path, not a direct mic call.
    // 诊断:把系统时钟拨到一个固定的工作日早晨。上学提醒只能用真机在
    // 6:30-7:15 验收,不可能每天守着——拨好时间再等它自己息屏,然后按
    // 一次 UP 就等于"早上按键唤醒",整场会照排程跑。
    //   'C' = 周二 06:29(息屏后唤醒落在 06:30,进窗口即第一次提醒)
    //   'c' = 周二 07:10(唤醒落在 07:11,循环段 + 07:15 收尾闪烁)
    // 'E' = 同一天 17:50(晚饭窗口内),用来验收"在窗口里按键唤醒自动进入吃饭计时"。
    if (c == 'E') {
        time_sync_set_epoch(1796723400LL);  // 2026-12-08 17:50:00 +08
        ESP_LOGI(TAG, "[SerialCmd] clock forced to 2026-12-08 17:50 +08 (settimeofday=%s)",
                 time(nullptr) > 1700000000LL ? "ok" : "failed");
        return;
    }
    if (c == 'C' || c == 'c') {
        const int64_t epoch = (c == 'C') ? 1796682540LL : 1796685000LL;
        time_sync_set_epoch(epoch);
        ESP_LOGI(TAG, "[SerialCmd] clock forced to 2026-12-08 %s +08 (epoch=%lld, settimeofday=%s)",
                 c == 'C' ? "06:29:00" : "07:10:00", (long long)epoch,
                 time(nullptr) > 1700000000LL ? "ok" : "failed");
        return;
    }
    // 诊断:熄屏时不要释放 PM 锁。本机用 USB-Serial/JTAG 当控制台,面板一睡
    // 芯片就进 light sleep,USB 跟着停摆 —— 之后既看不到日志,也无法用串口
    // 模拟"早上按 UP 唤醒"(那一按只在屏幕确实熄灭时才会走唤醒分支)。
    // 打开它才能验收整场提醒,否则每次息屏都要人手按一下真按键。
    if (c == 'Z') {
        static bool hold = false;
        hold = !hold;
        // 先打日志再改状态:关 'Z' 且面板熄着时会当场把 PM 锁还回去,芯片
        // 可能立刻进 light sleep,反过来的顺序就看不到这行确认了。
        ESP_LOGI(TAG, "[SerialCmd] pm hold %s (light sleep %s)",
                 hold ? "on" : "off", hold ? "blocked" : "allowed");
        app_registry_set_pm_hold(hold);
        return;
    }
    // 诊断:打印"下一次该醒的时刻"。执行层还没上线(见 firmware/deep-sleep-design.md),
    // 这条命令让它可以在不真的睡觉的前提下先核对排程。
    // 用 'q'(query)而不是 'L':'L' 已经被下面的"模拟长按 OK"占着,占了就变成
    // 永远执行不到的死分支。
    // 深睡诊断:'i' 打印闸门与审计环,'y' 跑一遍 6 个端口再重启,'Y' 清故障。
    if (c == 'i') { deep_sleep_log_state(); return; }
    if (c == 'y') { deep_sleep_port_selftest(); return; }
    if (c == 'n') { deep_sleep_timed_selftest(5); return; }
    if (c == 'Y') { deep_sleep_clear_faults(); return; }
    if (c == 'q') {
        if (!home_clock_valid()) {
            ESP_LOGW(TAG, "[SerialCmd] sleep plan: clock not calibrated");
        } else {
            const int tz = time_sync_tz_offset_sec();
            const sleep_plan_t plan = sleep_schedule_plan((int64_t)time(nullptr), tz, 0);
            struct tm tmv;
            const time_t wake = (time_t)(plan.wake_epoch + tz);
            gmtime_r(&wake, &tmv);
            ESP_LOGI(TAG, "[SerialCmd] sleep plan: target=%d wake=%02d:%02d sleep=%d s (tz=%+d s)",
                     (int)plan.target, tmv.tm_hour, tmv.tm_min, (int)plan.sleep_sec, tz);
        }
        return;
    }
    if (c == 'x') { app_registry_dispatch_key(BSP_BTN_OK, BTN_EVT_DOUBLE, 600); return; }
    if (c == 'u' || c == 'U' || c == '+') {
        ESP_LOGI(TAG, "[SerialCmd] UP (+) button clicked");
        KeyMessage msg = {.button = BSP_BTN_UP, .event = BTN_EVT_CLICK, .mv = 15};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == 'd' || c == 'D' || c == '-') {
        ESP_LOGI(TAG, "[SerialCmd] DOWN (-) button clicked");
        KeyMessage msg = {.button = BSP_BTN_DOWN, .event = BTN_EVT_CLICK, .mv = 1060};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == 'o' || c == 'O' || c == '\r' || c == '\n') {
        ESP_LOGI(TAG, "[SerialCmd] OK button clicked");
        KeyMessage msg = {.button = BSP_BTN_OK, .event = BTN_EVT_CLICK, .mv = 2070};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == 'l' || c == 'L' || c == 'b' || c == 'B') {
        ESP_LOGI(TAG, "[SerialCmd] LONG OK / Back button triggered");
        KeyMessage msg = {.button = BSP_BTN_OK, .event = BTN_EVT_LONG, .mv = 2070};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == 'k' || c == 'K') {
        // 调试用:长按下键。首页的上传模式(手机配网/传头像)绑在这个手势上,
        // 没有串口映射就无法脱离真机按键验证。
        ESP_LOGI(TAG, "[SerialCmd] LONG DOWN (-) button triggered");
        KeyMessage msg = {.button = BSP_BTN_DOWN, .event = BTN_EVT_LONG, .mv = 1060};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == '[' || c == ']') {
        // Diagnostic PTT pair: same event queue and handler as the physical UP key.
        ESP_LOGI(TAG, "[SerialCmd] UP %s", c == '[' ? "press" : "release");
        KeyMessage msg = {.button = BSP_BTN_UP,
            .event = c == '[' ? BTN_EVT_PRESS : BTN_EVT_RELEASE,
            .mv = static_cast<uint16_t>(c == '[' ? 15 : 2900)};
        app_registry_dispatch_key(msg.button, msg.event, msg.mv);
    } else if (c == 'p' || c == 'P') {
        // 真机 UI 截图：按横带渲染当前活动屏，把 RGB565 像素以十六进制从
        // console 吐出（主机端 _diag/capture_ui.py 收流并还原成 PNG）。
        // 必须持 LVGL 锁调用（lv_obj_redraw 要在 LVGL 上下文里跑），
        // 整个过程 ~1s，期间其它任务的 LVGL 操作会排队。
        ESP_LOGI(TAG, "[SerialCmd] screenshot requested");
        if (bsp_lvgl_lock(pdMS_TO_TICKS(2000))) {
            ui_capture_dump_hex();
            bsp_lvgl_unlock();
        } else {
            ESP_LOGW(TAG, "[SerialCmd] screenshot aborted: LVGL lock busy");
        }
    } else if (c == 'F') {
        if (bsp_lvgl_lock(pdMS_TO_TICKS(2000))) {
            ui_capture_perf_probe();
            bsp_lvgl_unlock();
        }
    } else if (c == 'v') {
        bsp_battery_poll();
        bsp_battery_log_status();
        app_registry_log_display_state();
        ui_sfx_log_diagnostics();
        bsp_memory_dump();
        bsp_memory_dump_recent_failures();
        ESP_LOGI(TAG, "Input stacks: input_free=%u serial_free=%u",
            (unsigned)uxTaskGetStackHighWaterMark(xTaskGetHandle("input_disp")),
            (unsigned)uxTaskGetStackHighWaterMark(xTaskGetHandle("ser_cmd")));
        esp_pm_config_t config{};
        if (esp_pm_get_configuration(&config) == ESP_OK)
            ESP_LOGI(TAG, "Power: min=%d max=%d auto_sleep=%d screen_on=%d free_heap=%u largest=%u minimum=%u heap_ok=%d",
                config.min_freq_mhz, config.max_freq_mhz, config.light_sleep_enable,
                app_registry_screen_is_on(), (unsigned)esp_get_free_heap_size(),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)esp_get_minimum_free_heap_size(),
                heap_caps_check_integrity_all(true));
    } else if (c == 'h') {
        // 诊断版专用:逐块打印内部堆及其所属任务,用于比对应用退出前后的残留。
        bsp_memory_map();
    } else if (c == 'j') {
        app_registry_switch_to(APP_ID_SOUND_JUMP);
    } else if (c == 't') {
        app_registry_switch_to(APP_ID_POMODORO);
    } else if (c == 'm') {
        app_registry_switch_to(APP_ID_MUSE);
    } else if (c == 'M') {
        if (app_registry_get_active() == APP_ID_MUSE) passport_muse_diagnostic_ble_cycle();
    } else if (c == '?') {
        passport_muse_log_diagnostics();
    } else if (c >= '1' && c <= '9') {
        int target_id = c - '0';
        ESP_LOGI(TAG, "[SerialCmd] Direct switch to App ID %d", target_id);
        app_registry_switch_to(static_cast<passport_app_id_t>(target_id));
    }
}

static void serial_cmd_task(void *arg) {
    (void)arg;
    while (true) {
        int c;
        while ((c = fgetc(stdin)) != EOF) {
            if (c <= 0) continue;
            // A single FIFO orders physical keys and diagnostic commands.
            KeyMessage msg = {.button = kSerialCommand, .event = BTN_EVT_CLICK,
                              .mv = static_cast<uint16_t>(c)};
            key_post_wait(msg);
        }
        // The console is non-blocking: every poll is a wake-up. Drain the buffer
        // above, then poll at 4 Hz while the screen is off and nothing streams.
        vTaskDelay(pdMS_TO_TICKS(app_registry_background_idle() ? 250 : 50));
    }
}

extern "C" void app_main(void) {
    power_boot_check();    // 注:上电瞬间的白屏由 bootloader_components/bl_early 在二级 bootloader 里
    bsp_memory_init();
    // 就把 GPIO21 拉低解决(已实测 out=0/oe=1 一路保持到 app_main)。
    // 详见该目录下的注释。
    // 最早时刻把背光脚拉成确定低电平:上电到 LEDC 初始化之间该脚悬空,
    // 背光电路会被"点着",而面板此时是未写入的白屏 —— 这就是开机白闪。
    // (第二级 bootloader 阶段仍无法覆盖,那一小段由硬件上拉/下拉决定。)
    {
        gpio_config_t bl = {
            .pin_bit_mask = 1ULL << BSP_LCD_BL,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_DISABLE,
            .pull_down_en = GPIO_PULLDOWN_ENABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&bl);
        gpio_set_level((gpio_num_t)BSP_LCD_BL, 0);
        // Power off holds this pin low through deep sleep; LEDC needs it back.
        gpio_hold_dis((gpio_num_t)BSP_LCD_BL);
    }

    ESP_LOGI(TAG, "=== FoloToy AI Passport OS Starting ===");
    const esp_pm_config_t pm_config = { .max_freq_mhz = 160, .min_freq_mhz = 40,
                                        .light_sleep_enable = true };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_config));
    ESP_LOGI(TAG, "Power management: DFS 40-160MHz, automatic light sleep enabled");

    // 1. NVS 初始化
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    // 启动期 deep_sleep_boot() 跑在 NVS 之前,只能把审计记录攒在 RAM 里,这里补写。
    deep_sleep_flush_audit();
    reminders::initialize();
    lists::initialize();

    // 头像/名片分区在后台挂载;残留其他固件时在此格式化(十余秒),
    // 不让手机上传请求承担这段耗时。堆此时最完整,SPIFFS 缓冲也放在低地址。
    xTaskCreate([](void *) {
        home_profile_storage_prepare();
        vTaskDelete(nullptr);
    }, "storage_prep", 3584, nullptr, tskIDLE_PRIORITY + 1, nullptr);

    // 2. 硬件总线与外设初始化
    ESP_ERROR_CHECK(bsp_i2c_init());
    ESP_ERROR_CHECK(bsp_display_init());
    if (bsp_lvgl_init() == NULL) {
        ESP_LOGE(TAG, "LVGL initialization failed");
        return;
    }
    settings_bootstrap();
    // 背光不在这里点亮:此时面板 GRAM 尚未写入任何帧,亮背光会闪白屏。
    // 背光由 boot_splash 在首帧渲染完成后渐亮(见 boot_splash.c)。

    bsp_battery_init();
    // 仅初始化 ADC 采样硬件，不启动有死锁风险的 timer 回调
    ESP_ERROR_CHECK(bsp_button_init(nullptr, nullptr));

    // 3. 初始化 Launcher 与应用注册表 (仅载入启动器，不预加载子 App)
    app_registry_init();
    // 开机就把语音库探一次:分区没烧录/魔数不符要立刻在日志里看到,
    // 而不是等到第一次播报才发现"没声音"。
    ESP_LOGI(TAG, "Offline voice bank: %s", offline_voice_available() ? "ready" : "unavailable");
    // 磷光开机动画(~0.9s,与开机音同步);不再提前初始化/加载 Launcher ——
    // 旧路径会先闪一两帧应用页再跳首页。抽屉首次进入时才会自建界面。
    boot_splash_run();


    // 4. 初始化全局 Wi-Fi 管理器；若已存有配置则在后台自动拉起 Station 连接
    WifiManagerConfig wifi_cfg = {};
    wifi_cfg.ssid_prefix = "Passport-WiFi";
    wifi_cfg.language = "zh-CN";
    WifiManager::GetInstance().Initialize(wifi_cfg);
    // 待机省电默认档:MAX modem sleep(首页/桌面/设置等非流媒体前台)。
    // 进 radio/voice/xiaozhi 时由 app_registry 切回 BALANCED,上传模式由首页恢复。
    WifiManager::GetInstance().SetPowerSaveLevel(WifiPowerSaveLevel::LOW_POWER);

    // 为整理堆而软重启时(见 app_registry 的 clean launch),直接进入目标应用,
    // 不先构建首页,也不播开机音:否则又会在新堆上留下首页与音频的碎片。
    passport_app_id_t initial_target = app_registry_take_clean_launch();
    timers_restore_after_restart();

    // 定时深睡把我叫醒且已到 06:30(ADR-008 的唯一例外)。必须在这里并入
    // "首屏目标"决策,不能先 request_switch() 再 switch_to(APP_ID_HOME) ——
    // switch_to 成功交接时会把 s_pending_target 清成 APP_ID_COUNT,刚登记的
    // 上学提醒请求会被吞掉,设备停在桌面、提醒不响。
    if (initial_target == APP_ID_COUNT && deep_sleep_take_school_hint()) {
        // 与按键唤醒走同一条补对时路径:睡了一夜早就超过 8 小时,这里会真的
        // 起一次 SNTP(A4)。它是异步的,时钟不可信时 school_alarm_on_wake()
        // 会返回 WAIT_CLOCK,由 sys_mon 的 school_alarm_pending_enter() 补判。
        time_guard_on_wake();
        const school_alarm_wake_t wake = school_alarm_on_wake();
        // 它会自己检查"是不是工作日 / 在不在窗口内",不在就什么都不做。
        if (wake == SCHOOL_ALARM_WAKE_ENTER) initial_target = APP_ID_SCHOOL_ALARM;
        // WAIT_CLOCK:对时结果由 sys_mon 的 school_alarm_pending_enter() 补判。
        ESP_LOGI(TAG, "Timer wake -> school alarm path, result=%d", (int)wake);
    }

    bool chime = true;
    if (initial_target != APP_ID_COUNT) {
        // 整理堆后的 clean launch、或定时唤醒进上学提醒:直接进目标应用,
        // 不先构建首页,也不播开机音(它会和提醒播报抢 codec)。
        ESP_LOGI(TAG, "Direct launch into app %d", (int)initial_target);
        chime = false;
        app_registry_switch_to(initial_target);
    } else if (!SsidManager::GetInstance().GetSsidList().empty()) {
        // 2026-12-07 定制:Wi-Fi 按需。开机不再自动拉起 Station —— 只有进入
        // 小智/听书、或唤醒后发现超过 8h 未对时,才由对应模块主动 StartStation,
        // 用完立即 StopStation。待机电流因此不再被 lwIP 常驻拖高。
        ESP_LOGI(TAG, "Stored Wi-Fi found; station stays down until an app needs it");
        app_registry_switch_to(APP_ID_HOME);
    } else {
        ESP_LOGI(TAG, "First boot: starting phone setup");
        wifi_setup_require_initial();
        app_registry_switch_to(APP_ID_WIFI);
    }

    boot_splash_end();
    // Reserve the codec before accepting keys; a fast first app cannot have
    // its I2S handles torn down by the chime's late cleanup.
    if (chime) boot_chime_start();

    // 5. 创建按键事件队列与输入分发任务 (系统就绪后正式接收用户输入)
    //    input_disp 保留 9216，串口命令也由它执行 app_registry_switch_to()；
    //    应用启动里最深的是 Home 天气图标 JPEG 解码 —— LVGL TJPEG
    //    decoder_info(文件源)在栈上放 4KB 工作缓冲(lv_tjpgd.c:110),
    //    3584/4096 栈实测爆栈(Stack protection fault,2026-09-13)。
    s_key_queue = xQueueCreateStatic(16, sizeof(KeyMessage), s_key_queue_storage, &s_key_queue_control);
    xTaskCreateStatic(button_task, "btn_poll", sizeof(s_button_stack), NULL, 6,
                      s_button_stack, &s_system_tasks[0]);
    xTaskCreateStatic(input_task, "input_disp", sizeof(s_input_stack), NULL, 5,
                      s_input_stack, &s_system_tasks[1]);
    xTaskCreateStatic(serial_cmd_task, "ser_cmd", sizeof(s_serial_stack), NULL, 4,
                      s_serial_stack, &s_system_tasks[2]);

    // 6. 启动系统监控心跳任务 (状态栏与统一息屏管理)
    xTaskCreateStatic(system_monitor_task, "sys_mon", sizeof(s_monitor_stack), NULL, 1,
                      s_monitor_stack, &s_system_tasks[3]);

    ESP_LOGI(TAG, "Passport OS Boot Complete. Initial Free Heap: %u KB",
             (unsigned)(esp_get_free_heap_size() / 1024));
}
