"""Windows 本机台架入口。setup / selftest 不访问串口，list 只枚举 USB。"""
from datetime import datetime
from pathlib import Path
import subprocess
import sys

import run as R

HERE = Path(__file__).resolve().parent
PYTHON = HERE / ".venv" / "Scripts" / "python.exe"
WHEEL = HERE / "wheels" / "pyserial-3.5-py2.py3-none-any.whl"
WIRING = {
    "check": "两板分别接原生 USB 和天线，无需信号线。确认两端已设为 M06。",
    "can": "仅 CAN_H 对 CAN_H、CAN_L 对 CAN_L、GND 对 GND。各有 120 Ω 终端，断开 UART。",
    "can-config": "两端 2.2.1，M06 500 kbit/s 正常收发。仅两节点 H 对 H、L 对 L 和 GND，各有 120 Ω 终端。断开 UART。M05 探针将让每端各发生一次预期无 ACK 发送失败。",
    "uart": "仅 A 板 TX 接本板 RX、B 板 TX 接本板 RX。两板之间不连线。",
    "radio": "仅 B 板 TX 接本板 RX，A 不接跳线，两板之间不连线。要求两端固件 2.2.x 且已互绑。",
}


def selftest(python=sys.executable):
    return subprocess.call([str(python), "-B", "-m", "unittest", "discover",
                            "-s", str(HERE), "-p", "test_*.py", "-v"], cwd=HERE)


def setup():
    if not PYTHON.is_file():
        subprocess.run([sys.executable, "-I", "-m", "venv", str(HERE / ".venv")], check=True)
    pip = [str(PYTHON), "-I", "-m", "pip", "--disable-pip-version-check", "--no-cache-dir", "install",
           "--require-hashes", "--only-binary=:all:", "--no-deps", "-r", str(HERE / "requirements.txt")]
    if WHEEL.is_file():
        pip += ["--no-index", "--find-links", str(WHEEL.parent)]
    subprocess.run(pip, check=True)
    subprocess.run([str(PYTHON), "-I", "-c",
                    "import serial; from serial.tools import list_ports; "
                    "print('pySerial', serial.VERSION); raise SystemExit(serial.VERSION != '3.5')"], check=True)
    return selftest(PYTHON)


def enumerate_usb():
    from serial.tools.list_ports import comports

    return list(comports())


def show_devices(devices):
    print("原生 USB 候选设备（303A:1001），仅枚举，不打开端口。")
    choices = []
    for d in devices:
        if (d.vid, d.pid) != (0x303A, 0x1001):
            continue
        try:
            mac = R.normalize_mac(d.serial_number)
        except ValueError:
            print(f"    {d.device} 缺少有效的完整序列号，不能作为目标")
            continue
        choices.append(mac)
        print(f"  {len(choices)}. {d.device}  {mac}")
    if not choices:
        print("未发现合适设备。检查原生 USB 数据线和设备管理器。")
    return choices


def execute(suite, options):
    report = HERE / "reports" / (datetime.now().strftime("%Y%m%d-%H%M%S-%f") + "-" + suite + ".json")
    print(f"报告路径  {report}", flush=True)
    result = R.main([suite, *options, "--report", str(report)])
    print("通过" if result == 0 else "未通过，请检查报告中的 FAIL 和两端的配置恢复状态。")
    return result


def interactive(suite):
    devices = enumerate_usb()
    choices = show_devices(devices)
    if len(choices) < 2:
        print("该项目需要两块板。请先按 WINDOWS.md 分别辨认两板，再同时接入。")
        return 2
    print("只使用独立测试板。不要互接电源、连接现场设备或带电改线。接线不符请退出。")
    print(WIRING[suite.removesuffix("-load")])
    pair = []
    for label in "AB":
        index = input(f"选择 {label} 板的列表序号，留空取消  ").strip()
        if not index.isdecimal() or not 1 <= int(index) <= len(choices):
            return 2
        pair.append(choices[int(index) - 1])
    R.devices_for(pair, devices)
    options = ["--mac-a", pair[0], "--mac-b", pair[1]]
    if suite == "can-config":
        cycles = input("每端读取及同值保存轮数，1 至 100，回车默认 10  ").strip() or "10"
        if not cycles.isdecimal() or not 1 <= int(cycles) <= 100:
            print("轮数无效")
            return 2
        options.extend(["--cycles", cycles])
    if suite.endswith("-load"):
        seconds = input("每轮持续秒数，1 至 600，回车默认 10  ").strip() or "10"
        if not seconds.isdecimal() or not 1 <= int(seconds) <= 600:
            print("时长无效")
            return 2
        options.extend(["--seconds", seconds])
    print(f"项目 {suite}    A {pair[0]}    B {pair[1]}")
    print("进入配置会暂停业务并清空缓存。请关闭所有占用这两个端口的程序。")
    if suite != "check":
        print("测试将保存临时参数并发送数据，结束时尝试恢复。请先导出配置。")
    if input("确认设备、接线及影响后输入 OK，其他输入退出  ").strip() != "OK":
        print("已取消，未打开串口。")
        return 2
    return execute(suite, options)


def main(argv):
    if not argv:
        print("C3Link 双板验收  |  首次使用请在 PowerShell 执行 .\\bench\\start.cmd setup")
        print("selftest  离线自检    list  枚举 USB    check  双板预检")
        print("can / uart / radio  基础测试    can-load / uart-load / radio-load  持续测试")
        print("can-config  本机配置、暂停隔离、参数切换与恢复")
        argv = [input("按 WINDOWS.md 接线后输入一个项目名，留空退出  ").strip()]
        if not argv[0]:
            return 0
    op, *options = argv
    if op == "setup" and not options:
        return setup()
    if op == "selftest" and not options:
        return selftest()
    if op == "list" and not options:
        show_devices(enumerate_usb())
        return 0
    if op in R.SUITES:
        if not options:
            return interactive(op)
        if any(s == "--report" or s.startswith("--report=") for s in options):
            raise ValueError("此入口自动生成报告。自定义路径请直接使用 run.py。")
        return execute(op, options)
    print("用法  start.cmd setup | selftest | list | " + " | ".join(R.SUITES))
    return 0 if op in ("--help", "-h") else 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv[1:]))
    except (KeyboardInterrupt, EOFError):
        print("已中断，若测试已开始请核对配置恢复记录。")
        sys.exit(1)
    except (ImportError, OSError, subprocess.CalledProcessError, R.CheckFailed, ValueError) as exc:
        print(f"无法执行  {exc}。请查看 WINDOWS.md，首次使用先执行 start.cmd setup。", file=sys.stderr)
        sys.exit(1)
