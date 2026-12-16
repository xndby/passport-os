// main/apps/school_alarm/app_school_alarm.cc —— 上学提醒前台界面。
//
// 时间表由 school_alarm_core.c 决定(纯逻辑、可宿主测试),这里只负责:
//   - 把"该不该触发"翻译成亮屏 10 秒的节奏(前 5 秒时间、后 5 秒倒计时);
//   - 7:10-7:15 的 20 秒亮灭循环;
//   - 7:15 起的 0.5 秒闪烁收尾,语音播完再等 10 秒熄屏;
//   - 触发时用离线语音播报(不联网)。
//
// 硬件约束(power.h 写死的):深睡期间只有 UP 键能唤醒芯片,OK 键读不到。
// 所以"全过程可长按确定键退出"实际含义是:亮屏期间长按 OK 退出;
// 熄屏深睡时只能按 UP 醒来。这不是实现取舍。
#include "apps/app_base.h"
#include "school_alarm.h"
#include "school_alarm_core.h"

#include "app_fonts.h"
#include "apps/home/home_clock.h"
#include "apps/voice/time_sync.h"
#include "bsp_battery.h"
#include "bsp_display.h"
#include "launcher/app_registry.h"
#include "launcher/settings.h"
#include "offline_voice/offline_voice.h"
#include "offline_voice/voice_lines.h"
#include "ui_pixel.h"

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

constexpr char kTag[] = "school_alarm";
// 一次提醒的亮屏时长:前 5 秒时间,后 5 秒倒计时(需求 4)。
constexpr uint64_t kShowTimeUs = 5000000ULL;
constexpr uint64_t kShowTotalUs = 10000000ULL;
// 收尾:语音播完后继续保持闪烁 10 秒再熄屏(需求 4 末段)。
constexpr uint64_t kExitDelayUs = 10000000ULL;
// 7:10-7:15 的亮灭循环周期:亮(时间)5s - 灭 5s - 亮(倒计时)5s - 灭 5s。
constexpr int32_t kLoopPeriodSec = 20;
constexpr uint32_t kTickMs = 100;       // 亮屏节拍:7:15 收尾要 0.5 s 闪烁精度
// 真暗时的节拍。refr timer 已被 app_registry 暂停,所以它就是 taskLVGL 的
// 唤醒上限。节拍的最小粒度是 5 s,1 s 足够。
constexpr uint32_t kIdleTickMs = 1000;
// 按键查看窗:暗屏时按一下键,给 3 秒看清当前时间。不给的话"点亮 → render
// 立刻按排程关掉"只会闪一帧(吃饭计时修过同一个 bug)。
constexpr uint64_t kPeekUs = 3 * 1000000ULL;

struct Session {
    school_alarm_state_t core;
    uint64_t last_fire_us;
    int32_t last_fire_tod;   // -1 表示本次会话还没触发过
    uint64_t final_deadline_us;
    bool active;
};

Session s_session = {{-1, -1, 0, false, false}, 0, -1, 0, false};
bool s_pending_begin;
bool s_waiting_clock;  // 唤醒时时钟不可信,等对时后再判定

// 诊断(临时, 2026-12-16):RTC_NOINIT 不随深睡/复位清零,只有断电才失效。
// tick() 每跑一次就刷一次,按 UP 后从串口 'i' 读回来 —— 用来区分
// "LVGL tick 在 light sleep 期间停了" 和 "tick 在跑但 poll 不触发"。
constexpr uint32_t kDiagMagic = 0x41494453u;  // 'SDIA'
RTC_NOINIT_ATTR school_alarm_diag_t s_diag;

void diag_update(int32_t tod) {
    if (s_diag.magic != kDiagMagic) {
        memset(&s_diag, 0, sizeof(s_diag));
        s_diag.magic = kDiagMagic;
        s_diag.last_tod = -1;
    }
    s_diag.tick_count++;
    s_diag.last_tod = tod;
    s_diag.next_due = s_session.core.next_due_tod;
    s_diag.active = s_session.active ? 1 : 0;
    s_diag.screen_on = app_registry_screen_is_on() ? 1 : 0;
    s_diag.last_uptime_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000);
}
uint16_t s_prev_timeout;

