from __future__ import annotations

import json
import random
import re
import subprocess
import sys
import threading
import time
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Sequence

from nicstat import Config, Rates, Sampler, Snap
from tui import (
    BLUE,
    BOLD,
    CYAN,
    GREY,
    MAGENTA,
    PHASE_COLORS,
    QUEUE_COLORS,
    RED,
    RESET,
    WHITE,
    YELLOW,
    Screen,
    bar,
    count,
    pad,
    rpad,
    rule,
    si,
    spark,
    term_size,
    vlen,
)

HERE = Path(__file__).resolve().parent

FEATURES = {
    "tx": "tx-checksumming",
    "rx": "rx-checksumming",
    "sg": "scatter-gather",
    "tso": "tcp-segmentation-offload",
    "gso": "generic-segmentation-offload",
    "gro": "generic-receive-offload",
    "rxvlan": "rx-vlan-offload",
    "txvlan": "tx-vlan-offload",
    "ntuple": "ntuple-filters",
    "rxhash": "receive-hashing",
}


class DemoError(Exception):
    pass


@dataclass
class Metric:
    key: str
    label: str
    fn: Callable[[Rates], float]
    unit: str = ""
    vmax: float | None = None
    color: str = CYAN
    total: str | None = None
    fmt: Callable[[float], str] | None = None


@dataclass
class PhaseResult:
    title: str
    avg: dict[str, float]
    total: dict[str, float]
    extra: dict = field(default_factory=dict)
    tag: str = ""

    @property
    def name(self) -> str:
        return self.tag or self.title


Panel = Callable[[Rates, float], list]
Action = tuple


def parse_cpu_list(text: str) -> list[int]:
    cpus = []
    for part in text.strip().split(","):
        if not part:
            continue
        lo, _, hi = part.partition("-")
        cpus.extend(range(int(lo), int(hi or lo) + 1))
    return cpus


