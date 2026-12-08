// main/apps/meal/app_meal.cc —— 吃饭催促前台。
//
// 状态机在 meal_core.c(纯逻辑、可宿主测试),这里只负责:
//   - 会话计时(单调时间,墙钟中途被对时改掉也不影响);
//   - 每次提醒亮屏 10 秒(前 5 秒当前时间,后 5 秒已吃时长),其余时间熄屏;
//   - 长按确定停止 / 满 60 分钟自动停止;
//   - 停止后:总结 15 秒 → 最近 10 次记录 15 秒 → 熄屏退出,并写一条 NVS 记录。
//
// 进入方式有两种:起床窗口内按键唤醒自动进入(meal_on_wake),或从启动器卡片手动进入。
// 上学提醒没有卡片(需求 B4),吃饭催促有。
#include "apps/app_base.h"
#include "meal_core.h"
#include "meal_records.h"

#include "app_fonts.h"
#include "apps/home/home_clock.h"
#include "apps/voice/time_sync.h"
#include "bsp_battery.h"
#include "bsp_display.h"
#include "launcher/app_registry.h"
#include "offline_voice/offline_voice.h"
#include "offline_voice/voice_lines.h"
#include "ui_pixel.h"

#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace {

constexpr char kTag[] = "meal";
constexpr uint64_t kShowTimeUs = MEAL_SHOW_SPLIT_SEC * 1000000ULL;
constexpr uint64_t kShowTotalUs = MEAL_SHOW_SEC * 1000000ULL;
constexpr uint64_t kSummaryUs = MEAL_SUMMARY_SEC * 1000000ULL;
constexpr uint64_t kRecordsUs = MEAL_RECORD_SEC * 1000000ULL;
constexpr uint32_t kTickMs = 200;      // 亮屏时的状态机节拍
// 暗屏待命时的节拍。refr timer 此时已经 pause,所以 taskLVGL 多久醒一次就由
// 这个 timer 决定 —— 它才是暗屏期 CPU 唤醒频率的上限。提醒按分钟算,1 s 足够。
constexpr uint32_t kIdleTickMs = 1000;

enum Phase {
    PHASE_IDLE = 0,   // 没有会话(手动进来还没开始,或已结束)
    PHASE_SHOW,       // 一次提醒的 10 秒展示窗
    PHASE_RUN,        // 会话进行中,但当前不在展示窗(熄屏)
    PHASE_SUMMARY,    // 结束后的总结页(15 秒)
    PHASE_RECORDS,    // 结束后最近 10 条记录(15 秒)
};

struct Session {
    meal_state_t core;
    uint64_t start_us;      // 会话起点(单调)
    int64_t start_epoch;    // 会话起点(墙钟,未校时填 0)
    uint64_t show_deadline_us;  // 当前展示窗截止
    uint64_t phase_deadline_us; // SUMMARY / RECORDS 截止
    int32_t last_minute;    // 最近一次提醒的分钟数
    bool active;
};

Session s_session = {{false, 10, 0}, 0, 0, 0, 0, 0, false};
bool s_pending_begin;
uint16_t s_prev_timeout;

lv_obj_t *s_screen;
lv_obj_t *s_caption;
lv_obj_t *s_readout;
lv_obj_t *s_note;
lv_obj_t *s_footer_primary;    // 第一行提示(按状态变化)
lv_obj_t *s_footer_secondary;  // 第二行提示
lv_obj_t *s_records_screen;
lv_obj_t *s_active_screen;
lv_timer_t *s_timer;
ui_pixel_battery_t s_battery{};
ui_pixel_battery_t s_records_battery{};
uint64_t s_battery_updated_us;

void begin_session();
void tick(lv_timer_t *timer);

bool local_now(int32_t *tod, int *wday) {
    if (!home_clock_valid()) return false;
    const time_t t = time(nullptr) + (time_t)time_sync_tz_offset_sec();
    struct tm tmv;
    if (!gmtime_r(&t, &tmv)) return false;
    if (tod) *tod = tmv.tm_hour * 3600 + tmv.tm_min * 60 + tmv.tm_sec;
    if (wday) *wday = tmv.tm_wday;
    return true;
}

