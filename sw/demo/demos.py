from __future__ import annotations

import re
import sys
import zlib
from dataclasses import dataclass
from typing import Callable

from core import HERE, Ctx, DemoError, FlowMon, Metric, Panel, cpu_panel, parse_reta, queue_panel
from nicstat import LINE_GBPS, Rates
from tui import (
    BLUE,
    BOLD,
    CYAN,
    GREEN,
    GREY,
    MAGENTA,
    ORANGE,
    PHASE_COLORS,
    QUEUE_COLORS,
    RED,
    RESET,
    YELLOW,
    pad,
    si,
    term_size,
)


def gbps(v: float) -> str:
    return f"{v:.2f} Gb/s"


def pct(v: float) -> str:
    return f"{v:.1f} %"


def m_wire(ctx: Ctx, p: int = 1) -> Metric:
    return Metric(
        "wire",
        f"Wire rate into {ctx.ifname(p)}",
        lambda r: r.wire_gbps_rx(p),
        vmax=LINE_GBPS,
        color=GREEN,
        fmt=gbps,
    )


def m_retrans() -> Metric:
    return Metric("retrans", "TCP retransmits (sender)", lambda r: r.retrans(), "/s", color=RED, total="segments")


def m_busy(c: int, label: str, color: str = BLUE) -> Metric:
    return Metric(f"cpu{c}", label, lambda r: r.cpu_busy(c), vmax=100, color=color, fmt=pct)


def m_softirq(c: int, label: str) -> Metric:
    return Metric(f"si{c}", label, lambda r: r.cpu_softirq(c), vmax=100, color=MAGENTA, fmt=pct)


def holder() -> dict:
    return {}


def restart_client(ctx: Ctx, h: dict, port: int, extra, cpu=None, dst=None) -> None:
    if h.get("cli") is not None:
        ctx.stop(h["cli"])
    h["cli"] = ctx.iperf_client(port, extra, cpu=cpu, dst=dst)


def lines_panel(title: str, h: dict, key: str) -> Panel:
    def panel(r: Rates, el: float) -> list[str]:
        out = [f" {BOLD}{title}{RESET}"]
        out += h.get(key) or [f"   {GREY}(capturing…){RESET}"]
        return out

    return panel


def tcpdump(ctx: Ctx, p: int, filt: str, n: int = 6, secs: int = 3, flags: str = "-nn") -> str:
    return ctx.sh(f"timeout {secs} tcpdump {flags} -c {n} -i {ctx.ifname(p)} '{filt}' 2>/dev/null", p, check=False)


def demo_linerate(ctx: Ctx) -> None:
    a = ctx.args
    ctx.begin("Line rate: 25 Gb/s at MTU 1500 and jumbo 9000", 2)
    ctx.intro(
        ctx.title,
        [
            f"iperf3 TCP, {a.streams} streams, zero-copy, {ctx.ifname(0)} → {ctx.ifname(1)} over the loop cable.",
            "Wire rate counts every frame plus FCS, preamble and inter-frame gap: 25.00 Gb/s is the physical limit.",
            f"{GREY}TCP goodput ceiling: 23.5 Gb/s at MTU 1500, 24.7 Gb/s at MTU 9000 (iperf3 reports goodput).{RESET}",
        ],
    )
    h = holder()
    ctx.iperf_server(5310)
    metrics = [
        m_wire(ctx),
        Metric("line", "Share of the 25G line", lambda r: r.wire_gbps_rx(1) / LINE_GBPS * 100, vmax=100, color=CYAN, fmt=pct),
        Metric("l2", "L2 payload rate (frame bytes)", lambda r: r.gbps_rx(1), vmax=LINE_GBPS, color=BLUE, fmt=gbps),
        Metric("fps", "Frames per second", lambda r: r.dev(1, "rx_packets"), "f/s", color=YELLOW),
        m_retrans(),
        Metric("drops", f"{ctx.ifname(1)} RX FIFO overflow drops", lambda r: r.reg(1, "ovf"), "/s", color=RED, total="frames"),
    ]
    ctx.summary_metrics = metrics
    extra = ["-P", str(a.streams), "-Z"] + (["--bidir"] if a.bidir else [])
    for mtu, title, look in (
        (1500, "MTU 1500", "wire rate pinned near 25 Gb/s with zero drops and ~0 retransmits"),
        (9000, "MTU 9000 (jumbo frames)", "same wire rate with ~6x fewer frames per second"),
    ):

        def setup(mtu=mtu) -> None:
            if h.get("cli") is not None:
                ctx.stop(h["cli"])
                h["cli"] = None
            ctx.set_mtu(mtu)
            restart_client(ctx, h, 5310, extra)

        ctx.phase(title, a.secs or 12, metrics, look=look, panels=[cpu_panel(ctx)], actions=[(0, setup)])
    for r, mtu in zip(ctx.results, (1500, 9000)):
        ctx.headlines.append(
            f"MTU {mtu}: {r.avg['wire']:.2f} Gb/s on the wire = {r.avg['line']:.1f}% of line rate, "
            f"{si(r.avg['fps'], 'frames/s')}, {int(r.total['retrans'])} retransmits, {int(r.total['drops'])} drops"
        )