lv_obj_t *s_screen;
lv_obj_t *s_readout;   // 48px 数字:当前时间或倒计时
lv_obj_t *s_caption;   // 16px 中文:说明上面那行是什么
lv_obj_t *s_date;      // 16px:日期 + 星期,给"熄灯待命"的静止画面一点信息
lv_timer_t *s_timer;
bool s_bl_on = true;            // 只追踪背光 PWM,不参与 idle 判定
uint64_t s_peek_until_us;      // 按键查看窗截止(0 = 无)
ui_pixel_battery_t s_battery{};
uint64_t s_battery_updated_us;

// 本地时间:系统时钟(UTC)+ 时区偏移。时间未校准时返回 false。
bool local_time(int32_t *tod, int *hour, int *minute, int *wday) {
    if (!home_clock_valid()) return false;
    const time_t t = time(nullptr) + (time_t)time_sync_tz_offset_sec();
    struct tm tmv;
    if (!gmtime_r(&t, &tmv)) return false;
    if (tod) *tod = tmv.tm_hour * 3600 + tmv.tm_min * 60 + tmv.tm_sec;
    if (hour) *hour = tmv.tm_hour;
    if (minute) *minute = tmv.tm_min;
    if (wday) *wday = tmv.tm_wday;  // 0=周日
    return true;
}

// 屏幕三态。吃饭计时只有"亮/真暗"两态;这里多一个"只关背光"的中间态,
// 因为 7:15 收尾是 0.5 s 一次闪烁 —— 每次都 DISPOFF/DISPON 的话,光 SLPOUT
// 的 120 ms 稳定等待就吃掉四分之一周期,肉眼看就是黑屏插入。
enum screen_state_t { SCR_ON, SCR_DIM, SCR_SLEEP };

void apply_screen(screen_state_t want) {
    // 依据是注册表的实际状态,不是本地镜像 —— enter/leave 都可能因为拿不到
    // LVGL 锁而直接返回,用镜像判断会永久失步。
    const bool want_sleep = (want == SCR_SLEEP);
    const bool sleeping = app_registry_is_display_idle();
    if (want_sleep != sleeping) {
        if (want_sleep) {
            app_registry_enter_idle_display();   // DISPOFF/SLPIN + 停刷新 + 还 PM 锁
            if (app_registry_is_display_idle() && s_timer) {
                lv_timer_set_period(s_timer, kIdleTickMs);
            }
        } else {
            app_registry_leave_idle_display();   // 内部会把背光重新置 100
            // 必须同步:否则下面 bl(false) != s_bl_on(false) 会跳过关背光,
            // SCR_SLEEP → SCR_DIM 就变成"面板醒了、背光还亮着"。
            s_bl_on = true;
            if (!app_registry_is_display_idle() && s_timer) {
                lv_timer_set_period(s_timer, kTickMs);
            }
        }
    }
    // 只在真正变化时写 LEDC:亮屏期 tick 跑 10 Hz,每次都 ledc_set_duty 属于
    // 无意义的外设写(暗屏期同理)。
    const bool bl = (want == SCR_ON);
    if (bl != s_bl_on) {
        s_bl_on = bl;
        bsp_display_backlight(bl ? 100 : 0);
    }
}

// 亮 / 真暗(和吃饭计时 set_display() 同一套语义)
void set_screen(bool on) { apply_screen(on ? SCR_ON : SCR_SLEEP); }
// 闪烁的暗相:只关背光,面板保持上电,下一帧几乎是即时的。
void set_screen_dim(void) { apply_screen(SCR_DIM); }


lv_obj_t *make_label(const char *text, const lv_font_t *font, uint32_t color,
                     int y, int h) {
    lv_obj_t *obj = ui_pixel_label(s_screen, text, font, color);
    lv_obj_set_pos(obj, 12, y);
    lv_obj_set_size(obj, 216, h);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    return obj;
}

void set_readout_time(int32_t tod) {
    // 格式化放在 core 里(school_alarm_format_clock),分钟对 60 取模这件事
    // 由 tests/test_school_alarm.c 盯着——这里只负责把字符串放到屏幕上。
    char text[16];
    school_alarm_format_clock(tod, text, sizeof(text));
    ui_pixel_label_set_text(s_readout, text);
    ui_pixel_text_color(s_readout, UI_TEXT);
}

