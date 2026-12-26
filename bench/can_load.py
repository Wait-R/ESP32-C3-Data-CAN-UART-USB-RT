"""M06 双向负载。时间戳来自主机，不能用来测量总线上的帧间隔。"""

from dataclasses import dataclass
from can_config import switch
import os
import struct
import time

import hwlib as H


def _frame(side, index):
    payload = struct.pack("<4sI", (b"A->B", b"B->A")[side], index)
    return H.CanFrame((0x321, 0x18FF0052)[side], payload, ext=bool(side))


def _ticket(side, index):
    # Disjoint even/odd ranges detect swapped receipts. The backlog limit keeps
    # reuse after 32,767 frames well outside the window of outstanding tickets.
    return 1 + side + 2 * (index % 32767)


@dataclass
class _Traffic:
    sent: int = 0
    receipts: int = 0
    received: int = 0


def _read(ports, traffic):
    for side, port in enumerate(ports):
        # An empty Port.poll() sleeps, which can consume an entire 5 ms slot.
        port.read_available()
        here, other = traffic[side], traffic[1-side]
        label = "AB"[side]
        if port.data or port.replies or port.stats:
            raise RuntimeError(f"{label} 收到意外数据")
        for receipt in port.drain_can_receipts():
            ticket = _ticket(side, here.receipts)
            if here.receipts >= here.sent or receipt.seq != ticket or not receipt.ok:
                raise RuntimeError(f"{label} 回执异常，期望 {ticket}/00，"
                                   f"收到 {receipt.seq}/{receipt.code:02X}")
            here.receipts += 1
        for frame in port.drain_can_frames():
            expected = _frame(1-side, here.received)
            if (here.received >= other.sent or frame.seq or
                    frame.wire_key != expected.wire_key):
                raise RuntimeError(f"{label} 接收异常，期望 {expected}，收到 {frame}")
            here.received += 1


def _spin_until(deadline):
    """Busy-wait the rest of the slot; the virtual clock uses its own spin hook."""
    fake_spin = getattr(time, "spin_until", None)
    if fake_spin is not None:
        fake_spin(deadline)
        return
    while time.perf_counter() < deadline:
        pass


def _boost_host_priority():
    """Make the opt-in precise host less likely to be preempted on Windows."""
    if os.name != "nt":
        return {}, None
    state = None
    try:
        import ctypes
        from ctypes import wintypes
        k = ctypes.windll.kernel32
        k.GetCurrentProcess.restype = wintypes.HANDLE
        k.GetCurrentThread.restype = wintypes.HANDLE
        k.SetPriorityClass.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        k.SetPriorityClass.restype = wintypes.BOOL
        k.GetPriorityClass.argtypes = [wintypes.HANDLE]
        k.GetPriorityClass.restype = wintypes.DWORD
        k.SetThreadPriority.argtypes = [wintypes.HANDLE, ctypes.c_int]
        k.SetThreadPriority.restype = wintypes.BOOL
        k.GetThreadPriority.argtypes = [wintypes.HANDLE]
        k.GetThreadPriority.restype = ctypes.c_int
        process, thread = k.GetCurrentProcess(), k.GetCurrentThread()
        old_class = k.GetPriorityClass(process)
        old_priority = k.GetThreadPriority(thread)
        if not old_class or old_priority == 0x7fffffff:  # THREAD_PRIORITY_ERROR_RETURN
            return {"priority_error": "无法读取原始优先级，跳过调整"}, None
        state = (process, thread, old_class, old_priority)
        high_ok = bool(k.SetPriorityClass(process, 0x80))  # HIGH_PRIORITY_CLASS
        critical_ok = bool(k.SetThreadPriority(thread, 15))  # TIME_CRITICAL
        info = {"priority_class": hex(k.GetPriorityClass(process)),
                "thread_priority": k.GetThreadPriority(thread),
                "high_priority_ok": high_ok, "time_critical_ok": critical_ok}
        return info, state
    except (Exception, KeyboardInterrupt) as exc:
        info = {"priority_error": f"{type(exc).__name__}: {exc}"}
        if state is not None:
            info["priority_restore_ok"] = _restore_host_priority(state)
        if isinstance(exc, KeyboardInterrupt):
            raise
        return info, None