def demo_tso(ctx: Ctx) -> None:
    a = ctx.args
    ctx.begin("TCP Segmentation Offload (hardware TSO)", 3)
    ctx.intro(
        ctx.title,
        [
            "Without TSO the kernel cuts each 64 KB send into 1448-byte segments on the sender's CPU.",
            "With TSO the driver hands the NIC one 64 KB frame + a meta word; tx_tso rewrites IP ID, TCP seq,",
            "flags and lengths for every segment in hardware, then the checksum offload fills each checksum.",
            f"One iperf3 stream pinned to CPU{a.tx_cpu} (sender) and CPU{a.rx_cpu} (receiver).",
        ],
    )
    h = holder()
    ctx.save_features(0, ["tso"])
    ctx.save_features(1, ["gro"])
    ctx.iperf_server(5311, cpu=a.rx_cpu)
    metrics = [
        m_wire(ctx),
        m_busy(a.tx_cpu, f"Sender core CPU{a.tx_cpu} busy"),
        Metric(
            "eff",
            f"Gb/s ÷ CPU{a.tx_cpu} utilization",
            lambda r: r.wire_gbps_rx(1) / max(r.cpu_busy(a.tx_cpu) / 100, 0.05),
            color=YELLOW,
            fmt=gbps,
        ),
        m_retrans(),
    ]
    ctx.summary_metrics = metrics
    restart_client(ctx, h, 5311, ["-P", "1"], cpu=a.tx_cpu)
    ctx.phase(
        "TSO off: the kernel segments in software (GSO)",
        a.secs or 12,
        metrics,
        look=f"CPU{a.tx_cpu} pegged near 100%; throughput limited by the sender core",
        panels=[cpu_panel(ctx, {a.tx_cpu: "◀ iperf3 sender", a.rx_cpu: "◀ iperf3 receiver"})],
        actions=[(0, lambda: ctx.set_features(0, tso=False))],
        tag="TSO off",
    )
    ctx.phase(
        "TSO on: the NIC segments 64 KB frames in hardware",
        a.secs or 12,
        metrics,
        look=f"higher wire rate while CPU{a.tx_cpu} drops to about half",
        panels=[cpu_panel(ctx, {a.tx_cpu: "◀ iperf3 sender", a.rx_cpu: "◀ iperf3 receiver"})],
        actions=[(0, lambda: ctx.set_features(0, tso=True))],
        tag="TSO on",
    )

    def capture() -> None:
        host = tcpdump(ctx, 0, "tcp dst port 5311 and greater 1000", n=8)
        ctx.set_features(1, gro=False)
        wire = tcpdump(ctx, 1, "tcp dst port 5311 and greater 1000", n=8)
        ctx.set_features(1, gro=True)
        hl = [int(x) for x in re.findall(r"length (\d+)", host)]
        wl = [int(x) for x in re.findall(r"length (\d+)", wire)]
        h["proof"] = [
            f"   {BOLD}Host → NIC{RESET} {GREY}(tcpdump on {ctx.ifname(0)}, before the NIC){RESET}:  "
            + "  ".join(f"{ORANGE}{n:,} B{RESET}" for n in hl[:8]),
            f"   {BOLD}On the wire{RESET} {GREY}(tcpdump on {ctx.ifname(1)}, GRO off){RESET}:        "
            + "  ".join(f"{GREEN}{n:,} B{RESET}" for n in wl[:8]),
        ]
        if hl and wl:
            ratio = max(hl) / max(1, max(wl))
            h["proof"].append(f"   {YELLOW}▸{RESET} one {max(hl):,} B send became ~{ratio:.0f} frames of {max(wl):,} B, cut by tx_tso")
            ctx.headlines.append(f"Proof: the host handed the NIC {max(hl):,} B TCP payloads; the wire carried {max(wl):,} B segments")
        elif not hl and not wl:
            h["proof"].append(f"   {RED}tcpdump captured nothing (is tcpdump installed?){RESET}")

    ctx.phase(
        "Proof: what crosses PCIe vs what crosses the wire",
        a.secs or 10,
        metrics,
        look="host-side lengths ~64 KB, wire-side lengths 1448 B",
        panels=[lines_panel("tcpdump", h, "proof")],
        actions=[(1, capture)],
        record=False,
    )
    off, on = ctx.results[0].avg, ctx.results[1].avg
    ctx.headlines.insert(
        0,
        f"TSO: {off['wire']:.1f} → {on['wire']:.1f} Gb/s while sender CPU{a.tx_cpu} went {off[f'cpu{a.tx_cpu}']:.0f}% → "
        f"{on[f'cpu{a.tx_cpu}']:.0f}% ({off['eff']:.1f} → {on['eff']:.1f} Gb/s ÷ utilization)",
    )


def demo_csum(ctx: Ctx) -> None:
    a = ctx.args
    ctx.begin("Checksum offload (TX insert, RX CHECKSUM_COMPLETE)", 4)
    ctx.intro(
        ctx.title,
        [
            "TX: csum_partial_sums/csum_accum/csum_finish sum the L4 bytes and csum_insert patches the checksum.",
            "RX: rx_csum sums every frame and the driver hands the kernel CHECKSUM_COMPLETE, so TCP skips verification.",
            f"Sender on CPU{a.tx_cpu}; receiver app and all {ctx.ifname(1)} RX interrupts on CPU{a.rx_cpu}.",
            f"{GREY}Turning TX checksum off also turns SG and TSO off (the kernel requires csum for both).{RESET}",
        ],
    )
    h = holder()
    ctx.save_features(0, ["tx", "sg", "tso", "gso"])
    ctx.save_features(1, ["rx", "gro"])
    ctx.pin_rx(1, [a.rx_cpu])
    ctx.iperf_server(5312, cpu=a.rx_cpu)
    metrics = [
        m_wire(ctx),
        m_busy(a.tx_cpu, f"Sender core CPU{a.tx_cpu} busy"),
        m_busy(a.rx_cpu, f"Receiver core CPU{a.rx_cpu} busy", MAGENTA),
        m_softirq(a.rx_cpu, f"Receiver CPU{a.rx_cpu} softirq"),
        m_retrans(),
    ]
    ctx.summary_metrics = metrics
    restart_client(ctx, h, 5312, ["-P", "1", "-Z"], cpu=a.tx_cpu)
    panels = [cpu_panel(ctx, {a.tx_cpu: "◀ sender", a.rx_cpu: "◀ receiver + RX IRQs"})]
    ctx.phase(
        "TX checksum off (kernel sums every byte, no SG, no TSO)",
        a.secs or 10,
        metrics,
        look=f"sender CPU{a.tx_cpu} saturated, low throughput",
        panels=panels,
        actions=[(0, lambda: ctx.set_features(0, tx=False))],
        tag="TX csum off",
    )
    ctx.phase(
        "TX checksum on (NIC inserts it), SG on, TSO still off",
        a.secs or 10,
        metrics,
        look="same segmentation work but no checksum pass over the data",
        panels=panels,
        actions=[(0, lambda: ctx.set_features(0, tx=True, sg=True, tso=False))],
        tag="TX csum on",
    )
    ctx.phase(
        "RX checksum off (kernel verifies every segment)",
        a.secs or 10,
        metrics,
        look=f"receiver CPU{a.rx_cpu} busier, throughput lower",
        panels=panels,
        actions=[(0, lambda: ctx.set_features(0, tso=True)), (0, lambda: ctx.set_features(1, rx=False))],
        tag="RX csum off",
    )
    ctx.phase(
        "RX checksum on (NIC supplies CHECKSUM_COMPLETE)",
        a.secs or 10,
        metrics,
        look=f"receiver CPU{a.rx_cpu} frees up",
        panels=panels,
        actions=[(0, lambda: ctx.set_features(1, rx=True))],
        tag="RX csum on",
    )
    r = [x.avg for x in ctx.results]
    if len(r) == 4:
        tx, rx = f"cpu{a.tx_cpu}", f"cpu{a.rx_cpu}"
        ctx.headlines += [
            f"TX csum: {r[0]['wire']:.1f} → {r[1]['wire']:.1f} Gb/s, sender CPU {r[0][tx]:.0f}% → {r[1][tx]:.0f}%",
            f"RX csum: {r[2]['wire']:.1f} → {r[3]['wire']:.1f} Gb/s, receiver CPU {r[2][rx]:.0f}% → {r[3][rx]:.0f}%",
        ]


