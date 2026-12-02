#!/usr/bin/env python3
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from core import Ctx, DemoError  # noqa: E402
from demos import DEMOS  # noqa: E402
from nicstat import QUEUE_IRQ, Bar, Config, probe  # noqa: E402
from tui import BOLD, CYAN, GREEN, GREY, RED, RESET, WHITE, YELLOW, pad  # noqa: E402

PORTS_FILE = "/run/nicdemo_ports"
ALIASES = {"fpga0": "enp1s0", "fpga1": "enp1s0d1", "nic0": "enp2s0f0", "nic1": "enp2s0f1"}
NAMES = {v: k for k, v in ALIASES.items()}
ORDER = ["linerate", "tso", "csum", "rss", "ntuple", "arfs", "pause", "filter", "vlan", "channels"]


def print_list() -> None:
    print(f"\n{BOLD}{WHITE}25G FPGA NIC demo features{RESET}\n")
    for i, d in enumerate(DEMOS, 1):
        print(f" {CYAN}{i:2d}. {pad(d.name, 9)}{RESET} {BOLD}{d.feature}{RESET}")
        print(f"     {d.shows}")
        print(f"     {GREY}visual: {d.visual}{RESET}")
    print(f"\n Run one:  {BOLD}sudo python3 sw/demo/nicdemo.py <name>{RESET}   (all: run every demo in order)")
    print(f" Before a demo:  {BOLD}sudo python3 sw/demo/nicdemo.py check{RESET}")
    print(f" If the NIC gets stuck:  {BOLD}sudo python3 sw/demo/nicdemo.py reset{RESET}")
    print(f" Pick the ports:  {BOLD}sudo python3 sw/demo/nicdemo.py ports{RESET}, then "
          f"{BOLD}setup --p0 fpga0 --p1 nic0{RESET}\n")


def run(cmd: str) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, shell=True, capture_output=True, text=True)


def check(cfg: Config) -> bool:
    ok = True
    p0, p1 = cfg.ifs
    ns = cfg.ns[1]

    def item(good: bool, text: str, fix: str = "", warn: bool = False) -> None:
        nonlocal ok
        if good:
            print(f"  {GREEN}✔{RESET} {text}")
            return
        mark = f"{YELLOW}!{RESET}" if warn else f"{RED}✖{RESET}"
        print(f"  {mark} {text}" + (f"\n      {GREY}{fix}{RESET}" if fix else ""))
        if not warn:
            ok = False

    print(f"\n{BOLD}Preflight{RESET}")
    for tool in ("ip", "ethtool", "iperf3", "tcpdump", "taskset", "lspci"):
        item(shutil.which(tool) is not None, f"{tool} installed", f"sudo apt install {tool}", warn=tool in ("tcpdump", "lspci"))
    item(os.path.exists(f"/sys/class/net/{p0}"), f"{p0} in the root netns", "sudo python3 sw/demo/nicdemo.py setup")
    item(os.path.exists(f"/run/netns/{ns}"), f"netns {ns} exists", "sudo python3 sw/demo/nicdemo.py setup")
    item(run(f"ip netns exec {ns} test -e /sys/class/net/{p1}").returncode == 0, f"{p1} in netns {ns}",
         "sudo python3 sw/demo/nicdemo.py setup")
    item(cfg.ips[0] in run(f"ip -4 addr show dev {p0}").stdout, f"{p0} has {cfg.ips[0]}")
    item(cfg.ips[1] in run(f"ip netns exec {ns} ip -4 addr show dev {p1}").stdout, f"{p1} has {cfg.ips[1]}")
    item(run(f"ping -c 1 -w 10 {cfg.ips[1]}").returncode == 0, f"ping {cfg.ips[0]} → {cfg.ips[1]}",
         "check the cable / carrier; see the hw-test recovery steps")
    for p in range(2):
        item(bool(cfg.drivers[p]), f"p{p} {NAMES.get(cfg.ifs[p], cfg.ifs[p])} ({cfg.ifs[p]}) driver: {cfg.drivers[p] or 'not found'}",
             "sudo python3 sw/demo/nicdemo.py setup (with the same --p0/--p1)")
    fpga_ports = [p for p in range(2) if cfg.fpga(p)]
    bar = Bar(cfg.pci) if fpga_ports else None
    if bar and bar.error:
        item(False, f"BAR0 of {cfg.pci} readable", bar.error)
    elif bar:
        for p in fpga_ports:
            st = bar.status(cfg.hw_ports[p])
            item(st != 0xFFFFFFFF and bool(st & 1), f"{cfg.ifs[p]} RX PCS locked (status {st:#x})",
                 "0xffffffff means the FPGA was reprogrammed under the driver: rmmod, PCI reset, reload")
    lnk = run(f"lspci -s {cfg.pci} -vv").stdout if fpga_ports else ""
    m = re.search(r"LnkSta:\s+Speed ([\d.]+GT/s)[^,]*, Width (x\d+)", lnk)
    if m:
        item(m.group(1) == "8GT/s" and m.group(2) == "x8", f"PCIe link {m.group(1)} {m.group(2)}",
             "Gen2 caps RX at ~20 Gb/s and causes drops: retrain the root port to Gen3 before benchmarking")
    elif fpga_ports:
        item(False, "PCIe link status readable", "lspci -vv needs root", warn=True)
    irqb = run("systemctl is-active irqbalance").stdout.strip()
    item(irqb != "active", "irqbalance stopped", "sudo systemctl stop irqbalance (it moves the IRQs the steering demos pin)",
         warn=True)
    stale = run("pgrep -af '[i]perf3 -s -p 53'").stdout.strip()
    item(not stale, "no leftover demo iperf3 servers", "sudo pkill -f '[i]perf3 -s -p 53'", warn=True)
    print()
    return ok


