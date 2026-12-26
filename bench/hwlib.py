"""C3Link 协议 2 台架工具。只操作显式传入的串口对象，导入时无需 pySerial。"""

from __future__ import annotations

import datetime as _dt
import dataclasses
import json
import os
import struct
import time
import zlib
from collections import Counter
from dataclasses import dataclass, field, fields
from pathlib import Path
from typing import Any, Iterable, Iterator, Mapping

MAGIC = bytes.fromhex("C37A4C32A55A817E")
WIRE_VERSION = 2
MAX_FRAME_BODY = 1024
# 协议固定识别码，不含配置口令。
GATE = bytes.fromhex("1bf26596e704213ab80917c530df7794")
HEADER_SIZE = 14
CRC_SIZE = 4
MIN_FRAME_SIZE = HEADER_SIZE + CRC_SIZE

CMD_ENTER = 1
CMD_READ = 2
CMD_APPLY = 3
CMD_LEAVE = 4
CMD_START = 11
CMD_STOP = 12
CMD_PING = 13
CMD_TEST = 14
CMD_RATE = 15
CMD_HISTORY = 16
HISTORY_EVENTS = 1
HISTORY_TRENDS = 2
HISTORY_CAN = 3
HISTORY_LIFETIME = 4
HISTORY_KINDS = (HISTORY_EVENTS, HISTORY_TRENDS, HISTORY_CAN, HISTORY_LIFETIME)

TYPE_USB_DATA = 32
TYPE_CAN_FRAME = 33
TYPE_CAN_RESULT = 34
TYPE_CAN_STATS = 35

TEST_KIND_DISTANCE = 1
TEST_KIND_THROUGHPUT = 2
CAN_STAT_COUNT = 16
CAN_STATS_BODY_SIZE = CAN_STAT_COUNT * 4
TEST_RESULT_SIZE = 44

CAN_RATES = (20000, 50000, 100000, 125000, 250000, 500000, 800000, 1000000)
SUPPORTED_MODES = (1, 2, 3, 4, 5, 6, 7)
RADIO_MODES = (0, 1, 2, 3)
RADIO_NAMES = {0: "auto", 1: "high_speed", 2: "balanced", 3: "long_range"}
RADIO_CODES = {v: k for k, v in RADIO_NAMES.items()}

CAN_STAT_NAMES = (
    "submitted", "tx_ok", "tx_fail", "received", "rx_lost", "tx_lost",
    "ack_error", "bit_error", "format_error", "bus_off", "arbitration_lost",
    "start_error", "other_error", "recovered", "invalid", "aborted",
)
CAN_STAT_ALLOWED_DEFAULT = (0, 1, 3)
EVENT_NAMES = {
    1: "link_down", 2: "link_restored", 3: "buffer_overflow", 4: "interface_error",
    5: "config_rejected", 6: "temp_warning", 7: "over_temperature", 8: "temp_recovered",
    9: "ntc_open", 10: "ntc_short", 11: "pair_success", 12: "unpaired",
    13: "config_changed", 14: "sync_reset", 15: "config_timeout",
    16: "retry_timeout", 17: "storage_error", 18: "pair_timeout",
    19: "can_no_ack", 20: "can_bit_error", 21: "can_format_error",
    22: "can_bus_off", 23: "can_arb_lost", 24: "can_start_failed",
    25: "can_send_failed",
}

CAN_RECEIPT_TEXT = ("发送成功", "发送失败", "只监听", "队满", "过期", "已中止")


def receipt_text(code: int) -> str:
    return CAN_RECEIPT_TEXT[code] if 0 <= code < len(CAN_RECEIPT_TEXT) else f"未知回执码 {code}"


@dataclass(frozen=True)
class Frame:
    """有线协议帧：8B magic + u8 ver + u8 type + u16 seq + u16 len + body + u32 CRC32。"""
    type: int
    seq: int = 0
    body: bytes = b""
    received_at: float = 0.0

    @property
    def kind(self) -> int:
        return self.type

    def to_dict(self) -> dict[str, Any]:
        return {"type": self.type, "seq": self.seq, "len": len(self.body),
                "body_hex": self.body.hex(), "received_at": self.received_at}


def _crc32(data: bytes | bytearray | memoryview) -> int:
    return zlib.crc32(memoryview(data)[8:]) & 0xFFFFFFFF


def encode_frame(kind: int, seq: int = 0, body: bytes = b"") -> bytes:
    """编码任意有线帧。kind=32 USB数据；33 CAN帧；34 CAN回执；35 CAN统计。"""
    body = bytes(body)
    if type(kind) is not int or not 1 <= kind <= 0xFF:
        raise ValueError("frame type 必须在 1..255")
    if type(seq) is not int or not 0 <= seq <= 0xFFFF:
        raise ValueError("frame seq 必须在 0..65535")
    if len(body) > MAX_FRAME_BODY:
        raise ValueError(f"frame body 超过 {MAX_FRAME_BODY} 字节")
    head = struct.pack("<8sBBHH", MAGIC, WIRE_VERSION, int(kind), int(seq), len(body))
    raw = head + body
    return raw + struct.pack("<I", _crc32(raw))


def decode_frame(raw: bytes) -> Frame:
    """严格解码恰好一个完整帧；长度不符/坏魔数/坏版本/坏 CRC 均 ValueError。"""
    raw = bytes(raw)
    if len(raw) < MIN_FRAME_SIZE:
        raise ValueError("帧长度不足")
    if raw[:8] != MAGIC:
        raise ValueError("帧 magic 不符")
    version, kind, seq, n = struct.unpack_from("<BBHH", raw, 8)
    if version != WIRE_VERSION or not kind:
        raise ValueError(f"帧版本不符: {version}")
    if n > MAX_FRAME_BODY or len(raw) != 14 + n + 4:
        raise ValueError("帧长度字段不符")
    if struct.unpack_from("<I", raw, 14 + n)[0] != _crc32(raw[:14 + n]):
        raise ValueError("帧 CRC 不符")
    return Frame(kind, seq, raw[14:14 + n])


