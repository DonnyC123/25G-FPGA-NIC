from __future__ import annotations

import mmap
import os
import struct
import subprocess
import time
from dataclasses import dataclass, field

PORT_STRIDE = 0x400
REG_STATUS = 0x80
REGS = {
    "ovf": 0x84,
    "crc": 0x88,
    "pcs": 0x8C,
    "undersize": 0x90,
    "filtered": 0x94,
    "rx_pause": 0x98,
    "tx_pause": 0x9C,
}
STATS = {
    "ovf": ("brb_discards", "no_buff_discards"),
    "crc": ("rx_crc_errors",),
    "pcs": ("rx_align_errors", "rx_carrier_errors"),
    "undersize": ("rx_undersize_packets",),
    "filtered": ("mac_filter_discards",),
    "rx_pause": ("rx_pause_frames",),
    "tx_pause": ("tx_pause_frames",),
}
FPGA_DRIVER = "eth_mod"
QUEUE_IRQ = {FPGA_DRIVER: "rx", "qede": "fp"}
WIRE_OVERHEAD = 24
LINE_GBPS = 25.0


@dataclass
class Config:
    ifs: tuple[str, str] = (
        os.environ.get("NIC_P0", "enp1s0"),
        os.environ.get("NIC_P1", "enp1s0d1"),
    )
    ns: tuple[str, str] = ("", os.environ.get("NIC_NS", "peer"))
    ips: tuple[str, str] = (
        os.environ.get("NIC_IP0", "10.25.0.1"),
        os.environ.get("NIC_IP1", "10.25.0.2"),
    )
    pci: str = os.environ.get("NIC_PCI", "0000:01:00.0")
    ncpu: int = field(default_factory=lambda: os.cpu_count() or 4)
    drivers: tuple[str, str] = (FPGA_DRIVER, FPGA_DRIVER)
    hw_ports: tuple[int, int] = (0, 1)

    def fpga(self, p: int) -> bool:
        return self.drivers[p] == FPGA_DRIVER

    def rxq_prefix(self, p: int) -> str:
        return f"{self.ifs[p]}-{QUEUE_IRQ.get(self.drivers[p], 'rx')}-"

    def rxq_irq(self, p: int, q: int) -> str:
        return f"{self.rxq_prefix(p)}{q}"


def in_ns(ns: str, argv: list[str]) -> list[str]:
    return ["ip", "netns", "exec", ns] + argv if ns else argv


def probe(cfg: Config) -> None:
    drivers = []
    hw = []
    for p, ifname in enumerate(cfg.ifs):
        script = f"basename $(readlink /sys/class/net/{ifname}/device/driver) && cat /sys/class/net/{ifname}/dev_port"
        out = []
        for ns in dict.fromkeys((cfg.ns[p], "")):
            r = subprocess.run(in_ns(ns, ["sh", "-c", script]), capture_output=True, text=True)
            out = r.stdout.split()
            if r.returncode == 0 and len(out) == 2:
                break
        drivers.append(out[0] if out else "")
        hw.append(int(out[1]) if len(out) == 2 and out[1].isdigit() else p)
    cfg.drivers = (drivers[0], drivers[1])
    cfg.hw_ports = (hw[0], hw[1])


def parse_ethtool_stats(text: str) -> dict[str, int]:
    raw = {}
    for line in text.splitlines():
        name, sep, val = line.rpartition(":")
        if sep and val.strip().isdigit():
            raw[name.strip()] = int(val)
    return {k: sum(raw.get(n, 0) for n in names) for k, names in STATS.items()}


class Bar:
    def __init__(self, pci: str) -> None:
        self.m: mmap.mmap | None = None
        self.error = ""
        try:
            fd = os.open(f"/sys/bus/pci/devices/{pci}/resource0", os.O_RDWR | os.O_SYNC)
            try:
                self.m = mmap.mmap(fd, 0x1000)
            finally:
                os.close(fd)
        except OSError as e:
            self.error = str(e)

    def rd(self, off: int) -> int:
        if self.m is None:
            return 0
        return struct.unpack_from("<I", self.m, off)[0]

    def port(self, p: int) -> dict[str, int]:
        base = p * PORT_STRIDE
        return {k: self.rd(base + off) for k, off in REGS.items()}

    def status(self, p: int) -> int:
        return self.rd(p * PORT_STRIDE + REG_STATUS)


def parse_net_dev(text: str) -> dict[str, dict[str, int]]:
    out = {}
    for line in text.splitlines()[2:]:
        name, _, rest = line.partition(":")
        f = [int(x) for x in rest.split()]
        if len(f) < 16:
            continue
        out[name.strip()] = {
            "rx_bytes": f[0],
            "rx_packets": f[1],
            "rx_drop": f[3],
            "tx_bytes": f[8],
            "tx_packets": f[9],
            "tx_drop": f[11],
        }
    return out


def parse_interrupts(text: str, prefixes: tuple[str, ...]) -> dict[str, tuple[int, int]]:
    out = {}
    for line in text.splitlines()[1:]:
        parts = line.split()
        if not parts or not parts[0].endswith(":") or not parts[0][:-1].isdigit():
            continue
        name = parts[-1]
        if not name.startswith(prefixes):
            continue
        total = 0
        for tok in parts[1:]:
            if not tok.isdigit():
                break
            total += int(tok)
        out[name] = (int(parts[0][:-1]), total)
    return out