class Ctx:
    def __init__(self, cfg: Config, args) -> None:
        self.cfg = cfg
        self.args = args
        self.screen = Screen()
        self.log: deque[str] = deque(maxlen=4)
        self.procs: list[subprocess.Popen] = []
        self.undo: list[tuple[str, Callable[[], object]]] = []
        self.saved: dict[tuple, Any] = {}
        self.sampler: Sampler | None = None
        self.title = ""
        self.phase_idx = 0
        self.phase_total = 0
        self.results: list[PhaseResult] = []
        self.summary_metrics: list[Metric] = []
        self.headlines: list[str] = []
        self.summary_extra: list[str] = []
        self.last_lines: list[str] = []
        self.interval = 0.5

    def open(self) -> None:
        sampler = Sampler(self.cfg)
        self.sampler = sampler
        if sampler.bar and sampler.bar.error:
            self.log.append(f"warning: BAR0 not readable ({sampler.bar.error}); NIC counters read 0")
        self.screen.enter()

    def close(self) -> list[str]:
        self.screen.leave()
        self.stop_procs()
        errors = []
        for desc, fn in reversed(self.undo):
            try:
                fn()
            except Exception as e:
                errors.append(f"restore {desc}: {e}")
        self.undo.clear()
        if self.sampler:
            self.sampler.close()
        return errors

    def on_exit(self, desc: str, fn: Callable[[], object]) -> None:
        self.undo.append((desc, fn))

    def ifname(self, p: int) -> str:
        return self.cfg.ifs[p]

    def wrap(self, cmd: str, p: int | None) -> str:
        if p is not None and self.cfg.ns[p]:
            return f"ip netns exec {self.cfg.ns[p]} {cmd}"
        return cmd

    def sh(self, cmd: str, p: int | None = None, check: bool = True, show: bool = True, timeout: float = 30) -> str:
        if show:
            where = self.cfg.ns[p] if p is not None and self.cfg.ns[p] else "host"
            self.log.append(f"{where}$ {cmd}")
        r = subprocess.run(self.wrap(cmd, p), shell=True, capture_output=True, text=True, timeout=timeout)
        if check and r.returncode:
            raise DemoError(f"{self.wrap(cmd, p)}: {(r.stderr or r.stdout).strip()}")
        return r.stdout

    def spawn(
        self,
        argv: Sequence[str],
        p: int | None = None,
        cpu: int | None = None,
        prefix: Sequence[str] = (),
        stdout=subprocess.DEVNULL,
    ) -> subprocess.Popen:
        full = list(prefix) + list(argv)
        if cpu is not None:
            full = ["taskset", "-c", str(cpu)] + full
        if p is not None and self.cfg.ns[p]:
            full = ["ip", "netns", "exec", self.cfg.ns[p]] + full
        proc = subprocess.Popen(
            full, stdout=stdout, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL, start_new_session=True
        )
        self.procs.append(proc)
        return proc

    def stop(self, proc: subprocess.Popen) -> None:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        if proc in self.procs:
            self.procs.remove(proc)

    def stop_procs(self) -> None:
        for proc in reversed(list(self.procs)):
            self.stop(proc)

    def check_alive(self, proc: subprocess.Popen, what: str) -> None:
        if proc.poll() is not None:
            raise DemoError(f"{what} exited with code {proc.returncode}")

    def features(self, p: int) -> dict[str, str]:
        out = {}
        for line in self.sh(f"ethtool -k {self.ifname(p)}", p, show=False).splitlines():
            name, sep, val = line.strip().partition(":")
            if sep and val.strip():
                out[name] = val.split()[0]
                if "[fixed]" in val:
                    out[name] += " fixed"
        return out

    def save_features(self, p: int, names: Sequence[str]) -> None:
        current = self.features(p)
        key = ("features", p)
        first = key not in self.saved
        saved = self.saved.setdefault(key, {})
        for n in names:
            if n not in saved and FEATURES[n] in current and not current[FEATURES[n]].endswith("fixed"):
                saved[n] = current[FEATURES[n]]
        if first:

            def restore() -> None:
                args = " ".join(f"{n} {v}" for n, v in saved.items())
                if args:
                    self.sh(f"ethtool -K {self.ifname(p)} {args}", p, check=False, show=False)

            self.on_exit(f"{self.ifname(p)} features", restore)

    def set_features(self, p: int, **kv: bool) -> None:
        self.save_features(p, list(kv))
        current = self.features(p)
        fixed = [n for n in kv if current.get(FEATURES[n], "").endswith("fixed")]
        if fixed:
            self.log.append(f"{self.ifname(p)}: {', '.join(fixed)} fixed by {self.cfg.drivers[p]}, left as is")
        args = " ".join(f"{n} {'on' if v else 'off'}" for n, v in kv.items() if n not in fixed)
        if args:
            self.sh(f"ethtool -K {self.ifname(p)} {args}", p)

    def pause_state(self, p: int) -> tuple[bool, bool]:
        out = self.sh(f"ethtool -a {self.ifname(p)}", p, show=False)
        rx = re.search(r"^RX:\s+(\w+)", out, re.M)
        tx = re.search(r"^TX:\s+(\w+)", out, re.M)
        return bool(rx and rx.group(1) == "on"), bool(tx and tx.group(1) == "on")

    def set_pause(self, p: int, rx: bool, tx: bool) -> None:
        key = ("pause", p)
        if key not in self.saved:
            orig = self.pause_state(p)
            self.saved[key] = orig
            self.on_exit(
                f"{self.ifname(p)} pause",
                lambda: self.sh(
                    f"ethtool -A {self.ifname(p)} rx {'on' if orig[0] else 'off'} tx {'on' if orig[1] else 'off'}",
                    p,
                    check=False,
                    show=False,
                ),
            )
        self.sh(f"ethtool -A {self.ifname(p)} rx {'on' if rx else 'off'} tx {'on' if tx else 'off'}", p)

    def channels(self, p: int) -> tuple[int, int]:
        out = self.sh(f"ethtool -l {self.ifname(p)}", p, show=False)
        nums = re.findall(r"^Combined:\s+(\d+)", out, re.M)
        if len(nums) < 2:
            raise DemoError(f"cannot read channels of {self.ifname(p)}")
        return int(nums[1]), int(nums[0])

    def set_channels(self, p: int, n: int) -> None:
        if self.channels(p)[0] != n:
            self.sh(f"ethtool -L {self.ifname(p)} combined {n}", p)

    def set_queues(self, n: int) -> int:
        key = ("queues",)
        if key not in self.saved:
            orig = (self.channels(0)[0], self.channels(1)[0])
            self.saved[key] = orig

            def restore() -> None:
                if self.channels(1)[0] > orig[1]:
                    self.set_channels(1, orig[1])
                self.set_channels(0, orig[0])
                self.set_channels(1, orig[1])

            self.on_exit("channel counts", restore)
        mx = self.channels(1)[1]
        if n > mx:
            self.set_channels(0, 1)
            mx = self.channels(1)[1]
        n = min(n, mx)
        self.set_channels(1, n)
        time.sleep(0.5)
        return n

    def rx_irqs(self, p: int) -> dict[int, int]:
        prefix = self.cfg.rxq_prefix(p)
        out = {}
        with open("/proc/interrupts") as f:
            for line in f:
                parts = line.split()
                if parts and parts[-1].startswith(prefix) and parts[0].rstrip(":").isdigit():
                    out[int(parts[-1][len(prefix):])] = int(parts[0].rstrip(":"))
        return dict(sorted(out.items()))

    def irq_cpus(self, irq: int) -> list[int]:
        for name in ("effective_affinity_list", "smp_affinity_list"):
            try:
                with open(f"/proc/irq/{irq}/{name}") as f:
                    cpus = parse_cpu_list(f.read())
                if cpus:
                    return cpus
            except OSError:
                pass
        return []

    def queue_cpus(self, p: int) -> dict[int, int]:
        out = {}
        for q, irq in self.rx_irqs(p).items():
            cpus = self.irq_cpus(irq)
            out[q] = cpus[0] if len(cpus) == 1 else -1
        return out

    def pin_rx(self, p: int, cpus: Sequence[int]) -> None:
        for q, irq in self.rx_irqs(p).items():
            path = f"/proc/irq/{irq}/smp_affinity_list"
            key = ("irq", irq)
            if key not in self.saved:
                with open(path) as f:
                    orig = f.read().strip()
                self.saved[key] = orig

                def restore(path=path, orig=orig) -> None:
                    try:
                        with open(path, "w") as f:
                            f.write(orig)
                    except OSError:
                        pass

                self.on_exit(f"irq {irq} affinity", restore)
            cpu = cpus[q % len(cpus)]
            with open(path, "w") as f:
                f.write(str(cpu))
            self.log.append(f"host$ echo {cpu} > {path}  ({self.cfg.rxq_irq(p, q)})")

    def port_file(self, p: int, path: str, value: str | None = None) -> str:
        if value is None:
            return self.sh(f"cat {path}", p, show=False).strip()
        key = ("file", p, path)
        if key not in self.saved:
            orig = self.port_file(p, path)
            self.saved[key] = orig
            self.on_exit(path, lambda: self.sh(f"sh -c 'echo {orig} > {path}'", p, check=False, show=False))
        self.sh(f"sh -c 'echo {value} > {path}'", p, show=False)
        return value

    def set_rps(self, p: int, rps_cpus: str, flow_cnt: int) -> None:
        n = self.channels(p)[0]
        for q in range(n):
            base = f"/sys/class/net/{self.ifname(p)}/queues/rx-{q}"
            self.port_file(p, f"{base}/rps_cpus", rps_cpus)
            self.port_file(p, f"{base}/rps_flow_cnt", str(flow_cnt))

    def set_sysctl(self, name: str, value: str) -> None:
        path = "/proc/sys/" + name.replace(".", "/")
        key = ("sysctl", name)
        if key not in self.saved:
            with open(path) as f:
                orig = f.read().strip()
            self.saved[key] = orig
            self.on_exit(name, lambda: self.sh(f"sysctl -qw {name}={orig}", check=False, show=False))
        self.sh(f"sysctl -qw {name}={value}")

    def mtu(self, p: int) -> int:
        return int(self.port_file(p, f"/sys/class/net/{self.ifname(p)}/mtu"))

    def set_mtu(self, mtu: int) -> None:
        for p in range(2):
            key = ("mtu", p)
            if key not in self.saved:
                orig = self.mtu(p)
                self.saved[key] = orig
                self.on_exit(
                    f"{self.ifname(p)} mtu",
                    lambda p=p, orig=orig: self.sh(f"ip link set dev {self.ifname(p)} mtu {orig}", p, check=False),
                )
            if self.mtu(p) != mtu:
                self.sh(f"ip link set dev {self.ifname(p)} mtu {mtu}", p)
        self.wait_link()

    def wait_link(self, timeout: float = 15) -> None:
        self.wait_ping(self.cfg.ips[1], timeout)

    def wait_ping(self, ip: str, timeout: float = 15) -> None:
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            r = subprocess.run(["ping", "-c", "1", "-W", "1", ip], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0:
                return
            time.sleep(0.5)
        raise DemoError(f"no ping reply from {ip} after {timeout:.0f}s")

    def iperf_server(self, port: int, cpu: int | None = None) -> subprocess.Popen:
        argv = ["iperf3", "-s", "-p", str(port)]
        proc = self.spawn(argv, p=1, cpu=cpu)
        pin = f"taskset -c {cpu} " if cpu is not None else ""
        self.log.append(f"{self.cfg.ns[1] or 'host'}$ {pin}{' '.join(argv)}")
        time.sleep(0.7)
        self.check_alive(proc, "iperf3 server")
        return proc

    def iperf_client(
        self, port: int, extra: Sequence[str] = (), cpu: int | None = None, dst: str | None = None, secs: int = 3600
    ) -> subprocess.Popen:
        argv = ["iperf3", "-c", dst or self.cfg.ips[1], "-p", str(port), "-t", str(secs), "-i", "0", *extra]
        proc = self.spawn(argv, cpu=cpu)
        pin = f"taskset -c {cpu} " if cpu is not None else ""
        self.log.append(f"host$ {pin}{' '.join(argv)}")
        return proc

    def begin(self, title: str, phases: int) -> None:
        self.title = title
        self.phase_total = phases
        self.phase_idx = 0

    def header(self, title: str, note: str, look: str, el: float, secs: float) -> list[str]:
        cols, _ = term_size()
        color = PHASE_COLORS[(self.phase_idx - 1) % len(PHASE_COLORS)]
        left = f"{BOLD}{WHITE} 25G FPGA NIC ▸ {self.title}{RESET}"
        right = f"{GREY}phase {self.phase_idx}/{self.phase_total}  {min(el, secs):4.0f}/{secs:.0f}s {RESET}"
        prog = bar(el / secs if secs else 0, 16, BLUE)
        lines = [pad(left, cols - vlen(right) - 18) + right + prog]
        lines.append(f" {BOLD}{color}■ {title}{RESET}")
        if note:
            lines.append(f"   {GREY}{note}{RESET}")
        if look:
            lines.append(f"   {YELLOW}▸ Look for:{RESET} {look}")
        lines.append(rule(cols - 1))
        return lines

    def metric_rows(self, metrics: Sequence[Metric], hist: dict, totals: dict) -> list[str]:
        cols, _ = term_size()
        label_w = 36
        val_w = 12
        spark_w = 28
        total_w = 18 if any(m.total for m in metrics) else 0
        bar_w = max(10, cols - label_w - val_w - spark_w - total_w - 8)
        lines = []
        for m in metrics:
            h = hist[m.key]
            v = h[-1] if h else 0.0
            vmax = m.vmax or (max(h) * 1.15 if h and max(h) > 0 else 1.0)
            val = m.fmt(v) if m.fmt else si(v, m.unit)
            row = " " + pad(m.label, label_w) + rpad(val, val_w) + "  " + bar(v / vmax, bar_w, m.color)
            row += "  " + spark(h, spark_w, vmax, m.color)
            if m.total:
                row += "  " + rpad(f"{GREY}Σ{RESET} {count(totals[m.key])}", total_w)
            lines.append(row)
        return lines

    def footer(self) -> list[str]:
        cols, _ = term_size()
        lines = [rule(cols - 1)]
        lines += [f" {GREY}{entry}{RESET}" for entry in self.log]
        return lines

    def phase(
        self,
        title: str,
        secs: float,
        metrics: Sequence[Metric],
        note: str = "",
        look: str = "",
        panels: Sequence[Panel] = (),
        actions: Sequence[Action] = (),
        warmup: float = 2.0,
        record: bool = True,
        tag: str = "",
    ) -> PhaseResult:
        assert self.sampler is not None
        self.phase_idx += 1
        secs = self.args.secs or secs
        pending = sorted(actions, key=lambda a: a[0])
        while pending and pending[0][0] <= 0:
            pending.pop(0)[1]()
        hist = {m.key: deque(maxlen=120) for m in metrics}
        start = time.monotonic()
        first = prev = self.sampler.snap()
        warm: Snap | None = None
        cur = first
        el = 0.0
        while el < secs:
            time.sleep(self.interval)
            el = time.monotonic() - start
            while pending and pending[0][0] <= el:
                pending.pop(0)[1]()
            cur = self.sampler.snap()
            r = Rates(prev, cur)
            prev = cur
            if warm is None and el >= min(warmup, secs / 2):
                warm = cur
            for m in metrics:
                hist[m.key].append(m.fn(r))
            run = Rates(first, cur)
            totals = {m.key: m.fn(run) * run.dt for m in metrics}
            lines = self.header(title, note, look, el, secs)
            lines += self.metric_rows(metrics, hist, totals)
            for panel in panels:
                lines.append("")
                lines += panel(r, el)
            lines += self.footer()
            self.last_lines = lines
            self.screen.draw(lines)
        steady = Rates(warm if warm and warm is not cur else first, cur)
        whole = Rates(first, cur)
        result = PhaseResult(
            title,
            tag=tag,
            avg={m.key: m.fn(steady) for m in metrics},
            total={m.key: m.fn(whole) * whole.dt for m in metrics},
            extra={
                "min": {k: min(list(h)[1:] or h or [0.0]) for k, h in hist.items()},
                "max": {k: max(h or [0.0]) for k, h in hist.items()},
            },
        )
        if record:
            self.results.append(result)
        nxt = "next phase" if self.phase_idx < self.phase_total else "results"
        self.wait(f"Press Enter for the {nxt}")
        return result

    def wait(self, msg: str) -> None:
        if self.args.auto:
            time.sleep(0 if self.args.quick else 1.0)
            return
        self.screen.prompt(self.last_lines, msg)

    def intro(self, title: str, lines: Sequence[str]) -> None:
        cols, _ = term_size()
        body = [f"{BOLD}{WHITE} 25G FPGA NIC ▸ {title}{RESET}", rule(cols - 1), ""]
        body += [f"   {line}" for line in lines]
        body += ["", rule(cols - 1)] + [f" {GREY}{entry}{RESET}" for entry in self.log]
        self.last_lines = body
        if self.args.auto:
            self.screen.draw(body)
            time.sleep(0 if self.args.quick else 1.0)
        else:
            self.screen.prompt(body, "Press Enter to start")

    def summary(self) -> list[str]:
        cols, _ = term_size()
        width = min(cols - 1, 110)
        out = ["", f"{BOLD}{WHITE}══ {self.title}: results {'═' * max(0, width - vlen(self.title) - 14)}{RESET}"]
        if not self.results:
            return out + [" (no phase completed)"]
        name_w = min(40, max(vlen(r.name) for r in self.results)) + 2
        bar_w = max(10, width - name_w - 24)
        for m in self.summary_metrics:
            use_total = bool(m.total)
            vals = [(r.total if use_total else r.avg).get(m.key, 0.0) for r in self.results]
            top = max(vals) if vals and max(vals) > 0 else 1.0
            label = m.label + (f" (total {m.total})" if use_total else " (avg)")
            out.append(f" {BOLD}{label}{RESET}")
            for i, (r, v) in enumerate(zip(self.results, vals)):
                color = PHASE_COLORS[i % len(PHASE_COLORS)]
                text = count(v) if use_total else (m.fmt(v) if m.fmt else si(v, m.unit))
                out.append(f"   {color}{pad(r.name[: name_w - 2], name_w)}{RESET}" + bar(v / top, bar_w, color) + "  " + text)
        out += self.summary_extra
        if self.headlines:
            out.append("")
            out += [f" {YELLOW}▸{RESET} {h}" for h in self.headlines]
        out.append("")
        return out


def cpu_panel(ctx: Ctx, highlight: dict[int, str] | None = None) -> Panel:
    def panel(r: Rates, el: float) -> list[str]:
        cols, _ = term_size()
        bar_w = max(10, min(40, cols - 60))
        lines = [f" {BOLD}CPU cores{RESET}  {GREY}(busy: total, ░ part is softirq = packet processing){RESET}"]
        for c in range(len(r.b.cpu)):
            busy = r.cpu_busy(c)
            si_pct = r.cpu_softirq(c)
            body = bar(busy / 100, bar_w, BLUE)
            tag = (highlight or {}).get(c, "")
            lines.append(
                f"   CPU{c:<2} {body} {busy:5.1f}%  {GREY}softirq{RESET} {bar(si_pct / 100, 12, MAGENTA)} {si_pct:5.1f}%  {tag}"
            )
        return lines

    return panel


def queue_panel(ctx: Ctx, p: int, tags: Callable[[], dict[int, str]] | None = None) -> Panel:
    hist: dict[int, deque] = {}

    def panel(r: Rates, el: float) -> list[str]:
        cols, _ = term_size()
        bar_w = max(10, min(36, cols - 70))
        qcpus = ctx.queue_cpus(p)
        rates = {q: r.irq(ctx.cfg.rxq_irq(p, q)) for q in qcpus}
        top = max(list(rates.values()) + [1.0])
        extra = tags() if tags else {}
        lines = [f" {BOLD}{ctx.ifname(p)} RX queues{RESET}  {GREY}(interrupts/s per queue = where the NIC delivers frames){RESET}"]
        for q, cpu in qcpus.items():
            h = hist.setdefault(q, deque(maxlen=40))
            h.append(rates[q])
            color = QUEUE_COLORS[q % len(QUEUE_COLORS)]
            cpu_s = f"CPU{cpu}" if cpu >= 0 else "CPU?"
            lines.append(
                f"   rx-{q} {GREY}→ {cpu_s:<5}{RESET} {bar(rates[q] / top, bar_w, color)} {rpad(si(rates[q], '/s'), 9)}  "
                f"{spark(h, 24, None, color)} {extra.get(q, '')}"
            )
        if not qcpus:
            lines.append(f"   {RED}no {ctx.cfg.rxq_prefix(p)}* interrupts found{RESET}")
        return lines

    return panel


class FlowMon:
    def __init__(self, ctx: Ctx, n: int, rate: float, port: int = 7100) -> None:
        self.ctx = ctx
        base = random.randrange(20000, 60000 - n, 100)
        self.sports = [base + i for i in range(n)]
        self.port = port
        self.lock = threading.Lock()
        self.latest: tuple[float, dict[int, tuple[int, int]]] = (time.monotonic(), {})
        self.rx = ctx.spawn(
            [sys.executable, "-u", str(HERE / "flowrx.py"), "--port", str(port)], p=1, stdout=subprocess.PIPE
        )
        threading.Thread(target=self.reader, daemon=True).start()
        time.sleep(0.8)
        ctx.check_alive(self.rx, "flow receiver")
        self.tx = ctx.spawn(
            [
                sys.executable,
                str(HERE / "flowtx.py"),
                "--src",
                ctx.cfg.ips[0],
                "--dst",
                ctx.cfg.ips[1],
                "--port",
                str(port),
                "--sports",
                ",".join(map(str, self.sports)),
                "--rate",
                str(rate),
            ]
        )
        ctx.log.append(f"host$ flowtx.py: {n} TCP flows × {si(rate * 8, 'b/s')} from ports {base}..{base + n - 1}")
        time.sleep(1.0)
        ctx.check_alive(self.tx, "flow sender")
        self.prev = self.snapshot()
        self.last_rates: dict[int, tuple[float, int]] = {}

    def reader(self) -> None:
        assert self.rx.stdout is not None
        for line in self.rx.stdout:
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            flows = {int(k): (v["bytes"], v["cpu"]) for k, v in msg["flows"].items()}
            with self.lock:
                self.latest = (time.monotonic(), flows)

    def snapshot(self) -> tuple[float, dict[int, tuple[int, int]]]:
        with self.lock:
            return self.latest[0], dict(self.latest[1])

    def rates(self, a, b) -> dict[int, tuple[float, int]]:
        dt = max(1e-6, b[0] - a[0])
        out = {}
        for sport in self.sports:
            nb, cpu = b[1].get(sport, (0, -1))
            ob = a[1].get(sport, (0, -1))[0]
            out[sport] = (max(0, nb - ob) / dt, cpu)
        return out

    def queue_shares(self, a, b) -> dict[int, float]:
        cpu_q = {cpu: q for q, cpu in self.ctx.queue_cpus(1).items()}
        shares: dict[int, float] = {q: 0.0 for q in cpu_q.values()}
        for rate, cpu in self.rates(a, b).values():
            q = cpu_q.get(cpu, -1)
            shares[q] = shares.get(q, 0.0) + rate
        total = sum(shares.values()) or 1.0
        return {q: v / total for q, v in shares.items()}

    def flow_queues(self, snap=None) -> dict[int, int]:
        snap = snap or self.snapshot()
        cpu_q = {cpu: q for q, cpu in self.ctx.queue_cpus(1).items()}
        return {sport: cpu_q.get(snap[1].get(sport, (0, -1))[1], -1) for sport in self.sports}

    def panel(self, reta: Callable[[], list[int]] | None = None, marks: Callable[[], dict[int, str]] | None = None) -> Panel:
        def render(r: Rates, el: float) -> list[str]:
            cols, _ = term_size()
            cur = self.snapshot()
            if cur[0] > self.prev[0]:
                self.last_rates = self.rates(self.prev, cur)
                self.prev = cur
            rates = self.last_rates
            qcpus = self.ctx.queue_cpus(1)
            cpu_q = {cpu: q for q, cpu in qcpus.items()}
            lines = []
            if reta:
                table = reta()
                if table:
                    cells = "".join(QUEUE_COLORS[q % len(QUEUE_COLORS)] + "█" for q in table) + RESET
                    lines.append(f" {BOLD}RETA{RESET} {GREY}({len(table)} entries, hash → entry → queue){RESET}  {cells}")
                    lines.append("")
            per_q: dict[int, list[int]] = {q: [] for q in qcpus}
            per_q.setdefault(-1, [])
            q_rate: dict[int, float] = {q: 0.0 for q in per_q}
            for i, sport in enumerate(self.sports):
                rate, cpu = rates.get(sport, (0.0, -1))
                q = cpu_q.get(cpu, -1)
                per_q.setdefault(q, []).append(i + 1)
                q_rate[q] = q_rate.get(q, 0.0) + rate
            total = sum(q_rate.values()) or 1.0
            bar_w = max(10, min(30, cols - 80))
            mk = marks() if marks else {}
            lines.append(f" {BOLD}TCP flows by RX queue{RESET}  {GREY}(the CPU that received each flow, mapped to its queue IRQ){RESET}")
            for q in sorted(k for k in per_q if k >= 0):
                color = QUEUE_COLORS[q % len(QUEUE_COLORS)]
                share = q_rate[q] / total
                flows = " ".join(f"{color}{'★' if n in mk else '■'}{n}{RESET}" for n in per_q[q])
                lines.append(
                    f"   rx-{q} {GREY}→ CPU{qcpus[q]}{RESET} {bar(share, bar_w, color)} {share * 100:5.1f}%  {len(per_q[q]):2d} flows  {flows}"
                )
            if per_q.get(-1):
                flows = " ".join(f"{GREY}■{n}{RESET}" for n in per_q[-1])
                lines.append(f"   {GREY}unmapped / idle{RESET}  {flows}")
            for n, text in mk.items():
                lines.append(f"   {YELLOW}★{n}{RESET} {text}")
            return lines

        return render


def parse_reta(text: str) -> list[int]:
    table = []
    for line in text.splitlines():
        m = re.match(r"^\s*\d+:\s+([\d\s]+)$", line)
        if m:
            table.extend(int(x) for x in m.group(1).split())
    return table