// 统一入口:亮/灭都要连带处理面板、LVGL 心跳和 PM 锁。
// 原来只调 bsp_display_backlight(),面板仍在扫描、LVGL 200 ms 心跳照跳、
// PM 锁一直握着 —— 25 分钟的吃饭计时会白烧十几 mAh,比深睡一夜贵几百倍。
void set_display(bool on) {
    // 状态只认注册表那一份。自己再存一个镜像的话,app_registry_*_idle_display()
    // 一旦因为拿不到 LVGL 锁而失败,两边就永久失步,后面再也点不亮。
    if (on == !app_registry_is_display_idle()) return;   // 已经是目标状态
    if (on) {
        app_registry_leave_idle_display();   // DISPON + 背光 + 恢复刷新 + 拿回锁
        if (!app_registry_is_display_idle() && s_timer) lv_timer_set_period(s_timer, kTickMs);
    } else {
        app_registry_enter_idle_display();   // DISPOFF/SLPIN + 停刷新 + 还锁
        if (app_registry_is_display_idle() && s_timer) lv_timer_set_period(s_timer, kIdleTickMs);
    }
}

lv_obj_t *make_label(lv_obj_t *parent, const char *text, const lv_font_t *font, uint32_t color,
                     int y, int h) {
    lv_obj_t *obj = ui_pixel_label(parent, text, font, color);
    lv_obj_set_pos(obj, 12, y);
    lv_obj_set_size(obj, 216, h);
    lv_label_set_long_mode(obj, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    return obj;
}

void refresh_battery() {
    // 面板 DISPOFF 期间不刷:刷了看不见,而且每刷一次就是一次 SPI 活动 ——
    // 面板 SPI 会和按键 ADC 分压耦合,可能被读成假按键。点亮后下一次 tick 会补刷。
    if (app_registry_is_display_idle()) return;
    const uint64_t now = esp_timer_get_time();
    if (s_battery_updated_us && now - s_battery_updated_us < 5000000ULL) return;
    s_battery_updated_us = now;
    ui_pixel_battery_set(&s_battery, bsp_battery_soc());
}

void set_text(lv_obj_t *label, const char *text) {
    if (label && text) ui_pixel_label_set_text(label, text);
}

// "HH:MM"(当前时间)与"MM:SS"(已吃时长)都走这一支。
void set_readout(int minutes, int seconds) {
    char text[16];
    snprintf(text, sizeof(text), "%02u:%02u", (unsigned)(minutes % 100), (unsigned)(seconds % 60));
    set_text(s_readout, text);
}

void speak_reminder(int minutes) {
    voice_clip_t line[OFFLINE_VOICE_MAX_CLIPS];
    unsigned count = 0;
    int hours = 0, mins = 0;
    if (meal_split_hours(minutes, &hours, &mins) && mins == 0) {
        // 整小时:已经开吃 1 小时了哦
        line[count++] = VOICE_CLIP_EAT;
        if (hours >= 1 && hours <= 9) line[count++] = (voice_clip_t)(VOICE_CLIP_D0 + hours);
        line[count++] = VOICE_CLIP_HOUR_TAIL;
    } else {
        count = voice_line_minutes(VOICE_CLIP_EAT, minutes, line, OFFLINE_VOICE_MAX_CLIPS);
    }
    if (!offline_voice_say(line, count)) {
        ESP_LOGW(kTag, "offline voice unavailable; reminder stays silent");
    }
}

void add_record(bool stopped_by_user) {
    meal_record_t rec = {};
    rec.start_epoch = s_session.start_epoch;
    const int32_t elapsed = (int32_t)((esp_timer_get_time() - s_session.start_us) / 1000000);
    int32_t minutes = elapsed / 60;
    if (minutes > MEAL_LIMIT_MIN) minutes = MEAL_LIMIT_MIN;
    rec.minutes = (uint16_t)(minutes > 0 ? minutes : 0);
    rec.stopped_by_user = stopped_by_user ? 1 : 0;
    if (meal_records_add(&rec) != ESP_OK) ESP_LOGW(kTag, "record not stored");
}

void build_records_screen() {
    // 每次进来都重建:记录条数和内容都会变,缓存旧树会让"同一次进应用里第二次
    // 吃饭"看到的还是上一轮那份列表。重建成本只有十个 label,不值得为它做失效跟踪。
    if (s_records_screen) {
        // LVGL 9 里删除"正在显示"的 screen 是未定义行为:先切回主屏再删。
        // 现在的调用点都是从总结页(s_screen)切过来,但别把这个前提藏在调用方。
        if (s_screen && lv_screen_active() == s_records_screen) lv_screen_load(s_screen);
        s_active_screen = nullptr;
        lv_obj_delete(s_records_screen);
        s_records_screen = nullptr;
    }
    s_records_screen = lv_obj_create(nullptr);
    ui_pixel_background(s_records_screen);
    lv_obj_t *top = ui_pixel_top_bar(s_records_screen);
    lv_obj_t *title = ui_pixel_label(top, "吃饭记录", &buddy_font_16, UI_TEXT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 42, 0);
    s_records_battery = ui_pixel_battery_create(top, UI_STATUS_BATTERY_X, 6, UI_TEXT,
                                               &lv_font_montserrat_14);
    ui_pixel_battery_set(&s_records_battery, bsp_battery_soc());

    meal_record_t recs[MEAL_RECORD_MAX];
    const int n = meal_records_load(recs, MEAL_RECORD_MAX);
    // 缓冲区按"最坏情况"给足:GCC 的 -Wformat-truncation 会把 int 实参按
    // 最多 11 位数字算,写死小缓冲会直接编译失败。实参也统一取模成无符号。
    char line[80];
    if (n == 0) {
        make_label(s_records_screen, "还没有记录", &buddy_font_16, UI_TEXT_DIM, 130, 24);
    }
    for (int i = 0; i < n; ++i) {
        char date[24] = "--/--";
        char clock[24] = "--:--";
        if (recs[i].start_epoch > 1700000000LL) {
            time_t t = (time_t)recs[i].start_epoch + (time_t)time_sync_tz_offset_sec();
            struct tm tmv;
            if (gmtime_r(&t, &tmv)) {
                snprintf(date, sizeof(date), "%02u/%02u", (unsigned)(tmv.tm_mon + 1) % 100u,
                         (unsigned)tmv.tm_mday % 100u);
                snprintf(clock, sizeof(clock), "%02u:%02u", (unsigned)tmv.tm_hour % 100u,
                         (unsigned)tmv.tm_min % 100u);
            }
        }
        snprintf(line, sizeof(line), "%s %s  %u分%s", date, clock,
                 (unsigned)recs[i].minutes % 1000u, recs[i].stopped_by_user ? "" : "·");
        lv_obj_t *row = make_label(s_records_screen, line, &buddy_font_16,
                                   recs[i].stopped_by_user ? UI_TEXT : UI_ACCENT, 40 + i * 22, 20);
        lv_obj_set_style_text_align(row, LV_TEXT_ALIGN_LEFT, 0);
    }
    ui_pixel_footer(s_records_screen, "", "长按确定退出", &buddy_font_16);
}

void set_footer(const char *primary, const char *secondary) {
    if (s_footer_primary) ui_pixel_label_set_text(s_footer_primary, primary ? primary : "");
    if (s_footer_secondary) ui_pixel_label_set_text(s_footer_secondary, secondary ? secondary : "");
}

void show_screen(lv_obj_t *screen) {
    if (!screen || s_active_screen == screen) return;
    s_active_screen = screen;
    lv_screen_load(screen);
}

void render() {
    if (!s_screen) return;
    // 总结页 / 记录页是 tick 自己画的内容,render 别把它刷掉。
    if (!s_session.active && s_session.phase_deadline_us) {
        refresh_battery();
        return;
    }
    const uint64_t now = esp_timer_get_time();
    int32_t tod = 0;
    const bool clock_ok = local_now(&tod, nullptr);
    if (!clock_ok) {
        // 暗屏期连 UI 对象都别碰:guard 虽然会挡住 flush,但每秒改一次文本
        // 只会让 refr timer 反复被唤醒又暂停,纯白做。
        if (s_session.active && now >= s_session.show_deadline_us) {
            set_display(false);
            return;
        }
        show_screen(s_screen);
        if (s_session.active) {
            const int32_t elapsed = (int32_t)((now - s_session.start_us) / 1000000);
            set_text(s_caption, "已经开吃");
            set_readout(elapsed / 60, elapsed % 60);
            char next[24];
            snprintf(next, sizeof(next), "下次提醒 %d 分钟", (int)s_session.core.next_min % 100);
            set_text(s_note, next);
            set_footer("长按确定停止", "");
            set_display(now < s_session.show_deadline_us);
        } else {
            set_readout(0, 0);
            set_text(s_caption, "时间未校准");
            set_text(s_note, "");
            set_footer("按确定开始", "长按确定退出");
            set_display(true);
        }
        refresh_battery();
        return;
    }

    switch (s_session.active ? (now < s_session.show_deadline_us ? PHASE_SHOW : PHASE_RUN)
                             : PHASE_IDLE) {
        case PHASE_IDLE:
            show_screen(s_screen);
            set_text(s_caption, "吃饭计时");
            set_readout((int)(tod / 3600) % 24, (int)(tod / 60) % 60);
            set_text(s_note, "");
            set_footer("按确定开始", "长按确定退出");
            set_display(true);
            break;
        case PHASE_SHOW: {
            show_screen(s_screen);
            const uint64_t elapsed_us = now - s_session.show_deadline_us + kShowTotalUs;
            if (elapsed_us < kShowTimeUs) {
                set_text(s_caption, "现在是");
                set_readout((int)(tod / 3600) % 24, (int)(tod / 60) % 60);
            } else {
                const int32_t elapsed = (int32_t)((now - s_session.start_us) / 1000000);
                set_text(s_caption, "已经开吃");
                set_readout(elapsed / 60, elapsed % 60);
            }
            {
                char next[24];
                snprintf(next, sizeof(next), "下次提醒 %d 分钟",
                         (int)s_session.core.next_min % 100);
                set_text(s_note, next);
            }
            set_footer("长按确定停止", "");
            set_display(true);
            break;
        }
        case PHASE_RUN:
            set_display(false);
            break;
        default:
            break;
    }
    refresh_battery();
}

// 结束会话:写记录 → 总结 15 s → 记录 15 s → 熄屏。
void finish(bool stopped_by_user) {
    if (!s_session.active) return;
    const int32_t elapsed = (int32_t)((esp_timer_get_time() - s_session.start_us) / 1000000);
    int32_t minutes = elapsed / 60;
    if (minutes > MEAL_LIMIT_MIN) minutes = MEAL_LIMIT_MIN;
    if (minutes < 0) minutes = 0;

    s_session.active = false;
    s_session.core.active = false;
    offline_voice_stop();
    add_record(stopped_by_user);
    ESP_LOGI(kTag, "session ended by %s at %d min; fired=%u",
             stopped_by_user ? "user" : "auto", (int)minutes, (unsigned)s_session.core.fired);

    // 会话结束就把息屏权还给系统(总结/记录页期间仍由 app 自己控亮)。
    app_registry_set_screen_timeout(s_prev_timeout ? s_prev_timeout : 60);
    if (s_screen) {
        s_session.phase_deadline_us = esp_timer_get_time() + kSummaryUs;
        show_screen(s_screen);
        // 48px 读数只有数字和冒号,单位必须放 16px 的两行里,否则会画成方块。
        char text[16];
        snprintf(text, sizeof(text), "%d", (int)minutes);
        set_text(s_caption, stopped_by_user ? "已停止" : "到点收工");
        set_text(s_readout, text);
        set_text(s_note, stopped_by_user ? "分钟" : "分钟（到点）");
        set_footer("长按确定退出", "");
        set_display(true);
    }
}

void begin_session() {
    if (s_session.active) return;
    int32_t tod = 0;
    // 计时本身只用单调时间,墙钟只影响"当前时间"显示和记录时间戳,
    // 所以没校时也允许开始(否则配网页跳进来按确定会毫无反应)。
    const bool clock_ok = local_now(&tod, nullptr);
    s_session.core = MEAL_STATE_INITIALIZER;
    meal_begin(&s_session.core);
    s_session.start_us = esp_timer_get_time();
    s_session.start_epoch = clock_ok ? (int64_t)time(nullptr) : 0;
    s_session.show_deadline_us = s_session.start_us + kShowTotalUs;
    s_session.last_minute = 0;
    s_session.active = true;
    app_registry_set_screen_timeout(0);
    set_display(true);
    ESP_LOGI(kTag, "session begin at %02d:%02d:%02d (clock_ok=%d)", (int)(tod / 3600),
             (int)(tod % 3600 / 60), (int)(tod % 60), (int)clock_ok);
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
    lv_obj_t *title = ui_pixel_label(top, "吃饭计时", &buddy_font_16, UI_TEXT);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 42, 0);
    s_battery = ui_pixel_battery_create(top, UI_STATUS_BATTERY_X, 6, UI_TEXT, &lv_font_montserrat_14);
    s_battery_updated_us = 0;

    s_caption = make_label(s_screen, "吃饭计时", &buddy_font_16, UI_TEXT_DIM, 72, 24);
    s_readout = make_label(s_screen, "00:00", &pomodoro_digits_48, UI_TEXT, 108, 62);
    s_note = make_label(s_screen, "", &buddy_font_16, UI_TEXT_DIM, 196, 22);
    s_footer_primary = ui_pixel_footer(s_screen, "按确定开始", "", &buddy_font_16);
    s_footer_secondary = lv_obj_get_child(s_screen, lv_obj_get_index(s_footer_primary) + 1);
    s_active_screen = nullptr;

    if (s_pending_begin) {
        s_pending_begin = false;
        begin_session();
    } else {
        show_screen(s_screen);
    }
    render();
    s_timer = lv_timer_create(tick, kTickMs, nullptr);
    ESP_LOGI(kTag, "started; active=%d timeout=%u heap=%u", (int)s_session.active,
             (unsigned)app_registry_get_screen_timeout(), (unsigned)esp_get_free_heap_size());
    bsp_lvgl_unlock();
}

