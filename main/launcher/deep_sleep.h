// main/launcher/deep_sleep.h —— 定时深睡的执行层。
//
// 设计见 151 工作仓 firmware/deep-sleep-design.md 与 deep-sleep-impl-plan.md。
// 这个头文件只暴露"谁在什么上下文里调什么",实现里的硬约束写在 deep_sleep.cc。
#pragma once

// 这个模块只有 C++ 实现,不提供 C 链接 —— 加 extern "C" 反而会让定义端
// (deep_sleep.cc)与声明端的链接名不一致。
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    // 正常启动(上电、按键、或者刚从失败里恢复)。
    DEEP_BOOT_NONE = 0,
    // RTC 定时器把我叫醒,但还没到计划点 → 立刻接着睡。
    DEEP_BOOT_CONTINUE,
    // 到了计划点。定时深睡的唯一业务目标是工作日 06:30 的上学提醒(ADR-008),
    // 所以这时 deep_sleep_take_school_hint() 可能返回 true。
    DEEP_BOOT_WOKE_TARGET,
} deep_boot_t;

// 必须是 app_main 的第一件事(在 BSP/LVGL/NVS 初始化之前)。
// 它会消费上一次深睡留下的失败位图与漂移,决定"接着睡"还是"正常启动"。
deep_boot_t deep_sleep_boot(void);

// 取出"定时唤醒是为了进上学提醒"的提示(读后清除)。要在 app_registry_init()
// 之后调 —— 那时才能切应用。
bool deep_sleep_take_school_hint(void);

// 误触唤醒后回睡时,要不要保留 RTC 定时唤醒。
// 上次是用户主动关机(timed=false)就返回 false —— 不能把用户关掉的机器
// 偷偷挂上 06:30 的定时唤醒。
bool deep_sleep_keep_timer_on_bump(void);

// NVS 就绪后调一次,把启动期攒下的审计记录落盘。
// deep_sleep_boot() 跑在 nvs_flash_init() 之前,不能直接写 Flash。
void deep_sleep_flush_audit(void);

// 系统心跳(1 Hz,跑在 2.5 KB 栈的 sys_mon 上)调:只做纯算术判定 + 置标志。
// 绝不能在这里入睡 —— 见下面 deep_sleep_process()。
void deep_sleep_request(void);

// input 任务(9 KB 栈)调:真正执行入睡。没请求时立即返回。
// 入睡要跑 esp_wifi_stop()、6 个 BSP 端口(含 I2C 事务、codec 删除、SPI、NVS 写)
// 和 esp_deep_sleep_start(),2.5 KB 栈上必然溢出。
void deep_sleep_process(void);

// 唯一入口。成功即睡到重启,不会返回。timed=false 表示"关机式深睡"(长按关机、
// 电池耗尽),只挂 GPIO 唤醒;timed=true 时由 sleep_schedule_plan() 现算并挂 RTC timer。
void power_enter_deep_sleep(const char *reason, bool timed) __attribute__((noreturn));

// 分段续睡:按 RTC_NOINIT 里已存的计划点算下一段。返回 true 表示"已睡下去"
// (实际上不会返回);false 表示睡不了,调用方应继续正常启动。
bool power_continue_deep_sleep(void);

// 串口 'i':打印闸门状态 + 审计环。'y':跑一遍 6 个端口再重启(第 2 步验收)。
// 'Y':清掉 fail_streak 与审计环(手动恢复)。
void deep_sleep_log_state(void);
void deep_sleep_port_selftest(void) __attribute__((noreturn));
// 串口 'n':真睡 N 秒再自己醒,用来验"能不能睡着 / 能不能自己醒 / 漂多少"。
void deep_sleep_timed_selftest(uint32_t seconds) __attribute__((noreturn));
void deep_sleep_clear_faults(void);