class FrameParser:
    """字节流 -> 帧；可处理任意分块、帧间垃圾、RAW 字节中偶发的 magic 前缀。

    transparent=True（auto）：不属于合法帧的字节按原始流返回；False（protocol）：
    这些字节计入 discarded。CRC/版本不符时只释放首字节并重新扫描，因此 RAW
    数据中若包含完整合法帧会被解析，严格透传请使用 raw 模式。
    """

    def __init__(self, transparent: bool = True, *, max_body: int = MAX_FRAME_BODY):
        self.transparent = bool(transparent)
        self.max_body = int(max_body)
        self._buf = bytearray()

    @property
    def pending(self) -> int:
        return len(self._buf)

    def reset(self) -> None:
        self._buf.clear()

    def feed(self, data: bytes | bytearray) -> tuple[list[Frame], bytes, int]:
        """输入一块字节，返回 (完整帧列表, RAW/透传字节, 丢弃字节数)。"""
        buf = self._buf
        buf.extend(data)
        frames: list[Frame] = []
        raw = bytearray()
        discarded = 0

        def release_one() -> None:
            nonlocal discarded
            b = buf[0]
            del buf[0]
            if self.transparent:
                raw.append(b)
            else:
                discarded += 1

        while buf:
            idx = buf.find(MAGIC)
            if idx < 0:
                keep = 0
                for k in range(min(len(MAGIC) - 1, len(buf)), 0, -1):
                    if buf[-k:] == MAGIC[:k]:
                        keep = k
                        break
                n = len(buf) - keep
                if n > 0:
                    chunk = bytes(buf[:n])
                    del buf[:n]
                    if self.transparent:
                        raw += chunk
                    else:
                        discarded += n
                break
            if idx > 0:
                chunk = bytes(buf[:idx])
                del buf[:idx]
                if self.transparent:
                    raw += chunk
                else:
                    discarded += len(chunk)
                continue
            # 当前缓冲区以 MAGIC 开头
            if len(buf) < HEADER_SIZE:
                if len(buf) >= 9 and buf[8] != WIRE_VERSION:
                    release_one()
                    continue
                break
            version = buf[8]
            kind = buf[9]
            seq, n = struct.unpack_from("<HH", buf, 10)
            if version != WIRE_VERSION or kind == 0 or n > self.max_body:
                release_one()
                continue
            total = HEADER_SIZE + n + CRC_SIZE
            if len(buf) < total:
                break
            crc = struct.unpack_from("<I", buf, HEADER_SIZE + n)[0]
            if crc != _crc32(buf[:HEADER_SIZE + n]):
                release_one()
                continue
            body = bytes(buf[HEADER_SIZE:HEADER_SIZE + n])
            del buf[:total]
            frames.append(Frame(kind, seq, body, 0.0))
        return frames, bytes(raw), discarded

    def flush(self) -> tuple[bytes, int]:
        """结束当前接收窗口：释放不足一帧的残留。返回 (RAW 字节, 丢弃字节数)。"""
        rest = bytes(self._buf)
        self._buf.clear()
        if self.transparent:
            return rest, 0
        return b"", len(rest)


# ---------------------------------------------------------------------------
# 配置、快照、校验
# ---------------------------------------------------------------------------

class ConfigError(ValueError):
    """本地配置非法（字段范围、UTF-8、双端组合不合法）。"""


def _need(condition: bool, message: str) -> None:
    if not condition:
        raise ConfigError(message)


@dataclass(frozen=True)
class C3Config:
    """52 字节持久配置，字段顺序/宽度与固件 core/control.c一致。

    radio: 0 auto / 1 high_speed / 2 balanced / 3 long_range。
    listen: 1 为 CAN listen-only（不发送）；packet 仅对 USB 透明数据口有意义。
    resistor: 温度分压上拉电阻 R_ohm（ohm）。resume < warn < protect 单位 °C。
    别名属性有 can_baud、can_listen、R_ohm 和 wireless_profile。
    READ 快照的 38..39 是独立的小端绑定代次，不属于配置；APPLY 只发送
    pack() 生成的规范配置，这两个字节必须为零。
    """
    name: str = "C3Link"
    mode: int = 1
    usb_end: int = 1
    bits: int = 8
    stop: int = 1
    parity: int = 0
    listen: int = 0
    packet: int = 0
    radio: int = 0
    reliable: int = 1
    enc: int = 1
    led: int = 20
    baud: int = 115200
    can: int = 500000
    resistor: int = 15000
    warn: int = 75
    protect: int = 85
    resume: int = 65

    def validate(self) -> None:
        _need(all(isinstance(getattr(self, key), int) for key in
                  ("mode", "usb_end", "bits", "stop", "parity", "listen", "packet",
                   "radio", "reliable", "enc", "can")), "配置数值字段必须是整数")
        _need(isinstance(self.name, str) and "\x00" not in self.name and 0 < len(self.name.encode("utf-8")) <= 24,
              "name 必须为 1..24 字节 UTF-8")
        _need(not isinstance(self.mode, bool) and self.mode in SUPPORTED_MODES,
              f"mode 必须为 1..7 (M01..M07)，收到 {self.mode!r}")
        _need(self.usb_end in (0, 1), "usb_end 必须为 0(非USB端)/1(USB端)")
        _need(self.bits in (7, 8), "bits 必须为 7 或 8")
        _need(self.stop in (1, 2), "stop 必须为 1 或 2")
        _need(self.parity in (0, 1, 2), "parity 必须为 0/1/2 (none/odd/even)")
        _need(self.listen in (0, 1), "listen 必须为 0/1")
        _need(self.packet in (0, 1), "packet 必须为 0(USB RAW)/1(type32 协议)")
        _need(self.radio in RADIO_MODES, "radio 必须为 0..3 (auto/high_speed/balanced/long_range)")
        _need(self.reliable in (0, 1), "reliable 必须为 0/1")
        _need(self.enc in (0, 1), "enc 必须为 0/1")
        _need(not isinstance(self.led, bool) and isinstance(self.led, int) and 0 <= self.led <= 100,
              "led 必须为 0..100 (RGB 亮度 %)")
        _need(not isinstance(self.baud, bool) and isinstance(self.baud, int) and 9600 <= self.baud <= 921600,
              "baud 必须为 9600..921600")
        _need(not isinstance(self.can, bool) and self.can in CAN_RATES,
              f"can 必须为 {CAN_RATES} 之一")
        _need(not isinstance(self.resistor, bool) and isinstance(self.resistor, int)
              and 3300 <= self.resistor <= 100000, "resistor(R_ohm) 必须为 3300..100000")
        _need(all(isinstance(x, int) and not isinstance(x, bool) for x in (self.warn, self.protect, self.resume)),
              "warn/protect/resume 必须为整数 °C")
        _need(1 <= self.resume < self.warn < self.protect <= 120,
              "温度阈值必须满足 1 <= resume < warn < protect <= 120")

    def pack(self) -> bytes:
        """生成规范 APPLY 配置；38..39 为保留位零，不携带 READ 代次。"""
        self.validate()
        return struct.pack(
            "<24s14B2x3I", self.name.encode("utf-8"), self.mode, self.usb_end, self.bits,
            self.stop, self.parity, self.listen, self.packet, self.radio, self.reliable, self.enc,
            self.led, self.warn, self.protect, self.resume, self.baud, self.can, self.resistor,
        )

    @classmethod
    def from_bytes(cls, data: bytes) -> "C3Config":
        data = bytes(data)
        if len(data) != 52:
            raise ConfigError(f"C3Config 长度应为 52，收到 {len(data)}")
        raw_name = data[:24].split(b"\x00", 1)[0]
        try:
            name = raw_name.decode("utf-8")
        except UnicodeDecodeError as exc:
            raise ConfigError(f"配置 name 不是合法 UTF-8: {exc}") from exc
        baud, can, resistor = struct.unpack_from("<III", data, 40)
        cfg = cls(name=name, mode=data[24], usb_end=data[25], bits=data[26], stop=data[27],
                  parity=data[28], listen=data[29], packet=data[30], radio=data[31],
                  reliable=data[32], enc=data[33], led=data[34], warn=data[35],
                  protect=data[36], resume=data[37], baud=baud, can=can, resistor=resistor)
        cfg.validate()  # 24..37 的字段必须有效；38..39 的 READ 代次不进入配置
        return cfg

    @property
    def can_baud(self) -> int:
        return self.can

    @property
    def can_listen(self) -> bool:
        return bool(self.listen)

    @property
    def R_ohm(self) -> int:
        return self.resistor

    @property
    def radio_name(self) -> str:
        return RADIO_NAMES.get(self.radio, f"radio_{self.radio}")

    @property
    def wireless_profile(self) -> str:
        return self.radio_name

    @property
    def usb_mode(self) -> str:
        return usb_mode_name(self.mode, self.usb_end, self.packet)