void stop() {
    if (!bsp_lvgl_lock(-1)) return;
    offline_voice_stop();
    // 先点亮再把界面拆掉:如果停在暗屏待命里,面板是 DISPOFF 的,这时候删
    // screen 产生的 flush 会写进一块睡着的面板。顺序反过来只是多花 120 ms。
    set_display(true);
    if (s_timer) {
        lv_timer_delete(s_timer);
        s_timer = nullptr;
    }
    if (s_records_screen) {
        // 同上:删之前先确保它不是 active screen。
        if (s_screen && lv_screen_active() == s_records_screen) lv_screen_load(s_screen);
        lv_obj_delete(s_records_screen);
        s_records_screen = nullptr;
    }
    if (s_screen) {
        lv_obj_delete(s_screen);
        s_screen = nullptr;
    }
    s_caption = s_readout = s_note = nullptr;
    s_footer_primary = s_footer_secondary = nullptr;
    s_active_screen = nullptr;
    s_battery = {};
    s_records_battery = {};
    s_session.active = false;
    // 必须一起清:render() 用 "!active && phase_deadline_us" 判断"还在总结页",
    // 留着旧值会让二次进入时的首帧直接跳过重绘,15 秒后被硬切到记录页。
    s_session.phase_deadline_us = 0;
    s_session.last_minute = 0;
    s_pending_begin = false;
    // 会话中把息屏权扣成 0(自己控制亮灭),退出时还给系统。
    app_registry_set_screen_timeout(s_prev_timeout ? s_prev_timeout : 60);
    ESP_LOGI(kTag, "stopped; heap=%u", (unsigned)esp_get_free_heap_size());
    bsp_lvgl_unlock();
}