// 倒计时用 mm:ss;只有"距 7:15"这一个固定目标。
void set_readout_remaining(int32_t tod) {
    char text[16];
    school_alarm_format_countdown(tod, text, sizeof(text));
    ui_pixel_label_set_text(s_readout, text);
    ui_pixel_text_color(s_readout, UI_ACCENT);
}

void set_caption(const char *text) { ui_pixel_label_set_text(s_caption, text); }

void set_date_line(bool clock_valid) {
    char date[16] = {0};
    char weekday[12] = {0};
    if (clock_valid) {
        home_clock_format_date(date, sizeof(date));
        home_clock_format_weekday(weekday, sizeof(weekday));
        char line[32];
        std::snprintf(line, sizeof(line), "%s %s", date, weekday);
        ui_pixel_label_set_text(s_date, line);
    } else {
        ui_pixel_label_set_text(s_date, "");
    }
}

void refresh_battery() {
    // 面板睡着时不刷:刷了看不见,每次还是 SPI 活动,会污染按键 ADC 读数。
    if (app_registry_is_display_idle()) return;
    const uint64_t now = esp_timer_get_time();
    if (s_battery_updated_us && now - s_battery_updated_us < 5000000ULL) return;
    ui_pixel_battery_set(&s_battery, bsp_battery_soc());
    s_battery_updated_us = now;
}

// 暗段到了:查看窗内就显示"现在几点"(否则用户按键只看到几分钟前的定格画面),
// 窗外就按排程熄屏。放在 refresh_battery 之后,因为两条路都要刷电量。
void peek_or_dim(int32_t tod) {
    if (esp_timer_get_time() >= s_peek_until_us) {
        set_screen(false);
        return;
    }
    set_readout_time(tod);
    set_caption("现在是");
    refresh_battery();
    set_screen(true);
}

void end_session(const char *reason) {
    if (!s_session.active) return;
    s_session.active = false;
    s_session.final_deadline_us = 0;
    offline_voice_stop();
    // 诊断:记下是哪种结束,便于从串口 'i' 反推(1=window closed 2=final done 3=stop)
    s_diag.end_count++;
    s_diag.last_end_reason = (strcmp(reason, "window closed") == 0) ? 1
                                 : (strcmp(reason, "final done") == 0) ? 2 : 3;
    // 用 SCR_DIM 而不是裸 leave:它会把 timer 周期和背光状态一起还原,也顺手
    // 退出 idle(停在 idle 里会和注册表的 s_screen_on 打架)。结束时只关背光、
    // 保留画面,超时到了再由系统 DISPOFF。
    apply_screen(SCR_DIM);
    // 会话结束就把息屏权还给系统:空闲时按设置里的超时自动熄屏。
    app_registry_set_screen_timeout(s_prev_timeout ? s_prev_timeout : 60);
    ESP_LOGI(kTag, "session ended (%s); firings=%u", reason,
             (unsigned)s_session.core.fired);
}

void speak_trigger(school_alarm_trigger_t kind, int32_t tod) {
    voice_clip_t line[OFFLINE_VOICE_MAX_CLIPS];
    unsigned count = 0;
    const int hour = (int)(tod / 3600);
    const int minute = (int)(tod % 3600 / 60);
    switch (kind) {
        case SCHOOL_ALARM_TRIGGER_NOW:
            // "现在是x点x分":句首的 NOW 由 voice_line_clock_sentence 补。
            count = voice_line_clock_sentence(hour, minute, VOICE_CLIP_COUNT, true, line,
                                              OFFLINE_VOICE_MAX_CLIPS);
            break;
        case SCHOOL_ALARM_TRIGGER_URGENT:
            // "x点x分,时间不多了哦":不说"现在是"。
            count = voice_line_clock_sentence(hour, minute, VOICE_CLIP_URGENT, false, line,
                                              OFFLINE_VOICE_MAX_CLIPS);
            break;
        case SCHOOL_ALARM_TRIGGER_HURRY:
            count = voice_line_clock_sentence(hour, minute, VOICE_CLIP_HURRY, true, line,
                                              OFFLINE_VOICE_MAX_CLIPS);
            break;
        case SCHOOL_ALARM_TRIGGER_FINAL:
            line[0] = VOICE_CLIP_FINAL;
            count = 1;
            break;
        default:
            return;
    }
    const bool spoke = offline_voice_say(line, count);
    if (!spoke) {
        ESP_LOGW(kTag, "offline voice unavailable; trigger %d is silent", (int)kind);
    }
    if (kind == SCHOOL_ALARM_TRIGGER_FINAL) {
        // "语音播放完毕 10 秒钟自动退出" —— 用语音库算出的时长做基准,
        // 没有语音时退化成"触发后 10 秒",不会卡死在闪烁状态。
        const uint64_t voice_us = spoke ? (uint64_t)offline_voice_duration_ms(line, count) * 1000ULL : 0;
        s_session.final_deadline_us = esp_timer_get_time() + voice_us + kExitDelayUs;
    }
    ESP_LOGI(kTag, "trigger=%d tod=%02d:%02d:%02d clips=%u spoke=%d", (int)kind, hour, minute,
             (int)(tod % 60), count, (int)spoke);
}

