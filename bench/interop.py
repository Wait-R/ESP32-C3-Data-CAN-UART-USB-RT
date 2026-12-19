"""Run against the C host simulator built by device/tests/run.ps1. No USB access."""
import argparse
from pathlib import Path
import subprocess

import hwlib as H
from run import check


def exercise(executable):
    script = []

    def command(kind, body=b"", side="A"):
        script.append((kind, body, side))

    command(H.CMD_ENTER, H.GATE)
    command(H.CMD_READ)
    for preset in H.RADIO_MODES:
        a, b = H.wireless_configs(3, radio=preset)
        command(H.CMD_APPLY, a.pack() + b.pack())
        command(H.CMD_LEAVE)
        command(H.CMD_ENTER, H.GATE)
        command(H.CMD_RATE)
        command(H.CMD_START, bytes([H.TEST_KIND_THROUGHPUT]))
        command(H.CMD_RATE)
        command(H.CMD_TEST)
        command(H.CMD_STOP)

    command(H.CMD_APPLY, H.local_config(6).pack())
    command(H.CMD_LEAVE)
    command(H.CMD_ENTER, H.GATE)
    command(H.CMD_READ)
    command(H.CMD_RATE)
    command(H.CMD_LEAVE)
    command(H.TYPE_CAN_FRAME, H.CanFrame(0x123, b"bench").encode_body())
    # The simulator maps F to a failed TWAI completion with a missing ACK.
    command(H.TYPE_CAN_FRAME, H.CanFrame(0x1ABCDE, ext=True, rtr=True, dlc=5).encode_body(), "F")
    command(H.CMD_ENTER, H.GATE)
    command(H.CMD_APPLY, H.local_config(6, listen=1).pack())
    command(H.CMD_LEAVE)
    command(H.TYPE_CAN_FRAME, H.CanFrame(0x123).encode_body())
    command(H.TYPE_CAN_STATS)

    requests = "".join(f"{side}{H.encode_frame(op, i, body).hex()}\n"
                       for i, (op, body, side) in enumerate(script, 1))
    tickets = list(range(101, 117))
    requests += "A" + b"".join(H.encode_frame(H.TYPE_CAN_STATS, t) for t in tickets).hex() + "\n"
    result = subprocess.run([str(executable.resolve()), "--pipe"], text=True, input=requests,
                            capture_output=True, timeout=20, check=True)
    replies = result.stdout.splitlines()
    check(len(replies) == len(script) + 1, "模拟应答数量异常")
    batch = replies.pop()
    config = H.C3Config()
    outcomes = []
    for seq, ((op, body, _), line) in enumerate(zip(script, replies), 1):
        local, sep, remote = line.partition(" ")
        check(local and sep and not remote, f"模拟端口不符 #{seq}")
        reply = H.decode_frame(bytes.fromhex(local))
        check(seq == reply.seq, f"模拟应答序号不符 #{seq}")
        if op == H.TYPE_CAN_FRAME:
            check(reply.type == H.TYPE_CAN_RESULT, "未返回 CAN 回执")
            outcomes.append(H.parse_can_receipt(reply.body, seq=seq).code)
            continue
        if op == H.TYPE_CAN_STATS:
            check(reply.type == op, "未返回 CAN 统计")
            counts = H.parse_can_stats(reply.body, seq=seq)
            check([counts[k] for k in ("submitted", "tx_ok", "tx_fail", "ack_error", "tx_lost")]
                  == [2, 1, 1, 1, 1], f"统计错误 {counts.named}")
            continue
        check(reply.type == op | 128 and reply.body[:1] == b"\x00", f"管理应答失败 #{seq}")
        data = reply.body[1:]
        if op == H.CMD_READ:
            snaps = H.parse_snapshots(data)
            if config.mode == 6:
                check(not snaps.remote and snaps.local.cfg == config and snaps.local.config_via_usb
                      and snaps.local.radio_on is False, "M06 本机 USB 及射频状态不符")
            else:
                check(snaps.remote and all(s.cfg == H.C3Config() and s.synced for s in snaps),
                      "默认配置或关联状态不符")
        elif op == H.CMD_APPLY:
            config = H.C3Config.from_bytes(body[:52])
        elif op == H.CMD_RATE:
            if config.mode == 6:
                check(data == bytes([0, 0, 0, config.radio]), "M06 命令 15 与快照不匹配")
                continue
            # Simulator RSSI is -53 dBm so auto selects fast.
            selected = config.radio
            active = selected or 1
            check(data == bytes([active, active, 1, selected]) * 2, f"档位未生效 {data.hex()}")
        elif op == H.CMD_TEST:
            report = H.parse_test_result(data)
            check(report.is_throughput and report.elapsed and report.rx and
                  report.bytes_per_second == report.rx * 900000 // report.elapsed,
                  "吞吐报告错误")
    check(outcomes == [0, 1, 2], f"CAN 发送状态错误 {outcomes}")
    local, sep, remote = batch.partition(" ")
    parser = H.FrameParser(transparent=False)
    rows, extra, discarded = parser.feed(bytes.fromhex(local))
    check(sep and not (remote or extra or discarded or parser.pending)
          and [row.seq for row in rows] == tickets
          and all(row.type == H.TYPE_CAN_STATS and H.parse_can_stats(row.body).values == counts.values
                  for row in rows), "批量统计回复有遗漏、错序或计数变化")
    print(f"PASS {len(script) + len(tickets)} exchanges, four radio profiles, M06 and 16 queued stats")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("nodes", type=Path, help="path to the local host simulator")
    exercise(parser.parse_args().nodes)
