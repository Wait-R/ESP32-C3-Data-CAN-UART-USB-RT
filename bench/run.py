"""C3Link 实机验收。从两台已知身份的 M06 设备开始，结束后恢复各自的配置。"""

import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import fields, replace
from pathlib import Path
import re
import struct
import sys
import time

import hwlib as H

SUITES = ("check", "can", "can-config", "can-load", "uart", "uart-load", "radio", "radio-load")


class CheckFailed(RuntimeError):
    pass


def check(condition, failure):
    if not condition:
        raise CheckFailed(failure)


def normalize_mac(value):
    raw = str(value)
    if not re.fullmatch(r"(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}|[0-9a-fA-F]{12}", raw):
        raise ValueError("需要完整 6 字节单播 MAC")
    text = raw.replace(":", "").replace("-", "")
    if int(text, 16) == 0 or int(text[:2], 16) & 1:
        raise ValueError("需要完整 6 字节单播 MAC")
    return bytes.fromhex(text).hex(":").upper()


def devices_for(macs, devices):
    """只有两个指定序列号都存在且唯一，才允许打开串口。"""
    check(len(macs) == 2 and macs[0] != macs[1], "A、B 必须是两块不同的板")
    matches = {mac: [] for mac in macs}
    for dev in devices:
        if (dev.vid, dev.pid) != (0x303A, 0x1001):
            continue
        try:
            mac = normalize_mac(dev.serial_number)
        except ValueError:
            continue
        if mac in matches:
            matches[mac].append(dev.device)
    check(all(len(ports) == 1 for ports in matches.values()), "缺少目标设备或序列号重复")
    names = [matches[mac][0] for mac in macs]
    check(names[0] != names[1], "两个身份映射到同一个串口")
    return names


@contextmanager
def connect(macs):
    import serial
    from serial.tools.list_ports import comports

    names = devices_for(macs, comports())
    with ExitStack() as cleanup:
        ports = []
        for name in names:
            usb = serial.Serial(port=None, baudrate=115200, timeout=0.01, write_timeout=1)
            usb.port, usb.rts, usb.dtr = name, False, True
            usb.open()
            cleanup.callback(usb.close)
            ports.append(H.Port(usb))
        time.sleep(1.5)
        yield ports


@contextmanager
def session(port):
    # A guest can still be waiting for its peer's release heartbeat.
    for attempt in range(4):
        try:
            port.command(H.CMD_ENTER, H.GATE)
            break
        except H.DeviceError as err:
            if err.code != 6 or attempt == 3:
                raise
            time.sleep(0.4)
    try:
        yield
    finally:
        try:
            port.command(H.CMD_LEAVE)
        finally:
            # Hardware is reconfigured after the LEAVE response (+110 ms).
            # Allow time for peer release and the 450 ms radio shutdown window.
            time.sleep(0.95)