def pause_panel(ctx: Ctx, hog_cpu: int) -> Panel:
    def panel(r: Rates, el: float) -> list[str]:
        drops = r.reg(1, "ovf")
        sent = r.reg(1, "tx_pause")
        honored = r.reg(0, "rx_pause")
        p0, p1 = ctx.ifname(0), ctx.ifname(1)
        fifo = f"{RED}✖ overflowing: {si(drops, 'frames/s')} dropped{RESET}" if drops > 0 else f"{GREEN}✔ no drops{RESET}"
        arrow = (
            f"{GREEN}◀━━━━━━━━━━ PAUSE (XOFF) {si(sent, '/s')} ━━━━━━━━━━{RESET}"
            if sent > 0
            else f"{GREY}◀ ─ ─ ─ ─ ─  no PAUSE frames  ─ ─ ─ ─ ─{RESET}"
        )
        stalled = (
            f"{YELLOW}{p0} TX held ({si(honored, 'PAUSE/s')}){RESET}" if honored > 0 else f"{GREY}{p0} TX free-running{RESET}"
        )
        return [
            f" {BOLD}What is happening{RESET}",
            f"   {p0} TX ━━━━━━━━━━━━━ frames ━━━━━━━━━━━━━▶ {p1} RX FIFO ━▶ C2H/PCIe ━▶ CPU{hog_cpu} {GREY}(starved by a busy loop){RESET}",
            f"   {pad(stalled, 18)}   {arrow}   {fifo}",
            f"   {GREY}rx_mac/pause_ctrl: XOFF when the RX FIFO is ≥ ½ full, XON when < ¼; tx_mac/tx_pause injects the frame.{RESET}",
        ]

    return panel


def demo_pause(ctx: Ctx) -> None:
    a = ctx.args
    ncpu = ctx.cfg.ncpu
    hog_cpu = a.rx_cpu
    srv_cpu = (hog_cpu - 1) % ncpu
    cli_cpu = a.tx_cpu if a.tx_cpu not in (hog_cpu, srv_cpu) else (hog_cpu - 2) % ncpu
    ctx.begin("802.3x PAUSE flow control", 2)
    ctx.intro(
        ctx.title,
        [
            f"Make {ctx.ifname(1)} a slow receiver: one RX queue, its interrupt on CPU{hog_cpu}, and a "
            f"{a.hog} busy loop on that core.",
            "The host can no longer drain the C2H ring at line rate, so the RX FIFO fills.",
            "Phase 1 - PAUSE off: the FIFO overflows and frames are dropped (TCP retransmits them).",
            f"Phase 2 - PAUSE on: {ctx.ifname(1)} sends XOFF when the FIFO is half full and {ctx.ifname(0)} stops transmitting.",
        ],
    )
    h = holder()
    ctx.set_queues(1)
    ctx.pin_rx(1, [hog_cpu])
    if a.hog != "none":
        prefix = ["chrt", "-f", "1"] if a.hog == "rt" else ["nice", "-n", "-20"]
        ctx.spawn([sys.executable, "-c", "while True: pass"], cpu=hog_cpu, prefix=prefix)
        ctx.log.append(f"host$ taskset -c {hog_cpu} {' '.join(prefix)} python3 -c 'while True: pass'")
    ctx.iperf_server(5313, cpu=srv_cpu)
    metrics = [
        m_wire(ctx),
        Metric("drops", f"{ctx.ifname(1)} RX FIFO overflow drops", lambda r: r.reg(1, "ovf"), "/s", color=RED, total="frames"),
        Metric("tx_pause", f"PAUSE frames sent by {ctx.ifname(1)}", lambda r: r.reg(1, "tx_pause"), "/s", color=GREEN, total="frames"),
        Metric("rx_pause", f"PAUSE frames obeyed by {ctx.ifname(0)}", lambda r: r.reg(0, "rx_pause"), "/s", color=CYAN, total="frames"),
    ]
    if not a.udp:
        metrics.append(m_retrans())
    metrics.append(m_softirq(hog_cpu, f"CPU{hog_cpu} softirq (the slow receiver)"))
    ctx.summary_metrics = metrics
    extra = ["-u", "-b", "25G", "-l", "1472", "-P", "2"] if a.udp else ["-P", "4"]
    restart_client(ctx, h, 5313, extra, cpu=cli_cpu)
    panels = [pause_panel(ctx, hog_cpu)]

    def pause(on: bool) -> None:
        ctx.set_pause(0, on, on)
        ctx.set_pause(1, on, on)

    ctx.phase(
        "PAUSE off: the slow receiver overflows its RX FIFO",
        a.secs or 15,
        metrics,
        look="red drop counter climbing" + ("" if a.udp else ", TCP retransmits"),
        panels=panels,
        actions=[(0, lambda: pause(False))],
        tag="PAUSE off",
    )
    ctx.phase(
        "PAUSE on: the receiver pushes back instead of dropping",
        a.secs or 15,
        metrics,
        look="drops flat at 0 while PAUSE counters climb on both ports",
        panels=panels,
        actions=[(0, lambda: pause(True))],
        tag="PAUSE on",
    )
    if len(ctx.results) == 2:
        off, on = ctx.results[0].total, ctx.results[1].total
        msg = f"PAUSE off: {int(off['drops']):,} frames dropped in the NIC"
        if not a.udp:
            msg += f", {int(off['retrans']):,} TCP retransmits"
        ctx.headlines.append(msg)
        msg = f"PAUSE on: {int(on['drops']):,} dropped; {int(on['tx_pause']):,} PAUSE frames sent, {int(on['rx_pause']):,} obeyed"
        if not a.udp:
            msg += f", {int(on['retrans']):,} retransmits"
        ctx.headlines.append(msg)
        if off["drops"] == 0:
            ctx.headlines.append(
                f"{YELLOW}No drops even with PAUSE off: the receiver kept up. Retry with --hog rt.{RESET}"
            )