def usb_mode_name(mode: int, usb_end: int, packet: int) -> str:
    """返回 raw / protocol / can / none（type32 帧承载 USB 数据时为 protocol）。"""
    if mode in (5, 7):
        return "protocol" if packet else "raw"
    if mode == 6:
        return "can"
    if mode == 3 and usb_end:
        return "protocol" if packet else "raw"
    if mode == 4 and usb_end:
        return "can"
    return "none"


def _config(mode, packet, usb, **kw):
    for alias, key in (("can_baud", "can"), ("can_listen", "listen"), ("rgb", "led")):
        if alias in kw:
            kw[key] = kw.pop(alias)
    if isinstance(kw.get("radio"), str):
        kw["radio"] = RADIO_CODES.get(kw["radio"], -1)
    cfg = C3Config(mode=mode, packet=packet, usb_end=usb, **kw)
    cfg.validate()
    return cfg


def _mode(value):
    try:
        return int(str(value).upper().removeprefix("M"))
    except ValueError as exc:
        raise ConfigError("工作模式无效") from exc


def local_config(mode, *, packet=0, **kw):
    m = _mode(mode)
    _need(m in (5, 6, 7), "本机配置仅支持 M05、M06 或 M07")
    _need(m != 6 or not packet, "M06 使用 CAN 封装")
    return _config(m, packet, 1, **kw)


def wireless_configs(mode, *, usb_side="A", packet=0, **kw):
    m = _mode(mode)
    _need(m in (1, 2, 3, 4) and usb_side in ("A", "B"), "无线模式或 USB 角色无效")
    _need(m == 3 or not packet, "USB 字节封装仅适用于 M03")
    usb = usb_side if m in (3, 4) else None
    return tuple(_config(m, packet if usb == side else 0, int(usb == side), **kw)
                 for side in ("A", "B"))


def validate_dual_pair(a: C3Config, b: C3Config):
    a.validate()
    b.validate()
    _need(a.mode == b.mode and a.enc == b.enc, "双端模式及加密开关必须一致")
    if a.mode in (3, 4):
        _need(a.usb_end != b.usb_end, "USB 角色必须互补")


FLAG_NAMES = ("synced", "pairing", "temp_alarm", "hot", "locked", "config_via_usb",
              "radio_powered", "flags_ext_valid")


@dataclass(frozen=True)
class HistoryPage:
    flags: int
    next_before: int
    records: tuple[bytes, ...]


def history_request(kind: int, *, remote: bool = False, before: int = 0) -> bytes:
    if (type(kind) is not int or kind not in HISTORY_KINDS or type(remote) is not bool
            or type(before) is not int or not 0 <= before <= 0xFFFFFFFF
            or (kind == HISTORY_LIFETIME and before)):
        raise ValueError("历史类别、目标或游标无效")
    return struct.pack("<BBI", int(remote), kind, before)


def parse_history_page(data: bytes, kind: int, *, before: int = 0) -> HistoryPage:
    """命令 16 去结果码后的数据。先核对页头，再独立核对每条日志的 CRC 和次序。"""
    if len(data) < 8:
        raise ValueError("历史页头不完整")
    version, received, count, flags, cursor = struct.unpack_from("<BBBBI", data)
    if version != 1 or kind not in HISTORY_KINDS or received != kind or flags & ~3:
        raise ValueError("历史页版本、类别或状态不符")
    if kind == HISTORY_LIFETIME:
        # 生命周期实时快照只校验外层协议帧，末尾字节保留。
        if before or cursor or count != 1 or len(data) != 168:
            raise ValueError("生命周期快照长度、数量或游标不符")
        return HistoryPage(flags, 0, (data[8:],))
    if count > 8 or len(data) != 8 + 32 * count:
        raise ValueError("历史记录数量或长度不符")
    rows = tuple(data[i:i+32] for i in range(8, len(data), 32))
    previous = before
    for row in rows:
        if zlib.crc32(row[:28]) != struct.unpack_from("<I", row, 28)[0]:
            raise ValueError("历史记录 CRC 不符")
        seq = struct.unpack_from("<I", row)[0]
        if not seq or (previous and not 0 < (previous - seq) % (1 << 32) < (1 << 31)):
            raise ValueError("历史记录序号无效、重复或乱序")
        previous = seq
    if cursor and (not rows or cursor != previous):
        raise ValueError("历史分页游标不符")
    return HistoryPage(flags, cursor, rows)


@dataclass(frozen=True)
class HistoryEvent:
    code: int
    seconds: int  # 开机以来的秒数（boot ticks）

    @property
    def name(self) -> str:
        return EVENT_NAMES.get(self.code, f"event_{self.code}")

    def to_dict(self) -> dict[str, Any]:
        return {"code": self.code, "name": self.name, "seconds": self.seconds}