void render() {
    if (!s_screen) return;
    const uint64_t now = esp_timer_get_time();
    int32_t tod = 0;
    int wday = 0;
    if (!local_time(&tod, nullptr, nullptr, &wday)) {
        ui_pixel_label_set_text(s_readout, "00:00");
        ui_pixel_text_color(s_readout, UI_TEXT_DIM);
        set_caption("时间未校准");
        set_date_line(false);
        set_screen(true);
        refresh_battery();
        return;
    }
    if (s_bl_on) set_date_line(true);   // 暗屏期别碰 UI 对象
    if (!s_session.active) {
        set_readout_time(tod);
        set_caption("上学提醒");
        refresh_battery();
        return;
    }

    const school_alarm_phase_t phase = school_alarm_phase_at(tod);
    if (phase == SCHOOL_ALARM_PHASE_NONE) {
        // 时钟被 SNTP 往回拨到 06:30 之前几分钟(偏快的 RTC 被校回来):
        // 这不是"窗口关闭",暗屏等时间走回 06:30 再继续,别 end_session。
        // 与 school_alarm_poll 的容忍窗同一套判定。
        if (tod < SCHOOL_ALARM_START_TOD &&
            tod >= SCHOOL_ALARM_START_TOD - SCHOOL_ALARM_BACKWARD_GRACE_SEC) {
            set_screen(false);
            return;
        }
        end_session("window closed");
        return;
    }
    if (phase == SCHOOL_ALARM_PHASE_FINAL) {
        set_readout_time(tod);
        set_caption("已经 7:15 了");
        // 0.5 秒闪一次:亮相全亮,暗相只关背光(不睡面板),否则每帧都要等 120 ms。
        if (((now / 500000ULL) & 1) == 0) {
            set_screen(true);
        } else {
            set_screen_dim();
        }
        if (s_session.final_deadline_us && now >= s_session.final_deadline_us) {
            end_session("final done");
        }
        refresh_battery();
        return;
    }
    if (phase == SCHOOL_ALARM_PHASE_LOOP) {
        const int32_t segment = tod % kLoopPeriodSec;
        if (segment < 5) {
            set_readout_time(tod);
            set_caption("现在是");
            set_screen(true);
        } else if (segment < 10) {
            peek_or_dim(tod);
        } else if (segment < 15) {
            set_readout_remaining(tod);
            set_caption("距 7:15 还有");
            set_screen(true);
        } else {
            peek_or_dim(tod);
        }
        refresh_battery();
        return;
    }

    // 5 分钟 / 1 分钟节奏:每次触发亮 10 秒,前 5 秒时间,后 5 秒倒计时。
    if (s_session.last_fire_tod < 0) {
        peek_or_dim(tod);
        return;
    }
    const uint64_t elapsed = now - s_session.last_fire_us;
    if (elapsed >= kShowTotalUs) {
        peek_or_dim(tod);
        return;
    }
    if (elapsed < kShowTimeUs) {
        set_readout_time(tod);
        set_caption("现在是");
    } else {
        set_readout_remaining(tod);
        set_caption("距 7:15 还有");
    }
    set_screen(true);
    refresh_battery();
}