def steering_setup(ctx: Ctx, queues: int) -> tuple[int, list[int]]:
    n = ctx.set_queues(queues)
    cpus = [c for c in range(1, ctx.cfg.ncpu)] or [0]
    ctx.pin_rx(1, cpus)
    ctx.set_rps(1, "0", 0)
    return n, cpus


def stacked(shares: dict[int, float], width: int) -> str:
    out = ""
    used = 0
    for q in sorted(k for k in shares if k >= 0):
        cells = int(round(shares[q] * width))
        cells = min(cells, width - used)
        out += QUEUE_COLORS[q % len(QUEUE_COLORS)] + "█" * cells
        used += cells
    return out + GREY + "·" * (width - used) + RESET


def share_summary(ctx: Ctx) -> None:
    cols, _ = term_size()
    width = max(20, min(60, cols - 60))
    ctx.summary_extra.append(f" {BOLD}Traffic per RX queue{RESET}")
    for i, r in enumerate(ctx.results):
        shares = r.extra.get("shares", {})
        text = "  ".join(
            f"{QUEUE_COLORS[q % len(QUEUE_COLORS)]}rx-{q} {v * 100:.0f}%{RESET}" for q, v in sorted(shares.items()) if q >= 0
        )
        color = PHASE_COLORS[i % len(PHASE_COLORS)]
        ctx.summary_extra.append(f"   {color}{pad(r.name[:24], 26)}{RESET}{stacked(shares, width)}  {text}")


def flow_phase(ctx: Ctx, fm: FlowMon, title: str, tag: str, secs: float, metrics, look: str, panels, actions) -> None:
    marks = {}

    def mark() -> None:
        marks["a"] = fm.snapshot()

    at = min(2.0, (ctx.args.secs or secs) / 3)
    result = ctx.phase(title, secs, metrics, look=look, panels=panels, actions=list(actions) + [(at, mark)], tag=tag)
    end = fm.snapshot()
    start = marks.get("a", end)
    result.extra["shares"] = fm.queue_shares(start, end) if end[0] > start[0] else {}
    result.extra["flows"] = fm.flow_queues(end)


def demo_rss(ctx: Ctx) -> None:
    a = ctx.args
    p1 = ctx.ifname(1)
    ctx.begin("RSS: Toeplitz hashing flows across RX queues", 3)
    ctx.intro(
        ctx.title,
        [
            f"{a.flows} TCP flows {ctx.ifname(0)} → {p1}, each from its own source port.",
            "rx_rss hashes (src ip, dst ip, src port, dst port) with Toeplitz, looks the hash up in a 64-entry",
            "indirection table (RETA), and sends the frame to that queue's C2H channel. Each queue's IRQ is on its own CPU.",
            "Then we rewrite the RETA live with ethtool -X and watch the same flows move.",
        ],
    )
    n, _ = steering_setup(ctx, a.queues)
    reta = {"t": []}

    def refresh() -> None:
        reta["t"] = parse_reta(ctx.sh(f"ethtool -x {p1}", 1, show=False))

    fm = FlowMon(ctx, a.flows, a.flow_rate / 8)
    metrics = [Metric("gbps", f"Total into {p1}", lambda r: r.gbps_rx(1), vmax=None, color=GREEN, fmt=gbps)]
    for q in range(n):
        metrics.append(
            Metric(
                f"q{q}",
                f"rx-{q} interrupts",
                lambda r, q=q: r.irq(ctx.cfg.rxq_irq(1, q)),
                "/s",
                color=QUEUE_COLORS[q % len(QUEUE_COLORS)],
            )
        )
    ctx.summary_metrics = metrics[:1]
    panels = [fm.panel(lambda: reta["t"])]
    ctx.phase_total = 3

    def set_reta(args: str) -> Callable[[], None]:
        def run() -> None:
            ctx.sh(f"ethtool -X {p1} {args}", 1)
            refresh()

        return run

    zero = "weight 1" + " 0" * (n - 1)
    flow_phase(ctx, fm, f"Even RETA: 64 entries spread over {n} queues", "even RETA", a.secs or 12, metrics,
               "flows spread over every queue, each queue's CPU busy", panels, [(0, set_reta(f"equal {n}"))])
    ctx.on_exit("RETA", lambda: ctx.sh(f"ethtool -X {p1} default", 1, check=False, show=False))
    flow_phase(ctx, fm, "RETA rewritten live: every entry → queue 0", "RETA all → rx-0", a.secs or 12, metrics,
               "all flows jump to rx-0 without reconnecting", panels, [(0, set_reta(zero))])
    flow_phase(ctx, fm, "RETA back to an even spread", "even RETA again", a.secs or 12, metrics,
               "flows return to the same queues as phase 1 (same hash, same RETA)", panels, [(0, set_reta(f"equal {n}"))])
    share_summary(ctx)
    if len(ctx.results) == 3:
        f1, f3 = ctx.results[0].extra["flows"], ctx.results[2].extra["flows"]
        same = sum(1 for s in f1 if f1[s] == f3.get(s))
        used = len({q for q in f1.values() if q >= 0})
        ctx.headlines += [
            f"{a.flows} flows landed on {used} of {n} queues by hash alone",
            "One ethtool -X moved every flow to rx-0 with no reconnects",
            f"After restoring the RETA, {same}/{a.flows} flows went back to the exact same queue (deterministic Toeplitz)",
        ]


