# NIC feature demos

Visual, on-demand demos of every feature the 25G FPGA NIC implements. Each demo runs on the
two-port loop setup (`enp1s0` 10.25.0.1 in the root netns → cable → `enp1s0d1` 10.25.0.2 in netns
`peer`), shows a live full-screen dashboard while it flips the feature off and on, then prints a
before/after comparison that stays in the terminal scrollback.

Everything is plain Python 3 stdlib plus `iperf3`, `ethtool`, `ip`, `taskset` and `tcpdump`.

```sh
sudo python3 sw/demo/nicdemo.py list       # the feature list below, in the terminal
sudo python3 sw/demo/nicdemo.py check      # preflight: netns, IPs, ping, BAR, PCIe Gen3 x8, irqbalance
sudo python3 sw/demo/nicdemo.py setup      # build the netns topology if nic_setup.sh hasn't
sudo python3 sw/demo/nicdemo.py reset      # stuck NIC: kill traffic, rmmod, PCI reset, insmod, setup, check
sudo python3 sw/demo/nicdemo.py pause      # run one demo
sudo python3 sw/demo/nicdemo.py all        # every demo in order, Enter between them
sudo python3 sw/demo/nicdemo.py all --quick  # every demo back to back with 4 s phases, then a one-line recap each
```

Each phase waits for Enter so you can talk over it; `--auto` runs straight through and `--secs N` sets
every phase length. Ctrl-C at any point stops traffic and restores every setting the demo touched
(features, pause, channel counts, IRQ affinity, RPS/RFS sysctls, MTU, VLAN devices, ntuple rules,
promisc, multicast groups).

## Features

| # | Demo | Feature | What the audience sees |
|---|------|---------|------------------------|
| 1 | `linerate` | 25 Gb/s line rate, jumbo frames | Wire-rate gauge against 25G (frames + FCS + preamble + IFG), % of line, frames/s, retransmits, CPU per core. MTU 1500 then 9000. |
| 2 | `tso` | Hardware TSO (`tx_tso`) | TSO off vs on: throughput, sender-core CPU, Gb/s ÷ sender utilization. Then a tcpdump proof: the host hands the NIC ~64 KB frames and the wire carries 1448 B segments. |
| 3 | `csum` | TX checksum insert, RX `CHECKSUM_COMPLETE` | Four phases: TX csum off/on (sender CPU), RX csum off/on (receiver CPU). |
| 4 | `rss` | Toeplitz RSS + RETA | 12 TCP flows grouped by the RX queue they land on, a coloured 64-cell RETA strip, and per-queue interrupt rates. `ethtool -X` rewrites the RETA live: all flows jump to rx-0, then go back to exactly the same queues. |
| 5 | `ntuple` | Exact-match flow rules | One flow (★1) moves to a chosen queue when `ethtool -N` adds a rule and moves back when it is deleted. The other flows never move. |
| 6 | `arfs` | Accelerated RFS | One TCP flow; the iperf3 server thread is moved CPU1 → CPU2 → CPU3 with taskset, and the hot RX queue follows it. |
| 7 | `pause` | 802.3x PAUSE | Slow receiver (1 queue, busy loop on its IRQ core). PAUSE off: RX FIFO overflow drops and TCP retransmits. PAUSE on: 0 drops while the PAUSE-sent/PAUSE-obeyed counters climb. A link diagram shows XOFF flowing back. |
| 8 | `filter` | Hardware MAC filter | Raw frames to our MAC, a stranger's MAC, a stranger in promisc mode, and a multicast group before and after `ip maddr add`. A bar shows dropped-in-HW vs delivered-to-host for each case. |
| 9 | `vlan` | 802.1Q insert/strip | VLAN 100 on both ports at line rate with software vs hardware tagging, plus `tcpdump -e` showing the tag the NIC stripped into metadata. |
| 10 | `channels` | Live `ethtool -L` | 4 TCP streams while the queue count goes 2 → 1 → 3 → 2. Queues appear and disappear in the panel and the throughput sparkline never hits zero. |
| 11 | `dash` | All hardware counters | Free-running dashboard: per-port TX/RX Gb/s, FIFO overflow, CRC/PCS, filtered/undersize, PAUSE, per-queue IRQs, per-CPU load. Run it in a second terminal during any demo or ad-hoc test. |

## Where the numbers come from

- NIC counters are read straight from BAR0 (same map as `sw/nicdump.py`): RX overflow 0x84,
  CRC 0x88, PCS 0x8C, undersize 0x90, MAC-filtered 0x94, PAUSE rx 0x98 / tx 0x9C, per-port stride 0x400.
