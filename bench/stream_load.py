"""Paced transparent M05/M03 echo. Configuration recovery belongs to Rig.run."""

from dataclasses import replace
import random
import time

import hwlib as H


def _observe(rig, i, wireless):
    """Read after LEAVE so a saved profile cannot stand in for an applied one."""
    with rig.session(rig.ports[i]):
        snaps = rig.read(i, paired=wireless)
        if [s.cfg for s in snaps] != (rig.current if wireless else [rig.current[i]]):
            raise RuntimeError("持续回环前后配置与预期不符")
        if any(s.temp_alarm or s.hot or s.pairing for s in snaps):
            raise RuntimeError("温度或配对状态异常")
        if wireless:
            rig.check_profiles(1)
        elif snaps.local.radio_on is not False:
            raise RuntimeError("M05 射频未关闭")
        return list(snaps)


def _transfer(port, seconds, rate, log, side):
    # The desktop file sender uses 40 blocks/s. Different blocks detect a
    # complete block lost and another repeated, even when lengths still agree.
    rng = random.Random(0xC310 + ord(side))
    chunk = rate // 40
    goal = seconds * rate
    pending = bytearray()
    sent = received = matched = 0
    if port.data or port.parser.pending or port.can_in or port.receipts or port.stats or port.replies:
        raise RuntimeError("持续回环开始时有未处理数据")
    port.set_wire_mode("raw", parse=False)
    start = due = last_write = last_read = time.monotonic()
    try:
        while True:
            now = time.monotonic()
            if port.serial.in_waiting:
                port.poll()
                data = port.take_data()
                if data:
                    received += len(data)
                    last_read = time.monotonic()
                    expected = pending[:len(data)]
                    if data != expected:
                        n = H.first_diff(expected, data)
                        matched += n
                        want = f"{expected[n]:02X}" if n < len(expected) else "无后续字节"
                        raise RuntimeError(f"{side} 字节偏移 {matched}，预期 {want}，收到 {data[n]:02X}")
                    matched += len(data)
                    del pending[:len(data)]
                    continue
            if sent == goal:
                if not pending and now >= max(start + seconds, last_read) + 0.25:
                    break
                if pending and now - last_write >= 2:
                    raise TimeoutError(f"{side} 回环尾部缺失，首个缺失字节偏移 {matched}")
            elif sent - matched >= rate:
                raise TimeoutError(f"{side} 已积压一秒数据，停止发送，已匹配 {matched} 字节")
            elif now - start > seconds / 0.95:
                raise TimeoutError(f"{side} 主机发送超时，已提交 {sent}/{goal} 字节")
            elif now >= due:
                # Exclude the first protocol sync byte even across USB writes.
                block = rng.randbytes(chunk).replace(H.MAGIC[:1], b"\x00")
                port.send_bytes(block)
                pending.extend(block)
                sent += len(block)
                last_write = time.monotonic()
                # Tolerate coarse host timers but never issue a burst of missed writes.
                due = max(due + 0.025, now + 0.0125)
                continue
            time.sleep(0.001)
    finally:
        port.set_wire_mode("none")
        # Include the nominal pacing interval and any late echo, never the
        # quiet observation tail. An early failure uses its actual elapsed time.
        end = max(last_read, last_write)
        duration = (max(seconds, end - start) if matched == goal
                    else max(1e-6, time.monotonic() - start))
        effective = matched / duration
        log.info("持续回环采样", side=side, target_Bps=rate, target_bytes=goal,
                 sent=sent, received=received, matched=matched, seconds=seconds,
                 last_write_s=round(last_write - start, 6), last_read_s=round(last_read - start, 6),
                 measured_s=round(duration, 6), effective_Bps=round(effective, 2),
                 target_met=received == matched == goal and effective >= rate)
    if last_write - start > seconds / 0.95:
        raise RuntimeError(f"{side} 主机提交速率不足目标的 95%")
    if effective < rate * 0.95:
        raise RuntimeError(f"{side} 回环吞吐不足目标的 95%，实测 {effective:.1f} B/s")


def run_stream_load(rig, seconds, *, wireless=False):
    """Run only after prepare('uart') or prepare('radio'), under Rig.restore."""
    if type(seconds) is not int or not 1 <= seconds <= 600:
        raise ValueError("每端持续时间必须是 1 至 600 的整数秒")
    baud, rate = (115200, 10000) if wireless else (921600, 80000)
    if wireless:
        for i in (1, 0):
            rig.apply(i, replace(rig.current[i], mode=3, usb_end=1-i, packet=0,
                                 radio=1, reliable=1, baud=baud, bits=8, parity=0, stop=1))
        time.sleep(2)
    for i in ((0,) if wireless else (0, 1)):
        if not wireless:
            rig.apply(i, replace(rig.current[i], mode=5, reliable=1, packet=0,
                                 baud=baud, bits=8, parity=0, stop=1))
        before = _observe(rig, i, wireless)
        _transfer(rig.ports[i], seconds, rate, rig.log, "AB"[i])
        after = _observe(rig, i, wireless)
        for j, (a, b) in enumerate(zip(before, after)):
            side = "AB"[i + j]
            if b.uptime < a.uptime:
                raise RuntimeError(f"{side} 设备运行时间回退")
            changed = {k: (getattr(b, k) - getattr(a, k)) & 0xffffffff
                       for k in ("drops", "errors", "disconnects", "retry")}
            rig.log.info("持续回环设备状态", side=side, temp_before=a.temp, temp_after=b.temp, **changed)
            if changed["drops"] or changed["errors"] or changed["disconnects"]:
                raise RuntimeError(f"{side} 持续回环出现丢弃、接口错误或断线")
        rig.log.pass_("M03 无线持续回环" if wireless else "M05 本机持续回环",
                      side="AB"[i], baud=baud, reliable=rig.current[i].reliable, target_Bps=rate)