def demo_ntuple(ctx: Ctx) -> None:
    a = ctx.args
    p1 = ctx.ifname(1)
    ctx.begin("ntuple: exact-match flow steering rules", 3)
    ctx.intro(
        ctx.title,
        [
            f"{a.flows} TCP flows land on queues by RSS hash. Then one ethtool -N rule pins flow ★1 to a",
            "different queue: the driver writes the 4-tuple into the hardware flow table (256 entries,",
            "exact match), which overrides the RETA for that flow only.",
        ],
    )
    n, _ = steering_setup(ctx, a.queues)
    ctx.set_features(1, ntuple=True)
    fm = FlowMon(ctx, a.flows, a.flow_rate / 8)
    sport = fm.sports[0]
    state: dict = {"rule": None, "target": None}

    def marks() -> dict[int, str]:
        if state["rule"] is None:
            return {1: f"flow 1 = {ctx.cfg.ips[0]}:{sport} → {ctx.cfg.ips[1]}:{fm.port}, placed by RSS"}
        return {1: f"flow 1 pinned by rule {state['rule']}: tcp4 :{sport} → :{fm.port} ⇒ rx-{state['target']}"}

    metrics = [Metric("gbps", f"Total into {p1}", lambda r: r.gbps_rx(1), color=GREEN, fmt=gbps)]
    ctx.summary_metrics = metrics
    panels = [fm.panel(marks=marks)]
    flow_phase(ctx, fm, "No rules: RSS decides", "no rules", a.secs or 10, metrics, "where ★1 lands", panels, [])
    start_q = ctx.results[0].extra["flows"].get(sport, -1)
    state["target"] = (start_q + 1) % n if start_q >= 0 else n - 1

    def add_rule() -> None:
        out = ctx.sh(
            f"ethtool -N {p1} flow-type tcp4 src-ip {ctx.cfg.ips[0]} dst-ip {ctx.cfg.ips[1]} "
            f"src-port {sport} dst-port {fm.port} action {state['target']}",
            1,
        )
        m = re.search(r"ID (\d+)", out)
        state["rule"] = int(m.group(1)) if m else None
        if state["rule"] is not None:
            rid = state["rule"]
            ctx.on_exit("ntuple rule", lambda: ctx.sh(f"ethtool -N {p1} delete {rid}", 1, check=False, show=False))

    def del_rule() -> None:
        if state["rule"] is not None:
            ctx.sh(f"ethtool -N {p1} delete {state['rule']}", 1, check=False)
        state["rule"] = None

    flow_phase(ctx, fm, f"Rule added: flow 1 → rx-{state['target']}", f"rule ★1 → rx-{state['target']}", a.secs or 10,
               metrics, f"★1 moves to rx-{state['target']}; every other flow stays put", panels, [(0, add_rule)])
    flow_phase(ctx, fm, "Rule deleted: back to RSS", "rule deleted", a.secs or 10, metrics, f"★1 returns to rx-{start_q}",
               panels, [(0, del_rule)])
    share_summary(ctx)
    if len(ctx.results) == 3:
        qs = [r.extra["flows"].get(sport, -1) for r in ctx.results]
        others_moved = sum(
            1
            for s in fm.sports[1:]
            if ctx.results[0].extra["flows"].get(s) != ctx.results[1].extra["flows"].get(s)
        )
        ok = qs[1] == state["target"]
        ctx.headlines += [
            f"Flow 1 queue by phase: rx-{qs[0]} → rx-{qs[1]} → rx-{qs[2]} "
            + (f"{GREEN}✔ rule honored{RESET}" if ok else f"{RED}✖ rule not honored{RESET}"),
            f"Other flows that moved when the rule went in: {others_moved}",
        ]