void begin_session() {
    int32_t tod = 0;
    if (!local_time(&tod, nullptr, nullptr, nullptr)) {
        ESP_LOGW(kTag, "cannot start: clock not calibrated");
        return;
    }
    s_session = {{-1, -1, 0, false, false}, 0, -1, 0, true};
    // begin() 把首个排程点压到"现在",所以第一次 poll 就触发 —— 这正是
    // "进入提醒功能时立刻提醒一次"。
    school_alarm_begin(&s_session.core, tod);
    app_registry_set_screen_timeout(0);  // 会话自己控制亮灭,别让系统抢先熄屏
    s_peek_until_us = 0;
    set_screen(true);
    ESP_LOGI(kTag, "session begin at %02d:%02d:%02d", (int)(tod / 3600),
             (int)(tod % 3600 / 60), (int)(tod % 60));
}

void tick(lv_timer_t *) {
    if (!s_screen) return;
    // 诊断(临时): 每次 tick 都刷一遍 RTC_NOINIT 计数/时间 —— 不依赖串口,
    // 按 UP 后 'i' 读回。看 tick_count 增量、last_tod 停在哪一秒。
    int32_t diag_tod = -2;  // -2 = 时钟不可信
    if (local_time(&diag_tod, nullptr, nullptr, nullptr)) { /* diag_tod 有效 */ }
    diag_update(diag_tod);
    // 查看窗到期:会话进行中由 render() 的节拍接管;待命页没人管,这里熄回去。
    if (s_peek_until_us && esp_timer_get_time() >= s_peek_until_us) {
        s_peek_until_us = 0;
        if (!s_session.active) apply_screen(SCR_DIM);
    }
    if (!s_session.active) {
        if (!app_registry_screen_is_on()) return;
        render();
        return;
    }
    int32_t tod = 0;
    if (local_time(&tod, nullptr, nullptr, nullptr)) {
        const school_alarm_trigger_t trigger = school_alarm_poll(&s_session.core, tod);
        if (trigger != SCHOOL_ALARM_TRIGGER_NONE) {
            s_session.last_fire_tod = tod;
            s_session.last_fire_us = esp_timer_get_time();
            speak_trigger(trigger, tod);
        }
    }
    render();
}

void start() {
    if (!bsp_lvgl_lock(1000)) return;
    if (s_screen) {
        bsp_lvgl_unlock();
        return;
    }
    s_prev_timeout = app_registry_get_screen_timeout();
    s_screen = lv_obj_create(nullptr);
    ui_pixel_background(s_screen);
    lv_obj_t *top = ui_pixel_top_bar(s_screen);
    lv_obj_t *title = ui_pixel_label(top, "上学提醒", &buddy_font_16, UI_TEXT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 42, 0);
    s_battery = ui_pixel_battery_create(top, UI_STATUS_BATTERY_X, 6, UI_TEXT, &lv_font_montserrat_14);
    s_battery_updated_us = 0;

    // 竖直方向居中一点:标题 26px,底部还有两行页脚,中间留给读数。
    s_caption = make_label("上学提醒", &buddy_font_16, UI_TEXT_DIM, 72, 24);
    s_readout = make_label("00:00", &pomodoro_digits_48, UI_TEXT, 108, 62);
    s_date = make_label("", &buddy_font_16, UI_TEXT_DIM, 196, 22);
    ui_pixel_footer(s_screen, "", "长按确定退出", &buddy_font_16);

    lv_screen_load(s_screen);
    // 上一次可能停在 SCR_DIM(会话结束后的待命态),新界面必须先亮起来。
    apply_screen(SCR_ON);
    if (s_pending_begin) {
        s_pending_begin = false;
        begin_session();
    }
    render();
    s_timer = lv_timer_create(tick, kTickMs, nullptr);
    // render() 可能已经把面板送进待命(会话中途进来且刚好在展示窗外),timer
    // 建好之后补一次节拍同步,别让它带着 100 ms 的心跳睡下去。
    if (s_timer && app_registry_is_display_idle()) lv_timer_set_period(s_timer, kIdleTickMs);
    ESP_LOGI(kTag, "started; active=%d timeout=%u heap=%u", (int)s_session.active,
             (unsigned)app_registry_get_screen_timeout(), (unsigned)esp_get_free_heap_size());
    bsp_lvgl_unlock();
}