def ns_ip(ns: str) -> str:
    return f"ip -n {ns}" if ns else "ip"


def ns_devs(ns: str) -> list[str]:
    out = []
    for line in run(f"{ns_ip(ns)} -o link show").stdout.splitlines():
        parts = line.split()
        if len(parts) > 1:
            out.append(parts[1].rstrip(":").split("@")[0])
    return out


def port_name(arg: str | None, default: str) -> str:
    return ALIASES.get(arg, arg) if arg else default


def read_ports() -> tuple[str, str] | None:
    try:
        with open(PORTS_FILE) as f:
            parts = f.read().split()
    except OSError:
        return None
    return (parts[0], parts[1]) if len(parts) == 2 else None


def ports(cfg: Config) -> None:
    script = (
        "for i in /sys/class/net/*; do d=$(readlink $i/device/driver) || continue; "
        "echo $(basename $i) $(basename $d) $(cat $i/carrier 2>/dev/null || echo down); done"
    )
    pair = " → ".join(NAMES.get(i, i) for i in read_ports() or cfg.ifs)
    print(f"\n{BOLD}Ports{RESET}  {GREY}(saved pair: {pair}){RESET}")
    for ns in dict.fromkeys(("", cfg.ns[1])):
        wrap = f"ip netns exec {ns} " if ns else ""
        for line in run(f"{wrap}sh -c '{script}'").stdout.splitlines():
            name, driver, carrier = (line.split() + ["", "", ""])[:3]
            if driver not in QUEUE_IRQ:
                continue
            role = {cfg.ifs[0]: "p0 sender", cfg.ifs[1]: "p1 receiver"}.get(name, "")
            link = {"1": f"{GREEN}link up{RESET}", "down": f"{GREY}down   {RESET}"}.get(carrier, f"{RED}no link{RESET}")
            print(f"  {BOLD}{pad(NAMES.get(name, ''), 6)}{RESET} {pad(name, 10)} {pad(driver, 8)} {pad(ns or 'root', 6)} "
                  f"{link}  {CYAN}{role}{RESET}")
    print(f"\n {GREY}switch: sudo python3 sw/demo/nicdemo.py setup --p0 fpga0 --p1 nic0  (any of {', '.join(ALIASES)}){RESET}\n")