@dataclass(frozen=True)
class Snapshot:
    """type2 READ 应答解析：cfg(52B)+status(88B)=140B（单端）或 280B（双端）。

    cfg 保存原始配置字段；常用配置别名直接代理（snap.mode/baud/can_baud/...）。
    generation 单独保存 READ 的 cfg 区偏移 38..39 的小端绑定代次（0 兼容）。
    无损重编码核对由 Rig.read 完成：除了这两个代次字节，其余配置字节必须与
    canonical pack() 完全一致。
    动态字段：mac/peer/flags/flag_bits/flag_names/synced/pairing/.../rssi/temp/
    max_temp/temps/fw/uptime/rx/tx/drops/retry/errors/disconnects/history/raw。
    temp/max_temp 单位 °C（raw 值 /10）；-32768 或 NTC 短路/开路原始值 → None。
    """
    cfg: C3Config
    generation: int
    mac: str
    peer: str
    flags: int
    rssi: int
    temp_raw: int
    max_temp_raw: int
    fw_major: int
    fw_minor: int
    fw_patch: int
    uptime: int
    rx: int
    tx: int
    drops: int
    retry: int
    errors: int
    disconnects: int
    history: tuple[HistoryEvent, ...] = ()
    raw: bytes = b""
    received_at: float = 0.0
    part: str = "local"  # local / remote（来自 280B READ 的远端半段）

    @property
    def mode(self) -> int: return self.cfg.mode
    @property
    def usb_mode(self) -> str: return self.cfg.usb_mode
    @property
    def baud(self) -> int: return self.cfg.baud
    @property
    def fw(self) -> str: return f"{self.fw_major}.{self.fw_minor}.{self.fw_patch}"
    @property
    def fw_version(self) -> tuple[int, int, int]: return self.fw_major, self.fw_minor, self.fw_patch

    @property
    def flag_bits(self) -> tuple[bool, ...]:
        """(bit0, bit1, ..., bit7) 每一位的布尔值。"""
        return tuple(bool(self.flags & (1 << i)) for i in range(8))

    @property
    def flag_names(self):
        return dict(zip(FLAG_NAMES, self.flag_bits))

    @property
    def synced(self) -> bool: return bool(self.flags & 0x01)
    @property
    def pairing(self) -> bool: return bool(self.flags & 0x02)
    @property
    def temp_alarm(self) -> bool: return bool(self.flags & 0x04)
    @property
    def hot(self) -> bool: return bool(self.flags & 0x08)
    @property
    def config_via_usb(self) -> bool: return bool(self.flags & 0x20)
    @property
    def radio_powered(self) -> bool: return bool(self.flags & 0x40)
    @property
    def flags_ext_valid(self) -> bool: return bool(self.flags & 0x80)
    @property
    def radio_on(self) -> bool | None:
        """bit7 有效时返回 bit6；老/不适用固件返回 None。"""
        return bool(self.flags & 0x40) if (self.flags & 0x80) else None
    @property
    def peer_bound(self) -> bool:
        return self.peer not in ("", "00:00:00:00:00:00")

    @property
    def temp(self) -> float | None:
        return _temperature_c(self.temp_raw)

    @property
    def max_temp(self) -> float | None:
        return _temperature_c(self.max_temp_raw)

    @property
    def temps(self) -> tuple[float | None, float | None]:
        return self.temp, self.max_temp

    def to_dict(self):
        return dict(mode=self.mode, generation=self.generation,
                    config=dataclasses.asdict(self.cfg), flags=self.flag_names,
                    fw=self.fw, rx=self.rx, tx=self.tx, errors=self.errors, drops=self.drops)


def _temperature_c(raw: int) -> float | None:
    # 固件无效值 -32768；NTC 开路/短路给出的极值也不当作真实 °C。
    if raw == -32768 or raw <= -400 or raw >= 1500:
        return None
    return raw / 10.0


def _format_mac(b: bytes) -> str:
    return ":".join(f"{x:02X}" for x in b)


def _parse_snapshot_part(raw: bytes, *, part: str, received_at: float) -> Snapshot:
    raw = bytes(raw)
    if len(raw) != 140:
        raise ValueError(f"单端快照应为 140 字节，收到 {len(raw)}")
    cfg = C3Config.from_bytes(raw[:52])
    generation = struct.unpack_from("<H", raw, 38)[0]
    st = raw[52:]
    mac = _format_mac(st[0:6])
    peer = _format_mac(st[6:12])
    flags = st[12]
    rssi = struct.unpack_from("<b", st, 13)[0]
    temp_raw, max_temp_raw = struct.unpack_from("<hh", st, 14)
    fw_major = (st[18] >> 4) & 0x0F
    fw_minor = st[18] & 0x0F
    fw_patch = st[19]
    uptime, rx, tx, drops, retry, errors, disconnects = struct.unpack_from("<7I", st, 20)
    history: list[HistoryEvent] = []
    for off in range(48, 88, 5):
        code = st[off]
        if code == 0:
            continue
        secs = struct.unpack_from("<I", st, off + 1)[0]
        history.append(HistoryEvent(code=code, seconds=secs))
    return Snapshot(cfg=cfg, generation=generation, mac=mac, peer=peer, flags=flags, rssi=rssi,
                    temp_raw=temp_raw, max_temp_raw=max_temp_raw, fw_major=fw_major,
                    fw_minor=fw_minor, fw_patch=fw_patch, uptime=uptime, rx=rx, tx=tx,
                    drops=drops, retry=retry, errors=errors, disconnects=disconnects,
                    history=tuple(history), raw=raw, received_at=received_at, part=part)


@dataclass
class SnapshotSet:
    """READ 应答：local 恒在；280B 时 remote=对端快照（固件 GET_REMOTE 视角）。"""
    local: Snapshot
    remote: Snapshot | None = None

    @property
    def local_snapshot(self) -> Snapshot: return self.local
    @property
    def remote_snapshot(self) -> Snapshot | None: return self.remote
    @property
    def has_remote(self) -> bool: return self.remote is not None

    def __iter__(self) -> Iterator[Snapshot]:
        yield self.local
        if self.remote is not None:
            yield self.remote

    def to_dict(self) -> dict[str, Any]:
        return {"local": self.local.to_dict(),
                "remote": self.remote.to_dict() if self.remote is not None else None}


def parse_snapshots(data: bytes, *, received_at: float | None = None) -> SnapshotSet:
    """解析 type2 应答 body：140B→仅本端，280B→本端+对端，其余 ValueError。"""
    raw = bytes(data)
    now = time.time() if received_at is None else received_at
    if len(raw) == 140:
        return SnapshotSet(_parse_snapshot_part(raw, part="local", received_at=now))
    if len(raw) == 280:
        return SnapshotSet(_parse_snapshot_part(raw[:140], part="local", received_at=now),
                           _parse_snapshot_part(raw[140:], part="remote", received_at=now))
    raise ValueError(f"快照应答长度应为 140 或 280 字节，收到 {len(raw)}")