- Rates for `enp1s0d1` come from `/proc/<pid>/net/dev` of a helper process inside netns `peer`;
  retransmits come from the root netns `/proc/net/snmp` (the sender's side).
- "Wire rate" = (RX bytes + 24 B × RX frames) × 8: FCS, preamble and inter-frame gap included, so it
  tops out at 25.00 Gb/s whatever the MTU.
- Per-flow queue placement (`rss`, `ntuple`) uses `SO_INCOMING_CPU` from the receiver socket. RX queue
  IRQs are pinned to distinct CPUs and RPS is turned off, so CPU ↔ queue is one-to-one.
- `arfs` shows per-queue interrupt rates instead, because RFS must be on and software RFS would hide
  which hardware queue delivered the frame.

## Options

| Option | Default | Used by |
|---|---|---|
| `--secs N` | per demo | all: seconds per phase |
| `--auto` | off | all: no Enter between phases |
| `--quick` | off | all: `--auto` with 4 s phases and no pauses (`--secs` still overrides) |
| `--tx-cpu / --rx-cpu` | 1 / 3 | sender core / receiver core (the starved core in `pause`) |
| `--hog nice\|rt\|none` | nice | `pause`: how to starve the RX core (`rt` if PAUSE-off shows no drops) |
| `--udp` | off | `pause`: UDP blast instead of TCP |
| `--queues` | 3 | `rss`, `ntuple`, `arfs` (port 0 drops to 1 queue to free channels) |
| `--flows`, `--flow-rate` | 12 (6 for ntuple), 200 Mb/s | `rss`, `ntuple` |
| `--streams`, `--bidir` | 2, off | `linerate` |
| `--rate` | 2G | `arfs` iperf3 `-b` |
| `--pps` | 100000 | `filter` |
| `--vid` | 100 | `vlan` |

Ports, namespace, IPs and PCI address can be overridden with `NIC_P0`, `NIC_P1`, `NIC_NS`, `NIC_IP0`,
`NIC_IP1`, `NIC_PCI`.

## Testing against another NIC

`--p0` (sender, root netns) and `--p1` (receiver, netns `peer`) pick any two cabled ports, so the same demos run
FPGA → FPGA, FPGA → commercial card, commercial card → FPGA, or between two commercial ports. The four ports
have short names:

| Name | Interface | Card |
|---|---|---|
| `fpga0` | `enp1s0` | FPGA port 0 |
| `fpga1` | `enp1s0d1` | FPGA port 1 |
| `nic0` | `enp2s0f0` | QLogic FastLinQ (qede) port 0 |
| `nic1` | `enp2s0f1` | QLogic FastLinQ (qede) port 1 |

Recable, run `setup` once with the pair, and every later command uses it until the next `setup` or a reboot
(the pair is saved in `/run/nicdemo_ports`):

```sh
sudo python3 sw/demo/nicdemo.py ports                       # all 4 ports: driver, netns, link, current role
sudo python3 sw/demo/nicdemo.py setup --p0 fpga0 --p1 nic0  # FPGA sends, qede receives
sudo python3 sw/demo/nicdemo.py all --quick
sudo python3 sw/demo/nicdemo.py setup --p0 nic0 --p1 fpga0  # qede sends, FPGA receives
sudo python3 sw/demo/nicdemo.py setup --p0 fpga0 --p1 fpga1 # back to the FPGA loop
```

`setup` clears the demo IPs everywhere, returns every other port from `peer` to the root netns, moves `--p1`
in, and sets qede link mode for its partner (forced 25G/FEC off against the FPGA, autoneg against qede).

- Each port's driver is detected. FPGA ports read counters from BAR0 by `dev_port`; other ports read
  `ethtool -S` (qede: `brb_discards`+`no_buff_discards` as overflow, `rx_crc_errors`, `mac_filter_discards`,
  `rx_pause_frames`/`tx_pause_frames`). Queue IRQs are `<if>-rx-N` on the FPGA and `<if>-fp-N` on qede.
- Features a driver marks `[fixed]` (qede: RX checksum, VLAN insert/strip) are logged and left as is.
- TX features (tso, csum TX, vlan TX) are exercised on `--p0`; RX features (rss, ntuple, arfs, filter, pause,
  csum RX, channels) on `--p1`. Swap the ports to test the other card's side.
- `reset` only reloads the FPGA driver, then reruns `setup` for the saved pair.

## Before a demo

1. `sudo python3 sw/demo/nicdemo.py check`. In particular PCIe must be 8GT/s x8: at Gen2, RX overflows at
   ~20 Gb/s and every throughput demo looks like a regression.
2. Stop irqbalance (`sudo systemctl stop irqbalance`) so the pinned queue IRQs stay put.
3. Use a terminal at least 130 columns × 40 rows.

## If something looks wrong

- `pause` shows no drops with PAUSE off: the receiver kept up. Re-run with `--hog rt` (SCHED_FIFO busy loop,
  kernel RT throttling still leaves 5%).
- `rss`/`ntuple` show flows as "unmapped": the RX IRQ affinity didn't stick (irqbalance), or RPS was
  re-enabled.
- A demo was killed with SIGKILL and left state behind (Ctrl-C always restores): reload the driver
  (`sudo rmmod eth_xdma`, `bazel run //sw/driver:install`, `bash ~/nic_setup.sh`) to get default features,
  queues and RETA back, and `sudo pkill -f '[i]perf3 -s -p 53'` for leftover servers.