def demo_arfs(ctx: Ctx) -> None:
    a = ctx.args
    p1 = ctx.ifname(1)
    steering_setup(ctx, a.queues)
    qcpus = ctx.queue_cpus(1)
    app_cpus = [c for c in qcpus.values() if c >= 0]
    if len(app_cpus) < 2:
        raise DemoError(f"aRFS needs at least 2 RX queues on distinct CPUs, have {qcpus}")
    ctx.begin("Accelerated RFS: the NIC follows the application", len(app_cpus))
    ctx.intro(
        ctx.title,
        [
            f"One TCP flow at {a.rate}b/s into an iperf3 server. Every {p1} RX queue's interrupt is on its own CPU:",
            "   " + ",  ".join(f"rx-{q} → CPU{c}" for q, c in qcpus.items()),
            "We move the server thread between CPUs with taskset. The kernel notices (RFS) and calls the driver's",
            "ndo_rx_flow_steer, which writes the flow into the NIC's flow table so frames arrive on the queue whose",
            "interrupt runs on the application's CPU.",
        ],
    )
    ctx.set_features(1, ntuple=True)
    ctx.set_sysctl("net.core.rps_sock_flow_entries", "32768")
    ctx.set_rps(1, "0", 4096)
    srv = ctx.iperf_server(5314, cpu=app_cpus[0])
    state = {"cpu": app_cpus[0]}
    h = holder()
    restart_client(ctx, h, 5314, ["-b", a.rate], cpu=0)

    def move(cpu: int) -> Callable[[], None]:
        def run() -> None:
            ctx.sh(f"taskset -a -pc {cpu} {srv.pid}")
            state["cpu"] = cpu

        return run

    def tags() -> dict[int, str]:
        return {q: f"{YELLOW}◀ application is on CPU{c}{RESET}" for q, c in ctx.queue_cpus(1).items() if c == state["cpu"]}

    metrics = [m_wire(ctx)]
    for q in qcpus:
        metrics.append(
            Metric(f"q{q}", f"rx-{q} interrupts (CPU{qcpus[q]})", lambda r, q=q: r.irq(ctx.cfg.rxq_irq(1, q)), "/s",
                   color=QUEUE_COLORS[q % len(QUEUE_COLORS)])
        )
    ctx.summary_metrics = metrics[1:]
    panels = [queue_panel(ctx, 1, tags), cpu_panel(ctx, {})]
    for cpu in app_cpus:
        ctx.phase(
            f"iperf3 server thread on CPU{cpu}",
            a.secs or 10,
            metrics,
            look=f"interrupts move to the queue whose IRQ is on CPU{cpu}",
            panels=panels,
            actions=[(0, move(cpu))],
            tag=f"app on CPU{cpu}",
        )
    for r, cpu in zip(ctx.results, app_cpus):
        rates = {q: r.avg.get(f"q{q}", 0.0) for q in qcpus}
        hot = max(rates, key=lambda q: rates[q])
        ok = qcpus[hot] == cpu
        ctx.headlines.append(
            f"app on CPU{cpu} → NIC delivered on rx-{hot} (IRQ on CPU{qcpus[hot]}) "
            + (f"{GREEN}✔ followed{RESET}" if ok else f"{RED}✖ did not follow{RESET}")
        )


def demo_channels(ctx: Ctx) -> None:
    a = ctx.args
    p1 = ctx.ifname(1)
    ctx.begin("Live queue reconfiguration under load", 1)
    ctx.intro(
        ctx.title,
        [
            f"4 TCP streams run the whole time while ethtool -L changes {p1}'s queue count 2 → 1 → 3 → 2.",
            "The driver only starts or stops the queues that change, and reprograms the channel mask,",
            "RETA and IRQs without taking the link down.",
        ],
    )
    h = holder()
    ctx.set_queues(2)
    ctx.iperf_server(5315)
    restart_client(ctx, h, 5315, ["-P", "4"])
    metrics = [m_wire(ctx), m_retrans(), Metric("drops", f"{p1} RX FIFO overflow drops", lambda r: r.reg(1, "ovf"), "/s",
                                                color=RED, total="frames")]
    ctx.summary_metrics = metrics
    secs = a.secs or 24
    steps = [(secs * 0.2, 1), (secs * 0.45, 3), (secs * 0.7, 2)]
    ctx.phase(
        "ethtool -L under a full-rate TCP load",
        secs,
        metrics,
        look="queues appear and disappear in the panel while the wire-rate sparkline never drops to 0",
        panels=[queue_panel(ctx, 1), cpu_panel(ctx)],
        actions=[(t, lambda k=k: ctx.set_queues(k)) for t, k in steps],
        warmup=1.0,
    )
    if ctx.results:
        r = ctx.results[0]
        ctx.headlines.append(
            f"3 live queue changes: wire rate averaged {r.avg['wire']:.1f} Gb/s, lowest sample {r.extra['min']['wire']:.1f} Gb/s, "
            f"{int(r.total['retrans'])} retransmits, {int(r.total['drops'])} drops"
        )


def mc_bin(mac: str) -> int:
    return (zlib.crc32(bytes.fromhex(mac.replace(":", ""))) ^ 0xFFFFFFFF) >> 26