# ---------------------------------------------------------------------------
# CAN type33/34/35
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class CanFrame:
    """CAN 数据/RTR 帧。

    ident: 11-bit 标准帧 0..0x7FF（ext=False）或 29-bit 扩展帧 0..0x1FFFFFFF。
    data: 数据帧 0..8 字节；rtr=True 时 data 必须 b''，dlc 保留 0..8 的远端请求长度。
    seq: type33 的发送 seq；0 = 无回执。wire_key 忽略 seq/时间，供
    批量发送对账与重复帧计数。
    """
    ident: int
    data: bytes = b""
    ext: bool = False
    rtr: bool = False
    dlc: int | None = None
    seq: int = 0
    received_at: float = 0.0

    def __post_init__(self) -> None:
        if type(self.ident) is not int or type(self.ext) is not bool or type(self.rtr) is not bool:
            raise ValueError("CAN ID 需为整数，ext/rtr 需为布尔值")
        if self.dlc is not None and type(self.dlc) is not int:
            raise ValueError("CAN DLC 需为整数")
        if not isinstance(self.data, (bytes, bytearray)):
            raise ValueError("CAN 数据需为 bytes 或 bytearray")
        ident = int(self.ident)
        ext = bool(self.ext)
        rtr = bool(self.rtr)
        data = bytes(self.data or b"")
        dlc = len(data) if self.dlc is None else int(self.dlc)
        if ext and not 0 <= ident <= 0x1FFFFFFF:
            raise ValueError("extended CAN id 必须在 0..0x1FFFFFFF")
        if not ext and not 0 <= ident <= 0x7FF:
            raise ValueError("standard CAN id 必须在 0..0x7FF")
        if not 0 <= dlc <= 8:
            raise ValueError("CAN dlc 必须在 0..8")
        if rtr:
            if data:
                raise ValueError("RTR 帧没有 data 字节，请只设置 dlc")
        elif dlc != len(data):
            raise ValueError(f"CAN 数据帧 dlc={dlc} 与 data 长度 {len(data)} 不一致")
        seq = self.seq
        if type(seq) is not int or not 0 <= seq <= 0xFFFF:
            raise ValueError("CAN seq 必须在 0..65535")
        object.__setattr__(self, "ident", ident)
        object.__setattr__(self, "data", data)
        object.__setattr__(self, "ext", ext)
        object.__setattr__(self, "rtr", rtr)
        object.__setattr__(self, "dlc", dlc)
        object.__setattr__(self, "seq", seq)
        object.__setattr__(self, "received_at", float(self.received_at))

    @property
    def id(self) -> int:
        return self.ident

    @property
    def is_extended(self) -> bool:
        return self.ext

    @property
    def is_rtr(self) -> bool:
        return self.rtr

    @property
    def flags(self) -> int:
        """type33 body[0]：bit0=ext, bit1=rtr（与固件 flags 一致）。"""
        return (1 if self.ext else 0) | (2 if self.rtr else 0)

    @property
    def payload(self) -> bytes:
        return self.data

    @property
    def wire_key(self) -> tuple[bool, int, bool, int, bytes]:
        """与 ID/DLC/data/RTR 有关、忽略 seq/时间的精确比较键。"""
        return self.ext, self.ident, self.rtr, self.dlc, self.data

    def encode_body(self) -> bytes:
        """type33 body：u8 flags + u8 dlc + u32 LE id + (data 仅数据帧)。"""
        return struct.pack("<BBI", self.flags, self.dlc, self.ident) + (b"" if self.rtr else self.data)

    @classmethod
    def from_body(cls, body: bytes, *, seq: int = 0, received_at: float = 0.0) -> "CanFrame":
        raw = bytes(body)
        if len(raw) < 6:
            raise ValueError(f"type33 body 至少 6 字节，收到 {len(raw)}")
        flags, dlc, ident = struct.unpack_from("<BBI", raw, 0)
        if flags & ~0x03:
            raise ValueError(f"type33 flags 保留位非零 0x{flags:02x}")
        ext = bool(flags & 0x01)
        rtr = bool(flags & 0x02)
        if rtr:
            # RTR 没有数据字节；网关是否带填充由固件定义，这里要求恰好 6 字节。
            if len(raw) != 6:
                raise ValueError(f"type33 RTR body 应恰好 6 字节，收到 {len(raw)}")
            return cls(ident=ident, data=b"", ext=ext, rtr=True, dlc=dlc, seq=seq, received_at=received_at)
        if len(raw) != 6 + dlc:
            raise ValueError(f"type33 数据帧 body 长度应为 6+dlc={6 + dlc}，收到 {len(raw)}")
        return cls(ident=ident, data=raw[6:], ext=ext, rtr=False, dlc=dlc, seq=seq, received_at=received_at)

    def to_dict(self) -> dict[str, Any]:
        return {"id": self.ident, "id_hex": f"0x{self.ident:X}", "ext": self.ext, "rtr": self.rtr,
                "dlc": self.dlc, "data_hex": self.data.hex(), "seq": self.seq, "flags": self.flags}


def encode_can_body(frame: CanFrame) -> bytes:
    """CanFrame -> type33 body（6+dlc 字节；数据帧含 payload，RTR 不含）。"""
    return frame.encode_body()


def decode_can_body(body: bytes, *, seq: int = 0, received_at: float = 0.0) -> CanFrame:
    return CanFrame.from_body(body, seq=seq, received_at=received_at)

@dataclass(frozen=True)
class CanReceipt:
    """type34 回执（body 1B 状态码）。seq=0 无回执；有回执的 type33 seq 为 1..65535。"""
    seq: int
    code: int
    received_at: float = 0.0

    @property
    def ok(self) -> bool:
        return self.code == 0

    @property
    def status(self) -> int:
        return self.code

    @property
    def text(self) -> str:
        return receipt_text(self.code)

    def to_dict(self) -> dict[str, Any]:
        return {"seq": self.seq, "code": self.code, "ok": self.ok, "text": self.text,
                "received_at": self.received_at}


def parse_can_receipt(body: bytes, *, seq: int, received_at: float = 0.0) -> CanReceipt:
    raw = bytes(body)
    if len(raw) != 1:
        raise ValueError(f"type34 回执 body 应为 1 字节，收到 {len(raw)}")
    if not 0 < seq <= 65535 or raw[0] >= len(CAN_RECEIPT_TEXT):
        raise ValueError("CAN 回执编号或状态非法")
    return CanReceipt(seq=int(seq), code=raw[0], received_at=received_at)