def _restore_host_priority(state):
    if state is None:
        return
    try:
        import ctypes
        k = ctypes.windll.kernel32
        process, thread, old_class, old_priority = state
        try:
            process_ok = k.SetPriorityClass(process, old_class)
        finally:
            thread_ok = k.SetThreadPriority(thread, old_priority)
        return bool(process_ok and thread_ok)
    except Exception:
        return False


def _until(ports, traffic, deadline, *, precise=False):
    # On older Windows/Python pairs monotonic() can tick slower than a slot.
    while True:
        _read(ports, traffic)
        remaining = deadline - time.perf_counter()
        if remaining <= 0:
            return
        if precise:
            _spin_until(deadline)
            return
        time.sleep(min(remaining, 0.002))


def run_can_load(rig, seconds=10, *, precise_host=False):
    """Call inside Rig.run after prepare('can'). The caller restores both boards."""
    if type(seconds) is not int or not 1 <= seconds <= 600:
        raise ValueError("CAN 压测时长须为 1 到 600 的整数秒")
    for i in (0, 1):
        switch(rig, i, mode=6, can=500000, listen=0)
    before = rig.counters()
    count = seconds * 100
    traffic = [_Traffic(), _Traffic()]
    max_delay = max_write = 0.0
    missed = None
    end = None
    boost_info = {"precise_host": precise_host}
    boost_state = None
    start = None
    try:
        if precise_host:
            info, boost_state = _boost_host_priority()
            boost_info.update(info)
        # Loading ctypes and changing priorities are outside the measured window.
        start = time.perf_counter()
        # Offset B by half a period. Never replay missed slots in a burst.
        for slot in range(count * 2):
            index, side = divmod(slot, 2)
            deadline = start + slot * 0.005
            frame = _frame(side, index)
            _until(rig.ports, traffic, deadline, precise=precise_host)
            here, other = traffic[side], traffic[1-side]
            if max(here.sent - here.receipts, here.sent - other.received) >= 100:
                raise RuntimeError(f"{'AB'[side]} 已积压 100 帧，停止发送")
            now = time.perf_counter()
            max_delay = max(max_delay, now - deadline)
            if now >= deadline + 0.005:
                missed = slot
                break
            rig.ports[side].send_can(frame, receipt=True, seq=_ticket(side, index))
            here.sent += 1
            done = time.perf_counter()
            max_write = max(max_write, done - now)
            if done >= deadline + 0.005:
                missed = slot
                break
        if missed is None:
            _until(rig.ports, traffic, start + seconds, precise=precise_host)
        end = time.perf_counter()
        # Both observation windows must poll through their deadlines. A spin
        # only schedules the next TX slot and does not service incoming data.
        _until(rig.ports, traffic, end + 0.4)
        after = rig.counters()
        _until(rig.ports, traffic, time.perf_counter() + 0.1)
        _read(rig.ports, traffic)
        changes = {label: H.can_stats_delta(a, b).named
                   for label, a, b in zip("AB", before, after)}
        rig.log.info("CAN 控制器统计增量", **changes)
        if missed is not None:
            raise RuntimeError(f"主机调度超时，时隙 {missed} 未能在 5 ms 内写完，停止发送")
        for label, port, counts in zip("AB", rig.ports, traffic):
            if port.parser.pending or counts != _Traffic(count, count, count):
                raise RuntimeError(f"{label} 半帧或报文数量异常，期望各 {count}，实测 {counts}")
            changed = {k: v for k, v in changes[label].items() if v}
            if changed != dict(submitted=count, tx_ok=count, received=count):
                raise RuntimeError(f"{label} 控制器统计增量异常 {changed}")
    finally:
        try:
            elapsed = 0 if start is None else (end if end is not None else time.perf_counter()) - start
        finally:
            if boost_state is not None:
                boost_info["priority_restore_ok"] = _restore_host_priority(boost_state)
        rig.log.info("CAN 双向负载主机发送窗口", target_seconds=seconds,
                     elapsed_ms=round(elapsed * 1000, 3), missed_slot=missed,
                     max_delay_ms=round(max_delay * 1000, 3), max_write_ms=round(max_write * 1000, 3),
                     **boost_info,
                     **{label: dict(vars(t), host_fps=round(t.sent / elapsed, 3) if elapsed else None)
                        for label, t in zip("AB", traffic)})
    rig.log.pass_("M06 每端每 10 ms 一帧", bit_s=500000, frames_per_side=count)