def setup(cfg: Config) -> None:
    p1 = cfg.ifs[1]
    ns = cfg.ns[1]
    cmds = []
    if not os.path.exists(f"/run/netns/{ns}"):
        cmds.append(f"ip netns add {ns}")
    for n in dict.fromkeys(cfg.ns):
        for line in run(f"{ns_ip(n)} -o -4 addr show").stdout.splitlines():
            parts = line.split()
            if len(parts) > 3 and parts[3].split("/")[0] in cfg.ips:
                cmds.append(f"{ns_ip(n)} addr del {parts[3]} dev {parts[1]}")
    cmds += [f"ip -n {ns} link set dev {d} netns 1" for d in ns_devs(ns) if d not in ("lo", p1)]
    if os.path.exists(f"/sys/class/net/{p1}"):
        cmds.append(f"ip link set dev {p1} netns {ns}")
    cmds.append(f"ip -n {ns} link set lo up")
    for p in range(2):
        ipc = ns_ip(cfg.ns[p])
        ethc = f"ip netns exec {cfg.ns[p]} ethtool" if cfg.ns[p] else "ethtool"
        if not cfg.fpga(p) and cfg.fpga(1 - p):
            cmds += [
                f"{ethc} -s {cfg.ifs[p]} autoneg off speed 25000 duplex full",
                f"{ethc} --set-fecparam {cfg.ifs[p]} encoding off",
            ]
        elif not cfg.fpga(p):
            cmds += [f"{ethc} -s {cfg.ifs[p]} autoneg on", f"{ethc} --set-fecparam {cfg.ifs[p]} encoding auto"]
        cmds += [f"{ipc} addr replace {cfg.ips[p]}/24 dev {cfg.ifs[p]}", f"{ipc} link set dev {cfg.ifs[p]} up"]
    with open(PORTS_FILE, "w") as f:
        f.write(f"{cfg.ifs[0]} {cfg.ifs[1]}\n")
    for cmd in cmds:
        print(f"{GREY}${RESET} {cmd}")
        r = run(cmd)
        if r.returncode:
            print(f"  {RED}{r.stderr.strip()}{RESET}")
    print(f"\n{GREY}iperf3 servers are started by each demo on ports 5310-5316.{RESET}")


def reset(cfg: Config) -> None:
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    ko = os.path.join(root, "bazel-bin", "sw", "driver", "eth_xdma.ko")
    if not os.path.exists(ko):
        sys.exit(f"{ko} not found: build it once with bazel run //sw/driver:install")
    cmds = [
        "pkill -f '[i]perf3'",
        "pkill -f 'sw/demo/(flowtx|flowrx|rawtx)[.]py'",
        "pkill -f '[w]hile True: pass'",
    ]
    cmds += [f"ip netns del {n}" for n in ("nic_hwtest_dut", "nic_hwtest_far") if os.path.exists(f"/run/netns/{n}")]
    if os.path.exists("/sys/module/eth_xdma"):
        cmds.append("rmmod eth_xdma")
    cmds += [f"echo 1 > /sys/bus/pci/devices/{cfg.pci}/reset", f"insmod {ko}"]
    for cmd in cmds:
        print(f"{GREY}${RESET} {cmd}")
        r = run(cmd)
        if r.returncode and r.stderr.strip():
            print(f"  {RED}{r.stderr.strip()}{RESET}")
    for _ in range(50):
        if all(os.path.exists(f"/sys/class/net/{i}") for p, i in enumerate(cfg.ifs) if cfg.fpga(p) or not cfg.drivers[p]):
            break
        time.sleep(0.2)
    setup(cfg)
    for _ in range(30):
        if run(f"ping -c 1 -W 1 {cfg.ips[1]}").returncode == 0:
            break
        time.sleep(0.5)


def run_demo(name: str, cfg: Config, args) -> tuple[bool, list[str]]:
    demo = next(d for d in DEMOS if d.name == name)
    ctx = Ctx(cfg, args)
    failure = ""
    try:
        ctx.open()
        demo.fn(ctx)
    except KeyboardInterrupt:
        failure = "interrupted"
    except (DemoError, OSError, subprocess.SubprocessError) as e:
        failure = str(e)
    finally:
        errors = ctx.close()
    if not ctx.title:
        ctx.title = demo.feature
    for line in ctx.summary():
        print(line)
    if failure:
        print(f" {RED}{demo.name}: {failure}{RESET}")
    for e in errors:
        print(f" {YELLOW}{e}{RESET}")
    if not errors:
        print(f" {GREY}settings restored{RESET}")
    return not failure, ([failure] if failure else []) + ctx.headlines