@dataclass(frozen=True)
class CanStats:
    """type35 的 16 个 u32 LE，按 core/internal.h 定义的顺序存放。"""
    values: tuple[int, ...]
    seq: int = 0
    received_at: float = 0.0

    def __post_init__(self) -> None:
        values = tuple(int(x) & 0xFFFFFFFF for x in self.values)
        if len(values) != CAN_STAT_COUNT:
            raise ValueError(f"CAN 统计应有 {CAN_STAT_COUNT} 个 u32，收到 {len(values)}")
        object.__setattr__(self, "values", values)

    @property
    def named(self) -> dict[str, int]:
        return dict(zip(CAN_STAT_NAMES, self.values))

    def __getitem__(self, key: int | str) -> int:
        if isinstance(key, str):
            return self.named[key]
        return self.values[key]

    def to_dict(self) -> dict[str, Any]:
        return {"seq": self.seq, "values": list(self.values), "named": self.named,
                "received_at": self.received_at}


def parse_can_stats(body: bytes, *, seq: int = 0, received_at: float = 0.0) -> CanStats:
    raw = bytes(body)
    if len(raw) != CAN_STATS_BODY_SIZE:
        raise ValueError(f"type35 统计 body 应为 {CAN_STATS_BODY_SIZE} 字节，收到 {len(raw)}")
    return CanStats(values=struct.unpack("<16I", raw), seq=seq, received_at=received_at)


@dataclass(frozen=True)
class CanStatsDelta:
    """后一次统计减前一次统计（按 u32 模回绕），并检查允许变化的集合。"""
    before: tuple[int, ...]
    after: tuple[int, ...]
    delta: tuple[int, ...]
    allowed: tuple[int, ...] = CAN_STAT_ALLOWED_DEFAULT

    @property
    def named(self) -> dict[str, int]:
        return dict(zip(CAN_STAT_NAMES, self.delta))

    @property
    def unexpected(self) -> dict[int, tuple[str, int]]:
        """允许集合之外发生的非零变化 {index: (name, delta_u32)}。"""
        allowed = set(self.allowed)
        return {i: (CAN_STAT_NAMES[i], d) for i, d in enumerate(self.delta)
                if d != 0 and i not in allowed}

    @property
    def ok(self) -> bool:
        return not self.unexpected

    def to_dict(self) -> dict[str, Any]:
        return {"before": list(self.before), "after": list(self.after), "delta": list(self.delta),
                "named_delta": self.named,
                "allowed": [CAN_STAT_NAMES[i] for i in self.allowed],
                "unexpected": {f"{i}:{n}": d for i, (n, d) in self.unexpected.items()},
                "ok": self.ok}


def _normalize_allowed(allowed: Iterable[int | str] | None,
                       default: Iterable[int] = CAN_STAT_ALLOWED_DEFAULT) -> tuple[int, ...]:
    if allowed is None:
        return tuple(int(x) for x in default)
    out: list[int] = []
    for item in allowed:
        if isinstance(item, str):
            if item not in CAN_STAT_NAMES:
                raise ValueError(f"未知 CAN 统计字段 {item!r}")
            val = CAN_STAT_NAMES.index(item)
        else:
            val = int(item)
        if not 0 <= val < CAN_STAT_COUNT:
            raise ValueError(f"CAN 统计索引必须在 0..{CAN_STAT_COUNT - 1}，收到 {item!r}")
        if val not in out:
            out.append(val)
    return tuple(out)


def can_stats_delta(before: CanStats, after: CanStats, *,
                    allowed: Iterable[int | str] | None = None) -> CanStatsDelta:
    """以 uint32 差值对比统计，默认只允许提交、成功和接收增长。"""
    allowed_t = _normalize_allowed(allowed)
    delta = tuple((b - a) & 0xFFFFFFFF for a, b in zip(before.values, after.values))
    return CanStatsDelta(before=before.values, after=after.values, delta=delta, allowed=allowed_t)


@dataclass(frozen=True)
class TestResult:
    """44 字节内建测试报告，往返时间单位 ms，吞吐量单位 B/s。"""
    kind: int
    rssi: int
    tx: int
    rx: int
    lost: int
    retries: int
    disconnects: int
    rtt: int
    max_rtt: int
    elapsed: int
    rate: int
    reconnect: int
    raw: bytes = b""
    received_at: float = 0.0

    @property
    def sent(self) -> int: return self.tx
    @property
    def replies(self) -> int: return self.rx
    @property
    def avg_rtt_ms(self) -> int: return self.rtt
    @property
    def max_rtt_ms(self) -> int: return self.max_rtt
    @property
    def elapsed_ms(self) -> int: return self.elapsed
    @property
    def bytes_per_second(self) -> int: return self.rate
    @property
    def reconnect_ms(self) -> int: return self.reconnect
    @property
    def is_distance(self) -> bool: return self.kind == TEST_KIND_DISTANCE
    @property
    def is_throughput(self) -> bool: return self.kind == TEST_KIND_THROUGHPUT

    def to_dict(self):
        info = dataclasses.asdict(self)
        del info["raw"]
        info["bytes_per_second"] = info.pop("rate")
        return info


def parse_test_result(data: bytes, *, received_at: float | None = None) -> TestResult:
    raw = bytes(data)
    if len(raw) != TEST_RESULT_SIZE:
        raise ValueError(f"type14 结果应为 {TEST_RESULT_SIZE} 字节，收到 {len(raw)}")
    kind = raw[0]
    rssi = struct.unpack_from("<b", raw, 1)[0]
    tx, rx, lost, retries, disconnects, rtt, max_rtt, elapsed, rate, reconnect = \
        struct.unpack_from("<10I", raw, 4)
    return TestResult(kind=kind, rssi=rssi, tx=tx, rx=rx, lost=lost, retries=retries,
                      disconnects=disconnects, rtt=rtt, max_rtt=max_rtt, elapsed=elapsed,
                      rate=rate, reconnect=reconnect, raw=raw,
                      received_at=time.time() if received_at is None else received_at)


# ---------------------------------------------------------------------------
# UART / USB 透明字节比较结果
# ---------------------------------------------------------------------------

def first_diff(a: bytes, b: bytes) -> int | None:
    """首个不同字节下标；完全相同（含等长）返回 None。长度不同而公共前缀相同返回较短长度。"""
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            return i
    if len(a) != len(b):
        return min(len(a), len(b))
    return None