def demo_filter(ctx: Ctx) -> None:
    a = ctx.args
    p0, p1 = ctx.ifname(0), ctx.ifname(1)
    mac1 = ctx.port_file(1, f"/sys/class/net/{p1}/address")
    stranger = "02:00:00:de:ad:01"
    joined = re.findall(r"link\s+([0-9a-f:]{17})", ctx.sh(f"ip maddr show dev {p1}", 1, show=False))
    used = {mc_bin(m) for m in joined}
    mcast = next(m for m in (f"01:00:5e:01:01:{i:02x}" for i in range(1, 256)) if mc_bin(m) not in used)
    ctx.begin("MAC address filtering in hardware", 5)
    ctx.intro(
        ctx.title,
        [
            f"{p0} sends {si(a.pps, 'frames/s')} raw frames to a chosen destination MAC; we watch where they end up.",
            "rx_mac's filter accepts: our unicast MAC, broadcast, multicast whose CRC hash bit is set, or anything in",
            "promiscuous mode. Everything else is dropped at the frame's end in hardware, before PCIe and the host.",
        ],
    )
    vmax = a.pps * 1.25
    metrics = [
        Metric("sent", f"Frames sent by {p0}", lambda r: r.dev(0, "tx_packets"), "f/s", vmax=vmax, color=BLUE, total="frames"),
        Metric("dropped", f"Dropped by {p1}'s MAC filter (HW)", lambda r: r.reg(1, "filtered"), "f/s", vmax=vmax, color=RED,
               total="frames"),
        Metric("delivered", f"Delivered to {p1}'s host stack", lambda r: r.dev(1, "rx_packets"), "f/s", vmax=vmax,
               color=GREEN, total="frames"),
    ]
    ctx.summary_metrics = metrics
    h = holder()
    state = {"promisc": False, "joined": False}

    def send(dst: str) -> Callable[[], None]:
        def run() -> None:
            if h.get("tx") is not None:
                ctx.stop(h["tx"])
            h["tx"] = ctx.spawn([sys.executable, str(HERE / "rawtx.py"), "--ifname", p0, "--dst", dst, "--pps", str(a.pps)])
            ctx.log.append(f"host$ rawtx.py --ifname {p0} --dst {dst} --pps {a.pps}")

        return run

    def promisc(on: bool) -> Callable[[], None]:
        def run() -> None:
            if on and not state["promisc"]:
                ctx.on_exit("promisc", lambda: ctx.sh(f"ip link set dev {p1} promisc off", 1, check=False, show=False))
            if on != state["promisc"]:
                ctx.sh(f"ip link set dev {p1} promisc {'on' if on else 'off'}", 1)
            state["promisc"] = on

        return run

    def join() -> None:
        ctx.sh(f"ip maddr add {mcast} dev {p1}", 1)
        state["joined"] = True
        ctx.on_exit("maddr", lambda: ctx.sh(f"ip maddr del {mcast} dev {p1}", 1, check=False, show=False))

    def where(r: Rates, el: float) -> list[str]:
        cols, _ = term_size()
        sent = max(r.dev(0, "tx_packets"), 1.0)
        dropped = r.reg(1, "filtered") / sent
        delivered = min(1.0, r.dev(1, "rx_packets") / sent)
        w = max(20, min(70, cols - 40))
        d = int(round(dropped * w))
        g = min(w - d, int(round(delivered * w)))
        flags = f"promisc {'on' if state['promisc'] else 'off'}, group {'joined' if state['joined'] else 'not joined'}"
        return [
            f" {BOLD}Where the frames went{RESET}  {GREY}({p1} MAC {mac1}; {flags}){RESET}",
            f"   {RED}{'█' * d}{GREEN}{'█' * g}{GREY}{'·' * (w - d - g)}{RESET}  "
            f"{RED}dropped in HW {dropped * 100:.0f}%{RESET}  {GREEN}to host {delivered * 100:.0f}%{RESET}",
        ]

    cases = [
        (f"Unicast to {p1}'s own MAC (control)", "own MAC", "accepted", [send(mac1)]),
        (f"Unicast to a stranger {stranger}", "stranger", "dropped in hardware, the host never sees them", [send(stranger)]),
        ("Same stranger, promiscuous mode on", "stranger + promisc", "now delivered to the host",
         [promisc(True), send(stranger)]),
        (f"Multicast {mcast}, group not joined", "mcast, not joined",
         f"hash bin {mc_bin(mcast)} clear (joined groups use bins {sorted(used)}) → dropped",
         [promisc(False), send(mcast)]),
        ("Multicast after ip maddr add", "mcast, joined", "driver sets the hash bit → delivered", [join, send(mcast)]),
    ]
    for title, tag, look, acts in cases:
        ctx.phase(title, a.secs or 8, metrics, look=look, panels=[where], actions=[(0, f) for f in acts], tag=tag)
    if h.get("tx") is not None:
        ctx.stop(h["tx"])
    for r in ctx.results:
        sent = max(1.0, r.total["sent"])
        ctx.headlines.append(
            f"{pad(r.name, 20)} {RED}{r.total['dropped'] / sent * 100:5.1f}% dropped in HW{RESET}  "
            f"{GREEN}{min(1.0, r.total['delivered'] / sent) * 100:5.1f}% to host{RESET}"
        )


def demo_vlan(ctx: Ctx) -> None:
    a = ctx.args
    p0, p1 = ctx.ifname(0), ctx.ifname(1)
    vid = a.vid
    v0, v1 = f"{p0}.{vid}", f"{p1}.{vid}"
    ip0, ip1 = f"10.{vid % 256}.0.1", f"10.{vid % 256}.0.2"
    ctx.begin("802.1Q VLAN tag insert and strip offload", 2)
    ctx.intro(
        ctx.title,
        [
            f"VLAN {vid} on both ports ({v0} {ip0} ↔ {v1} {ip1}), 2 TCP streams across it.",
            "TX: the driver passes the tag in the meta word and tx_vlan inserts it; TSO and checksum still work",
            "with the 18-byte header. RX: rx_vlan strips the tag, fixes the checksum, and the driver hands the TCI",
            "to the kernel as metadata (__vlan_hwaccel_put_tag).",
        ],
    )
    for p, dev, ip in ((0, v0, ip0), (1, v1, ip1)):
        ctx.sh(f"ip link del {dev}", p, check=False, show=False)
        ctx.sh(f"ip link add link {ctx.ifname(p)} name {dev} type vlan id {vid}", p)
        ctx.on_exit(dev, lambda p=p, dev=dev: ctx.sh(f"ip link del {dev}", p, check=False, show=False))
        ctx.sh(f"ip addr add {ip}/24 dev {dev}", p)
        ctx.sh(f"ip link set dev {dev} up", p)
    ctx.save_features(0, ["rxvlan", "txvlan"])
    ctx.save_features(1, ["rxvlan", "txvlan"])
    h = holder()
    ctx.iperf_server(5316, cpu=a.rx_cpu)
    metrics = [
        m_wire(ctx),
        Metric("vpps", f"Frames received on {v1}", lambda r: r.extra(v1, "rx_packets"), "f/s", color=YELLOW),
        m_busy(a.tx_cpu, f"Sender core CPU{a.tx_cpu} busy"),
        m_retrans(),
    ]
    ctx.summary_metrics = metrics

    def offload(on: bool) -> Callable[[], None]:
        def run() -> None:
            for p in range(2):
                ctx.set_features(p, rxvlan=on, txvlan=on)
            if h.get("cli") is None:
                ctx.wait_ping(ip1)
                restart_client(ctx, h, 5316, ["-P", "2"], cpu=a.tx_cpu, dst=ip1)

        return run

    def capture(key: str) -> Callable[[], None]:
        def run() -> None:
            out = tcpdump(ctx, 1, f"vlan {vid}", n=3, flags="-nn -e")
            h[key] = [f"   {GREY}{line[:150]}{RESET}" for line in out.splitlines()[:3]] or [f"   {RED}nothing captured{RESET}"]

        return run

    for on, title, look in (
        (False, "Offload off: the kernel inserts and strips the 4-byte tag", "tagged traffic still at line rate (software path)"),
        (True, "Offload on: tx_vlan inserts, rx_vlan strips in hardware", "same line rate; the tag now rides in metadata"),
    ):
        key = f"cap{int(on)}"
        ctx.phase(
            title,
            a.secs or 10,
            metrics,
            look=look,
            panels=[lines_panel(f"tcpdump -e on {p1} (the kernel re-shows the stripped tag from metadata)", h, key)],
            actions=[(0, offload(on)), (3, capture(key))],
            tag="HW insert/strip" if on else "SW tagging",
        )
    if len(ctx.results) == 2:
        off, on = ctx.results[0].avg, ctx.results[1].avg
        ctx.headlines.append(
            f"VLAN {vid}: {off['wire']:.1f} Gb/s with software tagging, {on['wire']:.1f} Gb/s with hardware insert/strip "
            f"(sender CPU {off[f'cpu{a.tx_cpu}']:.0f}% → {on[f'cpu{a.tx_cpu}']:.0f}%)"
        )