void stop() {
    if (!bsp_lvgl_lock(-1)) return;
    offline_voice_stop();
    s_session.active = false;
    s_pending_begin = false;
    s_peek_until_us = 0;   // 别让上一次的查看窗把刚打开的新界面灭掉
    // 面板若还停在 SLPIN,先叫醒再拆界面 —— 否则删除 screen 产生的 flush 会丢。
    apply_screen(SCR_ON);
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = nullptr;
    }
    if (s_screen) {
        lv_obj_delete(s_screen);
        s_screen = nullptr;
    }
    s_readout = s_caption = s_date = nullptr;
    s_battery = {};
    // 会话中被切走(用户长按返回):把息屏权还给系统,别让 0 秒超时跟着跑。
    app_registry_set_screen_timeout(s_prev_timeout ? s_prev_timeout : 60);
    ESP_LOGI(kTag, "stopped");
    bsp_lvgl_unlock();
}

void on_key(uint8_t button, app_btn_event_t event, uint16_t) {
    (void)button;
    if (event != BTN_EVT_PRESS && event != BTN_EVT_CLICK) return;
    if (!bsp_lvgl_lock(300)) return;
    if (s_screen) {
        // 真暗期间按任意键先点亮:面板处于 SLPIN,要先 DISPON 才能看到内容。
        // 背光灭着就点亮,并给 3 秒查看窗。没有这个窗的话,紧接着的 render()
        // 会按排程立刻把屏关掉,用户只看到一次 120 ms 的 SLPOUT 白闪。
        // 窗内 render() 走 peek_or_dim():显示当前时间,而不是几分钟前的定格画面。
        if (!s_bl_on) {
            s_peek_until_us = esp_timer_get_time() + kPeekUs;
            apply_screen(SCR_ON);
        }
        render();
    }
    bsp_lvgl_unlock();
}

}  // namespace

extern const passport_app_t g_school_alarm_app = {
    .id = APP_ID_SCHOOL_ALARM,
    .name = "上学提醒",
    .en_name = "SCHOOL",
    .desc = "6:30-7:15\n到点提醒出门",
    .tag = "OFFLINE",
    .theme_color = 0xF5C86B,
    .init = nullptr,
    .start = start,
    .stop = stop,
    .on_key = on_key,
};

extern "C" void school_alarm_diag_get(school_alarm_diag_t *out) {
    if (!out) return;
    if (s_diag.magic != kDiagMagic) {
        memset(out, 0, sizeof(*out));
        out->last_tod = -1;
        return;
    }
    *out = s_diag;
}

extern "C" school_alarm_wake_t school_alarm_on_wake(void) {
    // 寒暑假:设置里关掉上学提醒后,按键唤醒也不再自动进提醒。
    if (!settings_get_school_alarm()) {
        s_waiting_clock = false;
        return SCHOOL_ALARM_WAKE_NONE;
    }
    int32_t tod = 0;
    int wday = 0;
    if (!local_time(&tod, nullptr, nullptr, &wday)) {
        // 对时已由 time_guard_on_wake() 在后台发起,这里只登记"等结果"。
        s_waiting_clock = true;
        ESP_LOGW(kTag, "clock not calibrated on wake; waiting for SNTP");
        return SCHOOL_ALARM_WAKE_WAIT_CLOCK;
    }
    s_waiting_clock = false;
    if (!school_alarm_weekday_ok(wday) || !school_alarm_in_window(tod)) return SCHOOL_ALARM_WAKE_NONE;
    s_pending_begin = true;
    ESP_LOGI(kTag, "auto-enter at %02d:%02d:%02d", (int)(tod / 3600), (int)(tod % 3600 / 60),
             (int)(tod % 60));
    return SCHOOL_ALARM_WAKE_ENTER;
}

extern "C" bool school_alarm_pending_enter(void) {
    if (!s_waiting_clock) return false;
    if (!settings_get_school_alarm()) {
        s_waiting_clock = false;
        return false;
    }
    int32_t tod = 0;
    int wday = 0;
    if (!local_time(&tod, nullptr, nullptr, &wday)) return false;  // 还没对上
    s_waiting_clock = false;
    if (!school_alarm_weekday_ok(wday) || !school_alarm_in_window(tod)) {
        ESP_LOGI(kTag, "clock synced outside the window; not entering");
        return false;
    }
    s_pending_begin = true;
    ESP_LOGI(kTag, "auto-enter after sync at %02d:%02d:%02d", (int)(tod / 3600),
             (int)(tod % 3600 / 60), (int)(tod % 60));
    return true;
}

extern "C" void school_alarm_cancel_pending(void) {
    s_pending_begin = false;
    s_waiting_clock = false;
}
