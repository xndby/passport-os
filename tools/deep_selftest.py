#!/usr/bin/env python3
"""深睡定时自检：让设备睡 N 秒，由 RTC timer 叫醒，再回到桌面。

用法：
    python tools/deep_selftest.py                 # 默认 COM5、5 秒
    python tools/deep_selftest.py -p COM7 -s 8    # 换口 / 换时长

它做的事（全程不用手动按键）：
    1. 连串口，先发 'i' 记一条基线；
    2. 发 'n'，设备进入 timed 深睡（串口会断开 —— USB-JTAG 在深睡时掉电，正常）；
    3. 等它被 timer 叫醒、重新枚举串口，抓启动日志；
    4. 等它启动完，再发一次 'i'，把审计环和 streak 打出来。

判据：
    - 日志里出现 `timer self-test done:` → 醒来直接回桌面（P1-1 修复生效）。
      没有这行、设备一路睡到下一个计划点 → 老 bug：自检被当成"无计划点"续睡。
    - 审计环里最新一条是 `wake=timer` 且 drift 在 ±2 s 内 → 确实由 RTC timer
      叫醒、且 RTC 走得准。
    - streak 没有增长 → 自检没被算成"漂移异常"。

关于 cause/reset：重新打开串口会拉 DTR/RTS 让芯片软复位一次，`last_cause`
会被覆盖成 0/11，所以**不用它做判据**，改看审计环（存在 NVS 里，复位不丢）。

退出码：0 = 全通过，1 = 有判据没过，2 = 串口/参数问题。
"""

import argparse
import re
import sys
import time

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    sys.exit("需要 pyserial：python -m pip install pyserial")

WAKE_TIMEOUT = 60.0     # 从发 'n' 到串口重新枚举，最多等这么久
SETTLE_AFTER_WAKE = 6.0  # 串口回来后等它把桌面起起来、审计落盘


def ports_hint():
    found = [p.device for p in list_ports.comports()]
    return "、".join(found) if found else "（没找到任何串口）"


def open_port(name):
    return serial.Serial(name, 115200, timeout=0.2)


def drain(port, seconds):
    buf = []
    end = time.time() + seconds
    while time.time() < end:
        try:
            data = port.read(4096)
        except Exception:
            break
        if data:
            buf.append(data)
    return b"".join(buf).decode("utf-8", "replace")


def send(port, text):
    port.write(text.encode())
    port.flush()


def find_line(text, needle):
    for line in text.splitlines():
        if needle in line:
            return line.strip()
    return None


def read_until_disconnect(port, timeout):
    """读到串口断掉为止。返回 (日志, 是否断过)。"""
    log = []
    end = time.time() + timeout
    while time.time() < end:
        try:
            data = port.read(4096)
        except Exception:
            return b"".join(log).decode("utf-8", "replace"), True
        if data:
            log.append(data)
    return b"".join(log).decode("utf-8", "replace"), False


def wait_reopen(name, timeout):
    """等串口重新枚举，超时返回 None。"""
    end = time.time() + timeout
    while time.time() < end:
        time.sleep(0.5)
        try:
            return open_port(name)
        except Exception:
            continue
    return None


def main():
    ap = argparse.ArgumentParser(description="深睡定时自检（睡下 → timer 叫醒 → 回桌面）")
    ap.add_argument("-p", "--port", default="COM5", help="串口名，默认 COM5")
    ap.add_argument("-s", "--seconds", type=int, default=5, help="睡多久，默认 5 秒")
    ap.add_argument("--dump", action="store_true", help="把抓到的原始日志全打出来")
    args = ap.parse_args()

    try:
        port = open_port(args.port)
    except Exception as exc:
        print(f"打不开 {args.port}：{exc}")
        print(f"当前串口：{ports_hint()}")
        return 2

    print(f"=== 深睡定时自检（{args.port}，睡 {args.seconds} 秒）===")

    time.sleep(0.5)
    send(port, "i")
    before = drain(port, 1.5)
    print(f"  基线：{find_line(before, 'streak=') or '（没读到，设备可能还在启动）'}")

    print("  · 发 'n'，让设备睡下")
    send(port, "n")
    # 先把睡下去的确认行抓下来：真正入睡后串口马上断，不在这儿读就抓不到
    # 'timed self-test: sleeping'，结果里那条永远是"否"。
    head = drain(port, 0.4)

    wake_log, dropped = read_until_disconnect(port, WAKE_TIMEOUT)
    wake_log = head + wake_log
    try:
        port.close()
    except Exception:
        pass

    if not dropped:
        print("  ! 串口一直没断：设备没真睡下去（被闸门挡住，或 'n' 没收到）")
        if args.dump:
            print(wake_log)
        return 1

    print("  · 串口断了（设备真的进深睡），等它被 timer 叫醒…")
    port = wait_reopen(args.port, WAKE_TIMEOUT)
    if port is None:
        print(f"  ! {WAKE_TIMEOUT:.0f} 秒内串口没回来：设备没被唤醒，或插的是另一路 USB")
        return 1

    print("  · 串口回来了，等启动完成")
    boot = drain(port, SETTLE_AFTER_WAKE)

    send(port, "i")
    after = drain(port, 2.5)
    port.close()

    full = wake_log + "\n" + boot + "\n" + after
    selftest_done = find_line(full, "timer self-test done")
    slept = "timed self-test: sleeping" in full
    wake_line = find_line(after, "last wake:")
    streak_line = find_line(after, "streak=")

    # 审计环最新一条：'[0] wake=timer drift=   +5s fail=0x00 target=0'
    newest = None
    for line in after.splitlines():
        if "[0] wake=" in line:
            newest = line.strip()
            break

    drift = None
    newest_kind = None
    if newest:
        m = re.search(r"wake=(\w+)", newest)
        if m:
            newest_kind = m.group(1)
        m = re.search(r"drift=\s*([+-]?\d+)s", newest)
        if m:
            drift = int(m.group(1))

    print("\n--- 结果 ---")
    print(f"  进入 timed 深睡      : {'是' if slept else '否（没抓到那行，可能启动太快）'}")
    print(f"  深睡期间串口断开     : {'是' if dropped else '否'}")
    print(f"  审计环最新一条       : {newest or '（没读到）'}")
    if wake_line:
        print(f"  {wake_line}")
    if streak_line:
        print(f"  {streak_line}")

    ok = True

    def check(cond, good, bad):
        nonlocal ok
        print(f"  [{'PASS' if cond else 'FAIL'}] {good if cond else bad}")
        if not cond:
            ok = False

    check(dropped, "深睡期间串口断开（真睡了）", "串口没断：没真睡下去")
    check(selftest_done is not None,
          "醒来直接回桌面（P1-1 生效）",
          "没有 'timer self-test done'：自检又被当成无计划点续睡")
    if newest_kind:
        check(newest_kind == "timer",
              "审计环记的是 timer 唤醒",
              f"审计环记的是 {newest_kind}，不是 timer")
    if drift is not None:
        check(abs(drift) <= 2,
              f"RTC 漂移 {drift:+d} s，在 ±2 s 内",
              f"RTC 漂移 {drift:+d} s，超出 ±2 s")
    if streak_line:
        m = re.search(r"streak=(\d+)", streak_line)
        if m:
            check(int(m.group(1)) == 0,
                  "streak 仍为 0（自检没被算成漂移异常）",
                  f"streak={m.group(1)}，自检被记成了漂移异常")

    if args.dump:
        print("\n--- 原始日志 ---")
        print(full)

    print(f"\n=== {'全部通过' if ok else '有判据没过'} ===")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