def port_metrics(ctx: Ctx, p: int) -> list[Metric]:
    name = ctx.ifname(p)
    return [
        Metric(f"tx{p}", f"{name} TX", lambda r: r.gbps_tx(p), vmax=LINE_GBPS, color=BLUE, fmt=gbps),
        Metric(f"rx{p}", f"{name} RX", lambda r: r.gbps_rx(p), vmax=LINE_GBPS, color=GREEN, fmt=gbps),
        Metric(f"ovf{p}", f"{name} RX FIFO overflow", lambda r: r.reg(p, "ovf"), "/s", color=RED, total="frames"),
        Metric(f"crc{p}", f"{name} CRC / PCS errors", lambda r: r.reg(p, "crc") + r.reg(p, "pcs"), "/s", color=RED,
               total="frames"),
        Metric(f"flt{p}", f"{name} MAC-filtered + undersize", lambda r: r.reg(p, "filtered") + r.reg(p, "undersize"), "/s",
               color=ORANGE, total="frames"),
        Metric(f"pause{p}", f"{name} PAUSE sent / obeyed", lambda r: r.reg(p, "tx_pause") + r.reg(p, "rx_pause"), "/s",
               color=CYAN, total="frames"),
    ]


def demo_dash(ctx: Ctx) -> None:
    ctx.begin("Live dashboard", 1)
    metrics = port_metrics(ctx, 0) + port_metrics(ctx, 1)
    ctx.summary_metrics = metrics
    ctx.args.auto = True
    ctx.phase(
        "Both ports, all hardware counters (Ctrl-C to quit)",
        ctx.args.secs or 10**9,
        metrics,
        note="Σ = count since the dashboard started. Run any demo or your own traffic in another terminal.",
        panels=[queue_panel(ctx, 0), queue_panel(ctx, 1), cpu_panel(ctx)],
    )


@dataclass
class Demo:
    name: str
    feature: str
    shows: str
    visual: str
    fn: Callable[[Ctx], None]


DEMOS = [
    Demo("linerate", "25G line rate + jumbo frames", "TCP at 99%+ of 25 Gb/s at MTU 1500 and 9000",
         "live wire-rate gauge vs 25G, frames/s, CPU per core", demo_linerate),
    Demo("tso", "Hardware TSO", "64 KB sends cut into MSS segments by tx_tso",
         "TSO off vs on: throughput, sender CPU, Gb/s ÷ sender utilization + tcpdump 64 KB vs 1448 B", demo_tso),
    Demo("csum", "TX/RX checksum offload", "NIC inserts TX checksums, hands RX CHECKSUM_COMPLETE",
         "4-phase ladder: sender / receiver CPU with each offload off vs on", demo_csum),
    Demo("rss", "RSS + live RETA", "Toeplitz hash spreads TCP flows; ethtool -X moves them live",
         "64-cell RETA strip, flows grouped by queue, per-queue share bars", demo_rss),
    Demo("ntuple", "ntuple flow rules", "ethtool -N pins one exact 4-tuple to a chosen queue",
         "★ flow jumps queues when the rule is added, returns when deleted", demo_ntuple),
    Demo("arfs", "Accelerated RFS", "NIC flow table follows the app's CPU via ndo_rx_flow_steer",
         "per-queue interrupt bars; hot queue tracks the iperf3 thread as it moves", demo_arfs),
    Demo("pause", "802.3x PAUSE flow control", "Slow receiver: FIFO drops without PAUSE, none with it",
         "drops vs PAUSE counters, retransmits, live link diagram", demo_pause),
    Demo("filter", "Hardware MAC filter", "Unicast/multicast/promisc filtering before PCIe",
         "sent vs dropped-in-HW vs delivered, per case", demo_filter),
    Demo("vlan", "VLAN insert/strip offload", "802.1Q tag handled in tx_vlan/rx_vlan with TSO intact",
         "software vs hardware tagging at line rate + tcpdump -e", demo_vlan),
    Demo("channels", "Live queue reconfiguration", "ethtool -L under full load without dropping the link",
         "queues appear/disappear while the throughput sparkline stays flat", demo_channels),
    Demo("dash", "Live dashboard", "All per-port HW counters, queues and CPUs",
         "free-running dashboard for ad-hoc demos", demo_dash),
]