@dataclass(frozen=True)
class TransferResult:
    """一次发送/回环接收的快照。expected 默认等于 sent（raw 回环或 packet type32 回环）。
    matched 要求 received 与 expected 逐字节完全相同；不检查超时/extra 之外的物理原因。
    """
    sent: bytes
    expected: bytes
    received: bytes
    matched: bool
    timeout: float
    extra_grace: float
    send_ms: float
    receive_ms: float
    elapsed_ms: float
    received_at: float = 0.0

    @property
    def ok(self) -> bool:
        return self.matched

    @property
    def sent_len(self) -> int: return len(self.sent)
    @property
    def expected_len(self) -> int: return len(self.expected)
    @property
    def received_len(self) -> int: return len(self.received)
    @property
    def first_diff(self) -> int | None:
        return first_diff(self.expected, self.received)
    @property
    def missing_len(self) -> int: return max(0, len(self.expected) - len(self.received))
    @property
    def extra_len(self) -> int: return max(0, len(self.received) - len(self.expected))
    @property
    def extra(self) -> bytes: return self.received[len(self.expected):] if len(self.received) > len(self.expected) else b""

    def to_dict(self) -> dict[str, Any]:
        return {"ok": self.ok, "matched": self.matched, "sent_len": self.sent_len,
                "expected_len": self.expected_len, "received_len": self.received_len,
                "missing_len": self.missing_len, "extra_len": self.extra_len,
                "first_diff": self.first_diff, "timeout": self.timeout,
                "extra_grace": self.extra_grace, "send_ms": self.send_ms,
                "receive_ms": self.receive_ms, "elapsed_ms": self.elapsed_ms,
                "sent_hex": self.sent.hex(), "received_hex": self.received.hex(),
                "received_at": self.received_at}



def _now_iso() -> str:
    return _dt.datetime.now().astimezone().isoformat(timespec="milliseconds")


