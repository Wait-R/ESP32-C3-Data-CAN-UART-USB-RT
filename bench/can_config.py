"""Dual M06 configuration regression. All I/O uses the identified Rig and its recovery guard."""
from dataclasses import replace
import struct

import hwlib as H


def _quiet(rig, seconds=0.12):
    rig.check(rig.capture(seconds) == [([], []), ([], [])], "出现旧业务、重复帧或非预期回执")


def _check_switch_counts(rig, side, start, end, name, changed):
    counts = {k: v for k, v in H.can_stats_delta(start, end).named.items() if v}
    rig.log.info("CAN 切换窗口", operation=name, side=side, before=start.named,
                 after=end.named, counts=counts)
    # Only a real controller switch may disturb the other endpoint.
    allowed = {"format_error"} if changed else set()
    rig.check(not counts.keys() - allowed, f"{side} 切换期间异常增量 {counts}")


def check_transition(rig, before, name, changed):
    after = rig.counters()
    for side, start, end in zip("AB", before, after):
        _check_switch_counts(rig, side, start, end, name, changed)
    _quiet(rig)
    rig.compare_stats(after, [{}, {}])


def switch(rig, i, **fields):
    original = rig.current[i]
    target = replace(original, **fields)
    before = rig.counters()
    rig.apply(i, target)
    check_transition(rig, before, f"{'AB'[i]} {target.can} listen={target.listen}", original != target)


def _read(rig, i):
    snap = rig.read(i).local
    rig.check(snap.cfg == rig.current[i], "外部配置已变化，停止测试")
    rig.check_local(i, snap)
    rig.log.info("配置操作快照", side="AB"[i], errors=snap.errors, drops=snap.drops,
                 temp_c=snap.temp, generation=snap.generation)
    return snap.errors, snap.drops


def _snapshot_pair(rig):
    result = []
    for i, port in enumerate(rig.ports):
        with rig.session(port):
            result.append(_read(rig, i))
    return result


def _ordinary(rig, cycles):
    initial = rig.counters()
    expected = _snapshot_pair(rig)
    rig.compare_stats(initial, [{}, {}])
    for i, port in enumerate(rig.ports):
        original = rig.current[i]
        for op in ("读取", "同值保存"):
            for n in range(cycles):
                start = rig.counters()
                if op == "读取":
                    with rig.session(port):
                        rig.check(_read(rig, i) == expected[i], "读取时累计错误或丢弃增加")
                else:
                    # Bypass the normal no-op optimization. Never bypass identity,
                    # generation, read-back or configuration recovery checks.
                    rig.apply(i, original, force=True)
                _quiet(rig, 0.05)
                rig.compare_stats(start, [{}, {}])
                rig.log.info("普通配置窗口", operation=op, side="AB"[i], cycle=n + 1)
        name = "C3Link-test" if original.name != "C3Link-test" else "C3Link-test2"
        for edit in (dict(name=name), dict(led=(original.led + 1) % 101)):
            for cfg in (replace(original, **edit), original):
                start = rig.counters()
                rig.apply(i, cfg)
                _quiet(rig)
                rig.compare_stats(start, [{}, {}])
    rig.check(_snapshot_pair(rig) == expected, "普通配置期间累计错误或丢弃增加")
    rig.compare_stats(initial, [{}, {}])
    rig.log.pass_("两端读取、同值 APPLY、设备名称和亮度修改及恢复", cycles=cycles)


def _isolation(rig, dst):
    src = 1 - dst
    rig.can_send(src, [H.CanFrame(0x301, bytes([src]))])
    start = rig.counters()
    sender = rig.ports[src]
    with rig.session(rig.ports[dst]):
        _read(rig, dst)
        for seq in range(100):
            frame = H.CanFrame(0x302, struct.pack("<BI", src, seq))
            ticket = sender.send_can(frame, receipt=True)
            receipt = sender.wait_can_receipt(ticket)
            rig.check(receipt.code == 0, f"暂停期间对端未应答，序号 {seq}，结果 {receipt.code}")
        _quiet(rig)
    _quiet(rig, 0.25)
    counts = [{}, {}]
    counts[src] = dict(submitted=100, tx_ok=100)
    rig.compare_stats(start, counts)
    rig.can_send(src, [H.CanFrame(0x304, bytes([src]))])
    counts[src] = dict(submitted=101, tx_ok=101)
    counts[dst] = dict(received=1)
    rig.compare_stats(start, counts)
    rig.log.pass_("配置期间应答但不交付、退出无重放、首帧正确", paused="AB"[dst], sent=100)


def _probe(rig):
    before = rig.counters()
    for i in (0, 1):
        rig.can_send(i, [H.CanFrame(0x310 + i, bytes([i]))])
    rig.compare_stats(before, [dict(submitted=1, tx_ok=1, received=1)] * 2)


def _m05_round_trip(rig, dst):
    # Isolated two-node bus only. Never send type 33/35 to M05 (UART payload).
    src = 1 - dst
    sender = rig.ports[src]
    original = rig.current[dst]
    start = rig.counters()
    rig.apply(dst, replace(original, mode=5))
    before = sender.read_can_stats()
    _check_switch_counts(rig, "AB"[src], start[src], before, f"{'AB'[dst]} M06→M05", True)
    _quiet(rig)
    rig.can_send(src, [H.CanFrame(0x330 + src, b"M05")], status=1)
    after = sender.read_can_stats()
    counts = {k: v for k, v in H.can_stats_delta(before, after).named.items() if v}
    rig.log.info("M05 单次无 ACK 探针", sender="AB"[src], inactive="AB"[dst], counts=counts)
    rig.check(counts == dict(submitted=1, tx_fail=1, ack_error=1),
              f"M05 探针应仅发生一次无 ACK 发送失败，实际 {counts}")
    # The sender's first switch and probe were checked separately. The
    # inactive board's counts must still span the entire round trip.
    start[src] = after
    rig.apply(dst, original)
    check_transition(rig, start, f"{'AB'[dst]} M06/M05/M06", True)
    _probe(rig)


def run_can_config(rig, cycles):
    rig.check(1 <= cycles <= 100, "配置测试轮数无效")
    for snap in rig.baseline:
        rig.check(snap.fw_version >= (2, 2, 1) and snap.cfg.can == 500000 and not snap.cfg.listen,
                  "can-config 要求两端 2.2.1 或更新的 2.2.x、M06 500 kbit/s 正常收发")
    _ordinary(rig, cycles)
    for dst in (0, 1):
        _isolation(rig, dst)
    for rate in (250000, 500000):
        for i in (0, 1):
            switch(rig, i, can=rate)
        _probe(rig)
    for i in (0, 1):
        switch(rig, i, listen=1)
        # Local rejection is safe here. The five no-ACK probes belong to 'can'.
        start = rig.counters()
        rig.can_send(i, [H.CanFrame(0x320, b"reject")], status=2)
        expected = [{}, {}]
        expected[i] = dict(tx_lost=1)
        rig.compare_stats(start, expected)
        switch(rig, i, listen=0)
        _probe(rig)
        _m05_round_trip(rig, i)
    rig.log.pass_("切换速率、只监听、M05 后恢复双向业务")