def parse_cpus(text: str) -> list[tuple[int, int, int]]:
    out = []
    for line in text.splitlines():
        if not line.startswith("cpu") or line.startswith("cpu "):
            continue
        f = [int(x) for x in line.split()[1:]]
        total = sum(f[:8])
        idle = f[3] + f[4]
        out.append((total - idle, f[6], total))
    return out


def parse_retrans(text: str) -> int:
    lines = [ln.split() for ln in text.splitlines() if ln.startswith("Tcp:")]
    if len(lines) < 2:
        return 0
    return int(lines[1][lines[0].index("RetransSegs")])


def read(path: str) -> str:
    with open(path) as f:
        return f.read()


@dataclass
class Snap:
    t: float
    dev: list[dict[str, int]]
    extra: dict[str, dict[str, int]]
    reg: list[dict[str, int]]
    irq: dict[str, tuple[int, int]]
    cpu: list[tuple[int, int, int]]
    retrans: int


class Sampler:
    def __init__(self, cfg: Config) -> None:
        self.cfg = cfg
        self.bar = Bar(cfg.pci) if cfg.fpga(0) or cfg.fpga(1) else None
        self.ns_proc: subprocess.Popen | None = None
        if cfg.ns[1]:
            self.ns_proc = subprocess.Popen(
                ["ip", "netns", "exec", cfg.ns[1], "sleep", "infinity"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            time.sleep(0.1)

    def close(self) -> None:
        if self.ns_proc:
            self.ns_proc.kill()
            self.ns_proc.wait()
            self.ns_proc = None

    def proc_path(self, p: int, name: str) -> str:
        if self.cfg.ns[p] and self.ns_proc:
            return f"/proc/{self.ns_proc.pid}/net/{name}"
        return f"/proc/self/net/{name}"

    def port_regs(self, p: int) -> dict[str, int]:
        if self.cfg.fpga(p) and self.bar:
            return self.bar.port(self.cfg.hw_ports[p])
        argv = ["ethtool", "-S", self.cfg.ifs[p]]
        if self.cfg.ns[p] and self.ns_proc:
            argv = ["nsenter", f"--net=/proc/{self.ns_proc.pid}/ns/net"] + argv
        r = subprocess.run(argv, capture_output=True, text=True)
        return parse_ethtool_stats(r.stdout)

    def snap(self) -> Snap:
        devs = [parse_net_dev(read(self.proc_path(p, "dev"))) for p in range(2)]
        empty = {"rx_bytes": 0, "rx_packets": 0, "rx_drop": 0, "tx_bytes": 0, "tx_packets": 0, "tx_drop": 0}
        extra = {}
        for d in devs:
            extra.update(d)
        return Snap(
            t=time.monotonic(),
            dev=[devs[p].get(self.cfg.ifs[p], empty) for p in range(2)],
            extra=extra,
            reg=[self.port_regs(p) for p in range(2)],
            irq=parse_interrupts(read("/proc/interrupts"), tuple(f"{i}-" for i in self.cfg.ifs)),
            cpu=parse_cpus(read("/proc/stat")),
            retrans=parse_retrans(read("/proc/self/net/snmp")),
        )


class Rates:
    def __init__(self, a: Snap, b: Snap) -> None:
        self.a = a
        self.b = b
        self.dt = max(1e-6, b.t - a.t)

    def dev(self, p: int, key: str) -> float:
        return (self.b.dev[p][key] - self.a.dev[p][key]) / self.dt

    def extra(self, name: str, key: str) -> float:
        if name not in self.a.extra or name not in self.b.extra:
            return 0.0
        return (self.b.extra[name][key] - self.a.extra[name][key]) / self.dt

    def gbps_rx(self, p: int) -> float:
        return self.dev(p, "rx_bytes") * 8 / 1e9

    def gbps_tx(self, p: int) -> float:
        return self.dev(p, "tx_bytes") * 8 / 1e9

    def wire_gbps_rx(self, p: int) -> float:
        return (self.dev(p, "rx_bytes") + WIRE_OVERHEAD * self.dev(p, "rx_packets")) * 8 / 1e9

    def reg(self, p: int, key: str) -> float:
        return ((self.b.reg[p][key] - self.a.reg[p][key]) & 0xFFFFFFFF) / self.dt

    def irq(self, name: str) -> float:
        if name not in self.a.irq or name not in self.b.irq:
            return 0.0
        return max(0, self.b.irq[name][1] - self.a.irq[name][1]) / self.dt

    def _cpu(self, c: int, idx: int) -> float:
        if c >= len(self.a.cpu) or c >= len(self.b.cpu):
            return 0.0
        total = self.b.cpu[c][2] - self.a.cpu[c][2]
        if total <= 0:
            return 0.0
        return 100.0 * (self.b.cpu[c][idx] - self.a.cpu[c][idx]) / total

    def cpu_busy(self, c: int) -> float:
        return self._cpu(c, 0)

    def cpu_softirq(self, c: int) -> float:
        return self._cpu(c, 1)

    def retrans(self) -> float:
        return max(0, self.b.retrans - self.a.retrans) / self.dt