def to_jsonable(value: Any) -> Any:
    """dataclass/bytes/tuple/set/path → JSON 可序列化结构；bytes 统一为 hex:<lowercase>。"""
    if value is None or isinstance(value, (bool, int, float, str)):
        return value
    if isinstance(value, (bytes, bytearray, memoryview)):
        return "hex:" + bytes(value).hex()
    to_dict = getattr(value, "to_dict", None)
    if callable(to_dict):
        return to_jsonable(to_dict())
    if dataclasses.is_dataclass(value) and not isinstance(value, type):
        return {f.name: to_jsonable(getattr(value, f.name)) for f in fields(value)}
    if isinstance(value, Path):
        return str(value)
    if isinstance(value, Mapping):
        return {str(k): to_jsonable(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [to_jsonable(v) for v in value]
    if isinstance(value, (set, frozenset)):
        return [to_jsonable(v) for v in sorted(value, key=str)]
    if isinstance(value, BaseException):
        return {"error_type": type(value).__name__, "error": str(value)}
    return str(value)


@dataclass
class ResultRecord:
    ts: str
    status: str
    name: str
    fields: dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {"ts": self.ts, "status": self.status, "name": self.name}
        out.update(self.fields)
        return out


class Results:
    """结构化结果记录器：JSONL 追加每条；save_json 写 {summary,records}。

    PASS/FAIL/SKIP/INFO 为首字段 status；自定义字段平铺（避免 readback 等值被包一层）。
    ``check(name, condition, ...)`` 自动 PASS/FAIL；``skip``、``info``、``fail`` 显式。
    记录器不主动写文件，直到调用 record/check；可在任意脚本里用 ``with Results(...)``。
    """

    STATUSES = ("PASS", "FAIL", "SKIP", "INFO")

    def __init__(self, name: str = "c3link", *, jsonl_path: str | os.PathLike[str] | None = None,
                 json_path: str | os.PathLike[str] | None = None, echo: bool = False,
                 default_fields: Mapping[str, Any] | None = None):
        self.name = name
        self.jsonl_path = Path(jsonl_path) if jsonl_path is not None else None
        self.json_path = Path(json_path) if json_path is not None else None
        self.echo = bool(echo)
        self.default_fields = dict(default_fields or {})
        self.records: list[ResultRecord] = []
        for path in (self.jsonl_path, self.json_path):
            if path is not None:
                path.parent.mkdir(parents=True, exist_ok=True)

    def record(self, status: str, name: str, **fields: Any) -> ResultRecord:
        status = str(status).upper()
        if status not in self.STATUSES:
            raise ValueError(f"status 必须为 {self.STATUSES}，收到 {status!r}")
        merged: dict[str, Any] = dict(self.default_fields)
        merged.update({k: to_jsonable(v) for k, v in fields.items()})
        rec = ResultRecord(ts=_now_iso(), status=status, name=str(name), fields=merged)
        self.records.append(rec)
        if self.jsonl_path is not None:
            with self.jsonl_path.open("a", encoding="utf-8") as fp:
                fp.write(json.dumps(rec.to_dict(), ensure_ascii=False, separators=(",", ":")) + "\n")
        if self.echo:
            tail = {k: v for k, v in merged.items() if k not in ("ts", "status", "name")}
            suffix = (" " + json.dumps(tail, ensure_ascii=False, default=str)) if tail else ""
            if len(suffix) > 800:
                suffix = suffix[:797] + "..."
            print(f"[{rec.ts}] {status:4s} {rec.name}{suffix}", flush=True)
        return rec

    def check(self, name: str, condition: Any, **fields: Any) -> ResultRecord:
        return self.record("PASS" if bool(condition) else "FAIL", name, **fields)

    def pass_(self, name: str, **fields: Any) -> ResultRecord:
        return self.record("PASS", name, **fields)

    def fail(self, name: str, **fields: Any) -> ResultRecord:
        return self.record("FAIL", name, **fields)

    def skip(self, name: str, reason: str = "", **fields: Any) -> ResultRecord:
        return self.record("SKIP", name, reason=reason, **fields)

    def info(self, name: str, **fields: Any) -> ResultRecord:
        return self.record("INFO", name, **fields)

    def summary(self) -> dict[str, int]:
        counts = Counter(r.status for r in self.records)
        return {key: int(counts.get(key, 0)) for key in self.STATUSES}

    def save_json(self) -> dict[str, Any]:
        """写 JSON（若设 json_path 则原子替换）；返回写入对象。"""
        obj = {"name": self.name, "generated_at": _now_iso(), "summary": self.summary(),
               "records": [r.to_dict() for r in self.records]}
        if self.json_path is not None:
            tmp = self.json_path.with_name(self.json_path.name + ".tmp")
            tmp.write_text(json.dumps(obj, ensure_ascii=False, indent=2), encoding="utf-8")
            os.replace(tmp, self.json_path)
        return obj

    def close(self) -> None:
        if self.json_path is not None:
            self.save_json()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class ProtocolModeError(RuntimeError):
    """业务模式与数据格式冲突。"""


class DeviceError(RuntimeError):
    def __init__(self, command, code):
        self.command, self.code = command, code
        super().__init__(f"命令 {command} 返回错误码 {code}")


def management_body(op: int, body: bytes, target: bytes | None) -> bytes:
    """2.2 所有后续管理请求带识别码。只接受最近一次 READ 确认的远端。"""
    if not CMD_READ <= op <= CMD_HISTORY:
        return body
    if ((op == CMD_APPLY and len(body) == 104) or op == CMD_START or
            (op == CMD_HISTORY and body[:1] == b"\x01")):
        if not target or len(target) != 8:
            raise ProtocolModeError("请先读取两端身份")
        return GATE + target + body
    return GATE + body


def read_target(body: bytes) -> bytes | None:
    if len(body) != 280:
        return None
    if body[58:64] != body[192:198] or body[52:58] != body[198:204]:
        raise ProtocolModeError("两端绑定身份不一致")
    return body[38:40] + body[192:198]


class Port:
    """单线程同步传输。每个实例单独维护缓冲和票号。串口读取须有短超时。"""

    def __init__(self, serial):
        self.serial = serial
        self.wire_mode = "raw"
        self.rx_mode = "auto"
        self.parser = FrameParser()
        self.seq = 0
        self.frames_rx = 0
        self.data = bytearray()
        self.can_in = []
        self.receipts = []
        self.stats = []
        self.target = None
        self.replies = []

    def set_rx_mode(self, mode):
        if mode not in ("auto", "raw", "protocol") or self.parser.pending:
            raise ProtocolModeError("解析模式无效或当前存在半帧")
        self.rx_mode = mode
        self.parser = FrameParser(transparent=mode == "auto")

    def set_wire_mode(self, mode, *, parse=True):
        if mode not in ("none", "raw", "packet", "can"):
            raise ProtocolModeError("业务模式无效")
        self.set_rx_mode("raw" if not parse else "protocol" if mode in ("can", "packet") else "auto")
        self.wire_mode = mode

    def feed(self, data):
        """转交 USB 收到的字节。严格帧模式下任何未解析字节均致测试失败。"""
        if self.rx_mode == "raw":
            self.data.extend(data)
            return
        frames, extra, discarded = self.parser.feed(data)
        if discarded:
            raise ValueError(f"丢弃了 {discarded} 字节，检查版本、CRC 和协议模式")
        self.data.extend(extra)
        self.frames_rx += len(frames)
        for fr in frames:
            if fr.type == TYPE_CAN_FRAME:
                self.can_in.append(decode_can_body(fr.body, seq=fr.seq))
            elif fr.type == TYPE_CAN_RESULT:
                self.receipts.append(parse_can_receipt(fr.body, seq=fr.seq))
            elif fr.type == TYPE_CAN_STATS:
                self.stats.append(parse_can_stats(fr.body, seq=fr.seq))
            elif fr.type == TYPE_USB_DATA:
                if fr.seq or not 1 <= len(fr.body) <= 900:
                    raise ValueError("USB 业务回复序号或长度无效")
                self.data.extend(fr.body)
            elif fr.type & 128:
                self.replies.append(fr)
            else:
                raise ValueError(f"意外帧类型 {fr.type}")

    def read_available(self):
        """读完本次快照中的字节，允许短读；新到字节留至下轮，空闲时不等待。"""
        remaining = self.serial.in_waiting
        if not remaining:
            return False
        while remaining:
            chunk = self.serial.read(remaining)
            if not chunk:
                raise TimeoutError("读取已到达的串口数据超时")
            self.feed(chunk)
            remaining -= len(chunk)
        return True

    def poll(self):
        if not self.read_available():
            time.sleep(0.001)

    def _take(self, queue):
        values = queue[:]
        queue.clear()
        return values

    def take_data(self):
        return bytes(self._take(self.data))

    def drain_can_frames(self):
        return self._take(self.can_in)

    def drain_can_receipts(self):
        return self._take(self.receipts)

    def drain_can_stats(self):
        return self._take(self.stats)

    def _next_seq(self):
        self.seq = self.seq % 65535 + 1
        return self.seq

    def write(self, data):
        if self.serial.write(data) != len(data):
            raise OSError("串口短写")

    def _wait(self, queue, seq, timeout):
        until = time.monotonic() + timeout
        while True:
            for i, item in enumerate(queue):
                if item.seq == seq:
                    return queue.pop(i)
            if time.monotonic() >= until:
                raise TimeoutError(f"等待序号 {seq} 超时")
            self.poll()

    def command(self, op, body=b"", *, timeout=3.0):
        if self.rx_mode == "raw":
            raise ProtocolModeError("严格透传时不支持管理命令")
        seq = self._next_seq()
        guarded = management_body(op, body, self.target)
        if op in (CMD_ENTER, CMD_READ, CMD_LEAVE, 5, 6, 9):
            self.target = None
        self.write(encode_frame(op, seq, guarded))
        fr = self._wait(self.replies, seq, timeout)
        if fr.type != (op | 128) or not fr.body:
            raise ValueError(f"命令 {op} 的应答错误")
        if fr.body[0]:
            raise DeviceError(op, fr.body[0])
        if op == CMD_READ:
            self.target = read_target(fr.body[1:])
        return fr.body[1:]

    def send_can(self, frame, *, receipt, seq=None):
        if self.wire_mode != "can":
            raise ProtocolModeError("当前端口未启用 CAN")
        if seq is None:
            seq = self._next_seq() if receipt else 0
        if bool(seq) != receipt:
            raise ValueError("票号仅用于请求回执")
        self.write(encode_frame(TYPE_CAN_FRAME, seq, frame.encode_body()))
        return seq

    def wait_can_receipt(self, seq, *, timeout=1.0):
        return self._wait(self.receipts, seq, timeout)

    def read_can_stats(self):
        seq = self._next_seq()
        self.write(encode_frame(TYPE_CAN_STATS, seq))
        return self._wait(self.stats, seq, 2.5)

    def send_bytes(self, data, *, chunk_size=900):
        if self.wire_mode not in ("raw", "packet"):
            raise ProtocolModeError("当前端口不承载字节流")
        if not 1 <= chunk_size <= 900:
            raise ValueError("分包范围 1..900 B")
        for i in range(0, len(data), chunk_size):
            part = data[i:i + chunk_size]
            self.write(part if self.wire_mode == "raw" else encode_frame(TYPE_USB_DATA, 0, part))
        return len(data)

    def exchange(self, data, *, expected=None, timeout=1.0, extra_grace=0.05):
        expected = data if expected is None else expected
        start = time.monotonic()
        self.send_bytes(data)
        sent = time.monotonic()
        while len(self.data) < len(expected) and time.monotonic() < sent + timeout:
            self.poll()
        tail = time.monotonic() + extra_grace
        while time.monotonic() < tail:
            self.poll()
        end = time.monotonic()
        received = self.take_data()
        return TransferResult(data, expected, received, received == expected, timeout, extra_grace,
                              (sent-start)*1000, (end-sent)*1000, (end-start)*1000)