// 长按确定:会话中 = 停止(吞掉事件,不返回上一级);没有会话 = 交给注册表退出。
bool on_back() {
    if (!s_session.active) return false;
    if (!bsp_lvgl_lock(300)) return true;
    finish(true);
    bsp_lvgl_unlock();
    return true;
}

void on_key(uint8_t button, app_btn_event_t event, uint16_t) {
    if (event != BTN_EVT_PRESS && event != BTN_EVT_CLICK) return;
    if (!bsp_lvgl_lock(300)) return;
    // 卡片进来是"待命"页:按一下确定就开始计时(长按确定在会话中是停止)。
    // 必须限定 OK 键 —— 否则在待命页按 UP/DOWN 翻一下就把计时打开了。
    // 放在锁内:begin_session() 虽然不动 LVGL 对象,但它改的会话状态和 tick
    // 共用,收进同一把锁里省得再去想顺序。
    if (event == BTN_EVT_CLICK && button == BSP_BTN_OK && !s_session.active &&
        !s_session.phase_deadline_us) {
        begin_session();
    }
    if (s_screen) {
        // 暗屏期间按任意键先点亮,并且把展示窗顺延一整轮 —— 否则紧接着的
        // render()(PHASE_RUN)和 tick() 仍按旧的 show_deadline_us 判定"该灭了",
        // 屏幕只闪一下就把 120 ms 的 SLPOUT 白花了。
        if (s_session.active && app_registry_is_display_idle()) {
            s_session.show_deadline_us = esp_timer_get_time() + kShowTotalUs;
        }
        set_display(true);
        render();
    }
    bsp_lvgl_unlock();
}

