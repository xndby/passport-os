#pragma once

#include "apps/app_base.h"

#ifdef __cplusplus
extern "C" {
#endif

// 初始化应用注册表
void app_registry_init(void);

// 获取应用数量（不含 Launcher）
size_t app_registry_get_count(void);

// 获取指定索引的应用描述
const passport_app_t *app_registry_get_by_index(size_t index);

// 替换注册表的应用清单(传 NULL/0 恢复固件内置清单)。
// 宿主测试用它换回完整应用集,使注册表机制的覆盖不随产品裁剪消失。
// 必须在 app_registry_init() 之前调用。
void app_registry_set_app_list(const passport_app_t *const *apps, size_t count);

// 获取指定 ID 的应用描述
const passport_app_t *app_registry_get_by_id(passport_app_id_t id);

// 获取当前处于前台激活的应用 ID
passport_app_id_t app_registry_get_active(void);
// True while another navigation is already retiring or starting an app.
bool app_registry_switch_pending(void);

// 开机时调用一次:若上次是为进入重型应用而软重启,返回该应用 ID(否则
// APP_ID_COUNT)。记录读后即清除。
passport_app_id_t app_registry_take_clean_launch(void);

// 切换前台应用（若传入 APP_ID_LAUNCHER 则返回主菜单）
void app_registry_switch_to(passport_app_id_t id);
// 只登记目标，由 input 任务在下一轮执行。sys_mon（2.5 KB）、LVGL 回调、LVGL
// 定时器这类小栈上下文必须走这条，绝不能直接调 app_registry_switch_to()：
// 它会同步 stop 旧 App、可能触发 clean_launch 软重启、再建整棵 LVGL 树。
void app_registry_request_switch(passport_app_id_t id);
// Run from the input task's full-size stack, never from sys_mon or LVGL.
void app_registry_process_pending_switch(void);
// Phone setup's background completion must not override a user shortcut.
void app_registry_complete_setup(void);

// 全局按键统一分发（双击 OK 打开小智、长按返回与熄屏唤醒保护）
void app_registry_dispatch_key(uint8_t btn, app_btn_event_t event, uint16_t mv);

// 深睡唤醒专用:吞掉紧接着的那一次 UP 长按。
// 用户按住 UP 开机时,手指往往还压着 2-3 s;按键驱动初始化后会把这段残留
// 按压判成"UP 长按"(首页的上传/配网手势),开机就直接跳进配网页。
// 由 power_boot_check() 在"确认开机且键仍按着"时登记一次。
void app_registry_swallow_next_up_long(void);

// 由系统心跳调用；统一处理跨 App 的息屏，不额外创建常驻任务。
void app_registry_tick(void);
void app_registry_set_screen_timeout(uint16_t seconds);
uint16_t app_registry_get_screen_timeout(void);
bool app_registry_screen_is_on(void);
// 屏幕熄灭是否已持续至少 seconds 秒。深睡层用它判断"真的没人用了"。
// 亮着、或者刚熄不到这个时长,一律返回 false。
bool app_registry_screen_off_for(uint32_t seconds);
// 前台应用进入"暗屏待命"：背光 0 + 面板 DISPOFF/SLPIN + LVGL 心跳放慢到 1 s +
// 交还 PM 锁。这样两次提醒之间的空档里芯片能进 light sleep（原来只关背光，
// 面板仍在上电扫描、CPU 全速、LVGL 100~200 ms 心跳空转，实测白烧十几 mA）。
// 保持逻辑屏幕"亮着"，所以按键仍由应用自己处理，不会走注册表的唤醒/切换分支。
// 'Z' 打开时不还锁（串口验收需要控制台）。只对前台应用有效；切走时注册表会强制恢复。
void app_registry_enter_idle_display(void);
// 退出暗屏待命：面板 DISPON（内含 120 ms 稳定等待）+ 背光 + 恢复原心跳周期 + 拿回 PM 锁。
// 幂等，没进入过时什么也不做。调用方持不持 LVGL 锁都可以（锁可递归）。
void app_registry_leave_idle_display(void);
// 当前是否处于暗屏待命。应用用它判断"要不要点亮"，不要自己再存一份镜像状态
// —— 进入/退出都可能因为拿不到 LVGL 锁而失败，镜像会永久失步。
bool app_registry_is_display_idle(void);
// 只有启动器/主屏/番茄/吃饭/设置/上学提醒这些明确不需要网络的页面返回 false，
// 认不出的 app 一律按"在用网"处理 —— 宁可不关，也别把人家正在关联的连接掐了。
bool app_registry_active_uses_wifi(void);
// Screen off and the foreground app is not streaming (radio/music/voice/Xiaozhi/
// Muse): background polling may slow down without anyone noticing.
bool app_registry_background_idle(void);
void app_registry_log_display_state(void);

// 活动(app 活动)续期:非按键驱动的应用(如声控游戏)在持续运行时调用,
// 抑制息屏计时。只刷新计时,不会点亮已熄灭的屏幕。
void app_registry_keep_awake(void);
// Caller holds LVGL lock. Wake without switching apps; false during handoff.
bool app_registry_wake_for_notice(void);
// Caller holds LVGL lock. Never wait for the lifecycle lock or seize audio.
bool app_registry_sound_notice(void);

// 诊断用:熄屏时不释放 PM 锁,让芯片不进 light sleep。
// 本机 CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y + CONFIG_PM_ENABLE=y,面板一睡
// USB-Serial/JTAG 就跟着停摆,串口调试(包括模拟按键唤醒)全部失联——
// 真机验收"早上按键唤醒"时必须先打开这个开关,按电源键以外没有别的办法。
void app_registry_set_pm_hold(bool on);

#ifdef __cplusplus
}
#endif