class Rig:
    """索引 0/1 是命令行明确指定的 A/B。每次运行只使用本次采集的配置。"""

    session = staticmethod(session)
    check = staticmethod(check)

    def __init__(self, ports, macs, log):
        self.ports = ports
        self.macs = macs
        self.log = log
        self.baseline = []
        self.current = []
        self.written = [set(), set()]

    def read(self, i, *, paired=False, report=None):
        deadline = time.monotonic() + 8
        while True:
            snaps = H.parse_snapshots(self.ports[i].command(H.CMD_READ))
            if report:
                # Keep the observed values even if identity or state validation fails.
                s = snaps.local
                original = self.baseline[i].cfg
                diff = {f.name: [getattr(original, f.name), getattr(s.cfg, f.name)]
                        for f in fields(original) if getattr(original, f.name) != getattr(s.cfg, f.name)}
                self.log.info(report, side="AB"[i], mac=s.mac, peer=s.peer, firmware=s.fw,
                              generation=s.generation,
                              temp_c=s.temp, peak_c=s.max_temp, flags=s.flag_names,
                              errors=s.errors, drops=s.drops, config_diff=diff,
                              possibly_written=bool(self.written[i]))
            for j, snap in enumerate(snaps):
                idx = i ^ j
                check(snap.mac == self.macs[idx], f"{'AB'[idx]} 设备身份改变")
                # READ overlay: bytes 38..39 are binding generation, not config.
                # Zero only that metadata; every other byte (including the name
                # tail) must still be reproduced exactly by the canonical pack.
                image = snap.raw[:38] + b"\x00\x00" + snap.raw[40:52]
                check(snap.cfg.pack() == image, "参数无法无损重编码")
                if idx < len(self.baseline):
                    original = self.baseline[idx]
                    check((snap.fw, snap.peer) == (original.fw, original.peer), "固件或绑定发生变化")
                    check(snap.generation == original.generation,
                          f"{'AB'[idx]} 绑定代次发生变化（基线 {original.generation}，本次 {snap.generation}）")
            if not paired or (snaps.remote and all(s.synced and s.radio_on for s in snaps)):
                return snaps
            check(time.monotonic() < deadline, "双端未恢复同步")
            time.sleep(0.25)

    def rate_flags(self, label, flags):
        # Only bit 5 is informational. Keep bit 4 (pending), bit 6 (mode
        # mismatch), hardware faults and unknown bits in the strict check.
        if flags & 0x20:
            self.log.info("变更待补确认", side=label, rate_flags=flags)
        return flags & ~0x20

    def check_local(self, i, snap):
        label = "AB"[i]
        check(snap.mode == 6 and snap.config_via_usb and snap.radio_on is False,
              f"{label} 请预先设为 M06，使用原生 USB，等待无线关闭后再试")
        check(snap.temp is not None and not (snap.hot or snap.temp_alarm or snap.pairing),
              f"{label} 温度或配对状态异常")
        status = self.ports[i].command(H.CMD_RATE)
        check(len(status) == 4, f"{label} M06 无线状态长度异常 {status.hex(' ')}")
        active, target, flags, saved = status
        check((active, target, self.rate_flags(label, flags), saved) == (0, 0, 0, snap.cfg.radio),
              f"{label} M06 无线状态、故障标志或预设异常 {status.hex(' ')}")
    def check_history(self, i):
        label = "AB"[i]
        pages = {}
        for kind in H.HISTORY_KINDS:
            data = self.ports[i].command(H.CMD_HISTORY, H.history_request(kind))
            page = H.parse_history_page(data, kind)
            check(page.flags & 1, f"{label} 历史持久化不可用，请核对 2.1 分区表")
            check(not (page.flags & 2), f"{label} 历史存储异常，类别 {kind}")
            pages[kind] = page.records
        boots, lost, seconds = struct.unpack_from("<I4xIQ", pages[H.HISTORY_LIFETIME][0], 4)
        check(boots, f"{label} 启动次数异常")
        self.log.info("历史诊断", side=label, boot_count=boots, lifetime_s=seconds,
                      lost_records=lost, events_page=len(pages[H.HISTORY_EVENTS]),
                      trends_page=len(pages[H.HISTORY_TRENDS]), can_page=len(pages[H.HISTORY_CAN]))

    def prepare(self, suite):
        check(self.macs[0] != self.macs[1], "两端身份重复")
        for i, port in enumerate(self.ports):
            with session(port):
                snap = self.read(i).local
                self.log.info("本次基线", side="AB"[i], port=getattr(port.serial, "port", None),
                              mac=snap.mac, peer=snap.peer, firmware=snap.fw, config=snap.cfg,
                              generation=snap.generation,
                              temp_c=snap.temp, peak_c=snap.max_temp, flags=snap.flag_names,
                              history=snap.history, errors=snap.errors, drops=snap.drops)
                check(snap.fw_version[:2] == (2, 2), "固件版本不支持此测试，请升级两端至 2.2.x")
                self.check_local(i, snap)
                if suite == "check":
                    self.check_history(i)
                self.baseline.append(snap)
                self.current.append(snap.cfg)
            port.set_wire_mode("can")
        if suite == "radio":
            check(all(s.peer == self.macs[1-i] for i, s in enumerate(self.baseline)),
                  "两端必须预先相互绑定")
            check(self.current[0].enc == self.current[1].enc, "两端原始加密开关不同")
        self.log.info("已验证两端身份及基线", firmware=[x.fw for x in self.baseline],
                      can=[x.cfg.can for x in self.baseline],
                      mutual_pair=all(s.peer == self.macs[1-i] for i, s in enumerate(self.baseline)))
        # Save both baselines before any APPLY. Only a final suite PASS means completion.
        if self.log.json_path is not None:
            self.log.save_json()

    def apply(self, i, cfg, peer=None, *, force=False):
        indices = (i,) if peer is None else (i, 1-i)
        desired = (cfg,) if peer is None else (cfg, peer)
        if peer is not None:
            H.validate_dual_pair(cfg, peer)
        payload = b"".join(c.pack() for c in desired)
        with session(self.ports[i]):
            before = self.read(i, paired=peer is not None)
            changed = []
            for j, s, c in zip(indices, before, desired):
                check(self.current[j] == s.cfg, "外部配置已变化，停止测试")
                check(c.enc == s.cfg.enc, "台架不更改加密开关")
                if c != s.cfg or force:
                    changed.append((j, c))
            if changed:
                # A timeout does not guarantee that the APPLY did not persist.
                for j, c in changed:
                    self.written[j] = {self.current[j], c}
                self.ports[i].command(H.CMD_APPLY, payload)
                after = self.read(i, paired=peer is not None)
                for j, s, c in zip(indices, after, desired):
                    check(s.cfg == c, f"{'AB'[j]} 保存后回读不一致")
                    self.current[j] = c
                    if self.written[j]:
                        self.written[j] = {c}
                return after.local
            return before.local

    def restore(self):
        errors = []
        for i, port in enumerate(self.ports):
            try:
                # Recovery gets a fresh parser even when the last transfer was truncated.
                recovery = H.Port(port.serial)
                recovery.seq = port.seq
                self.ports[i] = recovery
                original = self.baseline[i]
                if self.written[i]:
                    with session(recovery):
                        observed = self.read(i, report="恢复前快照").local
                        if observed.cfg != original.cfg:
                            check(observed.cfg in self.written[i], "检测到外部配置，跳过恢复")
                            # APPLY accepts the canonical 52-byte config only. The
                            # original READ generation metadata must never be sent.
                            recovery.command(H.CMD_APPLY, original.cfg.pack())
                            recovered = self.read(i).local
                            check((recovered.cfg, recovered.generation)
                                  == (original.cfg, original.generation), "恢复回读不一致")
                with session(recovery):
                    active = self.read(i, report="结束快照").local
                    check((active.cfg, active.generation) == (original.cfg, original.generation),
                          "结束配置与基线不符，保留外部配置")
                    self.check_local(i, active)
                self.log.info(f"{'AB'[i]} 已确认原配置", temp_c=active.temp, radio_on=active.radio_on)
            except Exception as exc:
                action = "恢复" if self.written[i] else "结束复核"
                errors.append(f"{'AB'[i]} {action}失败，{exc}")
        check(not errors, " / ".join(errors))

    def run(self, suite, seconds=10, *, cycles=10, precise_host=False):
        check(suite in SUITES, "未知测试项目")
        self.prepare(suite.removesuffix("-load"))
        try:
            if suite == "can-config":
                from can_config import run_can_config
                run_can_config(self, cycles)
            elif suite == "can-load":
                from can_load import run_can_load
                run_can_load(self, seconds, precise_host=precise_host)
            elif suite in ("uart-load", "radio-load"):
                from stream_load import run_stream_load
                run_stream_load(self, seconds, wireless=suite == "radio-load")
            elif suite != "check":
                {"can": self.can_matrix, "radio": self.radio_matrix, "uart": self.uart_matrix}[suite]()
            if suite in ("can", "can-config", "can-load"):
                pre_restore = self.counters()
                # Stats reads may also have parsed late frames. Validate the
                # original parsers before recovery creates new ones, even on a short read.
                for label, port in zip("AB", self.ports):
                    port.read_available()
                    check(not (port.parser.pending or port.data or port.replies or port.stats
                               or port.receipts or port.can_in), f"{label} 恢复前仍有半帧或意外数据")
                switched = any((c.can, c.listen) != (s.cfg.can, s.cfg.listen)
                               for c, s in zip(self.current, self.baseline))
        except (Exception, KeyboardInterrupt) as exc:
            self.log.fail("业务测试中断", error=f"{type(exc).__name__} {exc}")
            raise
        finally:
            if suite != "check":
                self.restore()
        if suite in ("can", "can-config", "can-load"):
            from can_config import check_transition
            check_transition(self, pre_restore, "恢复原始配置", switched)
        self.log.pass_(suite)

    def counters(self):
        return [p.read_can_stats() for p in self.ports]

    def compare_stats(self, start, expected):
        for label, a, b, counts in zip("AB", start, self.counters(), expected):
            delta = H.can_stats_delta(a, b)
            changed = {k: v for k, v in delta.named.items() if v}
            self.log.info("CAN 统计增量", side=label, counts=changed)
            check(changed == counts, f"{label} 统计增量 {changed}，预期 {counts}")

    def stats_burst(self):
        # Queue multiple requests in a single USB write to exercise the 2.0.6 FIFO.
        before = self.counters()
        for label, port, initial in zip("AB", self.ports, before):
            tickets = [port._next_seq() for _ in range(16)]
            port.write(b"".join(H.encode_frame(H.TYPE_CAN_STATS, t) for t in tickets))
            end = time.monotonic() + 2.5
            while len(port.stats) < len(tickets) and time.monotonic() < end:
                port.poll()
            rows = port.drain_can_stats()
            check([r.seq for r in rows] == tickets, f"{label} 连续统计回复缺失、重复或乱序")
            check(all(r.named == initial.named for r in rows),
                  f"{label} 空闲连续查询计数发生变化")
        check(self.capture(0.15) == [([], []), ([], [])], "连续统计查询出现额外报文")
        self.log.pass_("M06 两端各 16 次连续统计查询")

    def capture(self, duration):
        end = time.monotonic() + duration
        while time.monotonic() < end:
            for port in self.ports:
                port.poll()
        rows = []
        for port in self.ports:
            check(not (port.parser.pending or port.data or port.replies or port.stats), "半帧或意外数据")
            rows.append((port.drain_can_receipts(), port.drain_can_frames()))
        return rows

    def can_send(self, src, frames, *, status=0):
        sender = self.ports[src]
        tickets = [sender.send_can(f, receipt=True) for f in frames]
        events = self.capture(0.4 if len(frames) > 1 else 0.16)
        src_receipts, src_frames = events[src]
        dst_receipts, dst_frames = events[1-src]
        check(not src_frames and not dst_receipts, "数据帧或回执来自错误端口")
        check([(r.seq, r.code) for r in src_receipts] == [(t, status) for t in tickets],
              f"{'AB'[src]} 回执缺失、重复、乱序或状态不符，期望状态 {status}")
        # A rejected local send (02) and a failed bus send (e.g. no ACK in a
        # two-node bus whose peer is listen-only, 01) must not deliver data.
        expected = [(0, f.wire_key) for f in frames] if status == 0 else []
        check([(f.seq, f.wire_key) for f in dst_frames] == expected,
              "对端 CAN 帧缺失、重复、乱序、序号或内容不符")

    def can_matrix(self):
        from can_config import switch
        for rate in H.CAN_RATES:
            for i in (0, 1):
                switch(self, i, can=rate, listen=0)
            before = self.counters()
            self.can_send(0, [H.CanFrame(0x123, bytes(range(8)))])
            self.can_send(1, [H.CanFrame(0x1ABCDE, bytes(reversed(range(8))), ext=True)])
            self.compare_stats(before, [dict(submitted=1, tx_ok=1, received=1)] * 2)
            self.log.pass_("CAN 双向标准帧与扩展帧", bit_s=rate)

        for i in (0, 1):
            switch(self, i, can=500000)
        self.stats_burst()
        before = self.counters()
        for ext, ident, n in ((False, 0x111, 0), (False, 0x222, 4), (False, 2047, 8),
                              (True, 0x18FF0100, 0), (True, 0x1FFFFFFF, 1), (True, 0x18FF0200, 8)):
            for i in (0, 1):
                self.can_send(i, [H.CanFrame(ident, ext=ext, dlc=n, rtr=True)])
        self.compare_stats(before, [dict(submitted=6, tx_ok=6, received=6)] * 2)
        self.log.pass_("六种 RTR 双向")

        before = self.counters()
        self.can_send(0, [H.CanFrame(0x200+i, bytes([i]) * (i % 9), ext=(i % 3 == 0))
                          for i in range(24)])
        self.compare_stats(before, [dict(submitted=24, tx_ok=24), dict(received=24)])
        self.log.pass_("24 帧突发逐帧有序")

        before = self.counters()
        malformed = [
            struct.pack("<BBI", 4, 0, 0x100), struct.pack("<BBIB", 0, 1, 0x800, 0xAA),
            struct.pack("<BBI", 0, 9, 0x100) + bytes(range(9)),
            struct.pack("<BBIB", 0, 2, 0x100, 1),
            struct.pack("<BBI", 1, 0, 0x20000000), b"\x00\x01",
        ]
        for port in self.ports:
            for body in malformed:
                port.write(H.encode_frame(H.TYPE_CAN_FRAME, port._next_seq(), body))
                check(self.capture(0.1) == [([], []), ([], [])], "非法报文触发了 CAN 输出或回执")
        self.compare_stats(before, [dict(invalid=len(malformed))] * 2)
        self.log.pass_("两端各六类非法输入")

        switch(self, 1, listen=1)
        before = self.counters()
        self.can_send(1, [H.CanFrame(0x5A5, b"reject")], status=2)
        for i in range(5):
            self.can_send(0, [H.CanFrame(0x5A5+i, bytes([i])*6, ext=bool(i % 2))], status=1)
        self.compare_stats(before, [dict(submitted=5, tx_fail=5, ack_error=5),
                                    dict(tx_lost=1, format_error=5)])
        self.log.pass_("仅 B 监听：拒发码 02，A 五次均为 01，B 不交付无 ACK 的帧并计格式错误")

    def check_profiles(self, selected):
        data = self.ports[0].command(H.CMD_RATE)
        check(len(data) == 8, "缺少远端的实际无线状态")
        applied = []
        for label, (active, target, flags, saved) in zip("AB", struct.iter_unpack("<4B", data)):
            ok = (self.rate_flags(label, flags) == 1 and saved == selected
                  and active in (1, 2, 3) and target == active)
            check(ok and (selected == 0 or active == selected),
                  f"{label} 目标档位 {selected} 尚未生效，实际 {active}，"
                  f"尝试档 {target}，已保存 {saved}，标志 0x{flags:02X}")
            applied.append(H.RADIO_NAMES[active])
        return applied

    def echo(self, port, *, packet=False, bits=8, size=4096):
        data = bytes((i * 61 + 5) % (1 << bits) for i in range(size))
        port.set_wire_mode("packet" if packet else "raw", parse=packet)
        try:
            result = port.exchange(data, timeout=4, extra_grace=0.15)
            check(result.ok and not port.parser.pending and not port.replies
                  and not port.can_in and not port.receipts and not port.stats,
                  f"回环失败，首处差异 {result.first_diff}，收到 {result.received_len}/{size}")
        finally:
            port.set_wire_mode("none")

    def radio_matrix(self):
        for i in (1, 0):
            self.apply(i, replace(self.current[i], mode=3, usb_end=1-i, packet=0, radio=1,
                                  reliable=1, bits=8, parity=0, stop=1, baud=115200))
        time.sleep(2)
        a = self.ports[0]
        with session(a):
            self.read(0, paired=True)
        self.echo(a)
        self.log.pass_("M03 透明闭环")

        for profile in H.RADIO_MODES:
            configs = [replace(c, radio=profile, packet=0) for c in self.current]
            self.apply(0, *configs)
            # APPLY saves NVS. Only after LEAVE and a fresh handshake is START meaningful.
            time.sleep(2)
            with session(a):
                snaps = self.read(0, paired=True)
                check([s.cfg for s in snaps] == configs, "生效后两端配置不匹配")
                initial = self.check_profiles(profile)
                a.command(H.CMD_START, bytes([H.TEST_KIND_THROUGHPUT]))
                try:
                    time.sleep(3)
                    running = self.check_profiles(profile)
                    time.sleep(6)
                    result = H.parse_test_result(a.command(H.CMD_TEST))
                    check(result.is_throughput and result.rx > 0 and result.elapsed >= 8500
                          and 0 <= result.tx-result.rx <= 1 and result.bytes_per_second > 0
                          and result.bytes_per_second == result.rx * 900000 // result.elapsed
                          and result.lost == result.retries == result.disconnects == 0,
                          f"吞吐探测异常 {result.to_dict()}")
                finally:
                    a.command(H.CMD_STOP)
                final = self.check_profiles(profile)
            self.log.pass_(H.RADIO_NAMES[profile], active=[initial, running, final],
                           bytes_per_second=result.bytes_per_second, unit="B/s",
                           elapsed_ms=result.elapsed, rx=result.rx, tx=result.tx)
        self.apply(0, replace(self.current[0], packet=1, radio=1),
                   replace(self.current[1], radio=1))
        time.sleep(2)
        with session(a):
            self.read(0, paired=True)
            self.check_profiles(1)
        self.echo(a, packet=True)
        self.log.pass_("M03 封装闭环")

    def uart_echo(self, i, cfg):
        label = "AB"[i]
        before = self.apply(i, cfg)
        size = 129 if cfg.bits == 7 else 4096
        self.echo(self.ports[i], bits=cfg.bits, packet=bool(cfg.packet), size=size)
        with session(self.ports[i]):
            after = self.read(i).local
        check(after.cfg == cfg, f"{label} 回环期间配置改变")
        # Each USB/UART leg counts its payload at ingest and drain. Management
        # frames and packet headers don't count. A USB-only echo has just one leg.
        expected = size * (2 if cfg.mode == 5 else 1)
        rx = (after.rx - before.rx) & 0xffffffff
        tx = (after.tx - before.tx) & 0xffffffff
        check(rx == tx == expected,
              f"{label} M0{cfg.mode} 回环路径异常，业务 RX/TX 增量 {rx}/{tx}，预期各 {expected}")
        return rx, tx

    def uart_matrix(self):
        for i in (0, 1):
            for baud, bits, parity, stop, packet in ((115200, 8, 0, 1, 0), (9600, 7, 2, 2, 0),
                                                    (230400, 8, 2, 1, 0), (460800, 8, 1, 1, 0),
                                                    (921600, 8, 0, 1, 0), (115200, 8, 0, 1, 1)):
                cfg = replace(self.current[i], mode=5, reliable=1, packet=packet, baud=baud, bits=bits,
                              parity=parity, stop=stop)
                rx, tx = self.uart_echo(i, cfg)
                self.log.pass_("M05 回环", side="AB"[i], baud=baud, bits=bits, stop=stop,
                               parity=parity, packet=packet, reliable=cfg.reliable, rx=rx, tx=tx)
            cfg = replace(self.current[i], mode=7, reliable=1, packet=0)
            rx, tx = self.uart_echo(i, cfg)
            self.log.pass_("M07 USB 原路回环", side="AB"[i], reliable=cfg.reliable, rx=rx, tx=tx)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=SUITES)
    parser.add_argument("--seconds", type=int, help="仅用于 -load，1 至 600 秒，默认 10")
    parser.add_argument("--cycles", type=int, help="仅用于 can-config，重复 1 至 100 轮，默认 10")
    parser.add_argument("--precise-host", action="store_true",
                        help="仅用于 can-load：Windows 全时隙忙等并提升进程/线程优先级，不放宽 5 ms 判据")
    parser.add_argument("--mac-a", required=True, type=normalize_mac)
    parser.add_argument("--mac-b", required=True, type=normalize_mac)
    parser.add_argument("--report", type=Path, help="可选的本地 JSON 验收报告")
    args = parser.parse_args(argv)
    if args.cycles is not None and (args.suite != "can-config" or not 1 <= args.cycles <= 100):
        parser.error("--cycles 仅适用于 can-config，范围 1 至 100")
    if args.seconds is not None and (not args.suite.endswith("-load") or not 1 <= args.seconds <= 600):
        parser.error("--seconds 仅适用于 -load 项目，请填 1 至 600 的整数")
    if args.precise_host and args.suite != "can-load":
        parser.error("--precise-host 仅适用于 can-load")
    if args.report and (args.report.suffix.lower() != ".json" or args.report.exists()):
        parser.error("--report 请指定新的 .json 文件，保留已有结果")
    macs = [args.mac_a, args.mac_b]
    if macs[0] == macs[1]:
        parser.error("A、B 必须是不同设备")
    with H.Results(args.suite, json_path=args.report, echo=True) as log:
        log.info("开始测试", mac_a=macs[0], mac_b=macs[1], python=sys.version.split()[0],
                 seconds=(args.seconds or 10) if args.suite.endswith("-load") else None)
        try:
            with connect(macs) as ports:
                rig = Rig(ports, macs, log)
                if args.suite == "can-config":
                    rig.run(args.suite, cycles=args.cycles or 10)
                else:
                    rig.run(args.suite, args.seconds or 10, precise_host=args.precise_host)
        except (Exception, KeyboardInterrupt) as exc:
            log.fail(args.suite, error=f"{type(exc).__name__} {exc}")
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