def recap(results: list[tuple[str, bool, list[str]]]) -> None:
    print(f"\n{BOLD}{WHITE}══ Recap ══{RESET}")
    for name, ok, lines in results:
        mark = f"{GREEN}✔{RESET}" if ok else f"{RED}✖{RESET}"
        print(f" {mark} {BOLD}{pad(name, 9)}{RESET} {lines[0] if lines else ''}")
        for line in lines[1:]:
            print(f"   {pad('', 9)} {line}")
    print()


def main() -> None:
    names = [d.name for d in DEMOS]
    ap = argparse.ArgumentParser(
        description="Visual feature demos for the 25G FPGA NIC",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="demos: " + ", ".join(names),
    )
    ap.add_argument("demo", choices=["list", "check", "setup", "reset", "ports", "all"] + names)
    ap.add_argument("--p0", help="sending port in the root netns: fpga0, fpga1, nic0, nic1 or an ifname (default: saved pair, else fpga0)")
    ap.add_argument("--p1", help="receiving port moved into netns peer (default: saved pair, else fpga1)")
    ap.add_argument("--secs", type=float, default=0, help="seconds per phase (default: per demo)")
    ap.add_argument("--auto", action="store_true", help="don't wait for Enter between phases")
    ap.add_argument("--quick", action="store_true", help="run straight through with 4 s phases (implies --auto)")
    ap.add_argument("--streams", type=int, default=2, help="iperf3 streams for linerate")
    ap.add_argument("--bidir", action="store_true", help="linerate: both directions at once")
    ap.add_argument("--tx-cpu", type=int, default=1, help="sender core")
    ap.add_argument("--rx-cpu", type=int, default=3, help="receiver core (and the starved core for pause)")
    ap.add_argument("--hog", choices=["nice", "rt", "none"], default="nice", help="pause: how to starve the RX core")
    ap.add_argument("--udp", action="store_true", help="pause: UDP blast instead of TCP")
    ap.add_argument("--queues", type=int, default=3, help="rss/ntuple/arfs: RX queues on port 1")
    ap.add_argument("--flows", type=int, default=12, help="rss/ntuple: TCP flows")
    ap.add_argument("--flow-rate", type=float, default=200e6, help="rss/ntuple: bits/s per flow")
    ap.add_argument("--rate", default="2G", help="arfs: iperf3 -b rate")
    ap.add_argument("--pps", type=int, default=100000, help="filter: frames/s")
    ap.add_argument("--vid", type=int, default=100, help="vlan: VLAN id")
    args = ap.parse_args()
    if args.demo == "ntuple" and args.flows == 12:
        args.flows = 6
    if args.quick and args.demo != "dash":
        args.auto = True
        args.secs = args.secs or 4

    if args.demo == "list":
        print_list()
        return
    if os.geteuid() != 0:
        sys.exit("run with sudo: the demos program ethtool, IRQ affinity and read the NIC BAR")
    saved = read_ports() or Config.ifs
    p0 = port_name(args.p0, saved[0])
    p1 = port_name(args.p1, saved[1])
    if p0 == p1:
        sys.exit(f"--p0 and --p1 are both {p0}: pick two different ports")
    cfg = Config(ifs=(p0, p1))
    probe(cfg)
    if args.demo == "ports":
        ports(cfg)
        return
    if args.demo == "setup":
        setup(cfg)
        probe(cfg)
        check(cfg)
        return
    if args.demo == "check":
        sys.exit(0 if check(cfg) else 1)
    if args.demo == "reset":
        reset(cfg)
        probe(cfg)
        sys.exit(0 if check(cfg) else 1)

    todo = ORDER if args.demo == "all" else [args.demo]
    results = []
    for i, name in enumerate(todo):
        ok, lines = run_demo(name, cfg, args)
        results.append((name, ok, lines))
        if not ok and args.demo == "all":
            break
        if i + 1 < len(todo) and not args.auto:
            try:
                input(f"{YELLOW}▶ Enter for the next demo ({todo[i + 1]}), Ctrl-C to stop{RESET} ")
            except (KeyboardInterrupt, EOFError):
                print()
                break
    if len(todo) > 1:
        recap(results)


if __name__ == "__main__":
    main()