void tick(lv_timer_t *) {
    if (!s_screen) return;
    const uint64_t now = esp_timer_get_time();

    if (s_session.active) {
        const int32_t elapsed = (int32_t)((now - s_session.start_us) / 1000000);
        int32_t minute = 0;
        const meal_event_t ev = meal_poll(&s_session.core, elapsed, &minute);
        if (ev == MEAL_EVENT_REMIND) {
            s_session.last_minute = minute;
            s_session.show_deadline_us = now + kShowTotalUs;
            speak_reminder(minute);
            ESP_LOGI(kTag, "remind at %d min (elapsed=%ds)", (int)minute, (int)elapsed);
        } else if (ev == MEAL_EVENT_STOP_AUTO) {
            finish(false);
        }
    } else if (s_session.phase_deadline_us) {
        // 总结 15 秒 → 最近记录 15 秒 → 回待命页(交给系统按超时熄屏)。
        if (now >= s_session.phase_deadline_us) {
            if (s_active_screen == s_screen) {
                build_records_screen();
                s_session.phase_deadline_us = now + kRecordsUs;
                show_screen(s_records_screen ? s_records_screen : s_screen);
            } else {
                s_session.phase_deadline_us = 0;
                show_screen(s_screen);
                set_display(true);
            }
        }
    }

    // 展示窗结束就熄灯,省电;记录页到时也熄灯。
    if (s_session.active && now >= s_session.show_deadline_us) set_display(false);
    render();
}

}  // namespace

extern const passport_app_t g_meal_app = {
    .id = APP_ID_MEAL,
    // 卡片标题只能用 ui_font_20 里已有的字形(20px 子集没有"吃饭"两个字,
    // 补字形要用开发机上的 lv_font_conv 重新生成 main/fonts/ui_font_20.c)。
    // 所以卡片叫"计时提醒",应用内页标题仍是"吃饭计时"(16px 正文有这两个字)。
    .name = "计时提醒",
    .en_name = "MEAL",
    .desc = "午/晚饭\n计时与催促",
    .tag = "TIMER",
    .theme_color = 0x7AC7A6,
    .init = nullptr,
    .start = start,
    .stop = stop,
    .on_key = on_key,
    .on_back = on_back,
};

extern "C" bool meal_on_wake(void) {
    int32_t tod = 0;
    int wday = 0;
    if (!local_now(&tod, &wday)) return false;
    if (!meal_in_window(tod, wday)) return false;
    s_pending_begin = true;
    ESP_LOGI(kTag, "auto-enter at %02d:%02d:%02d", (int)(tod / 3600), (int)(tod % 3600 / 60),
             (int)(tod % 60));
    return true;
}

extern "C" void meal_cancel_pending(void) { s_pending_begin = false; }
