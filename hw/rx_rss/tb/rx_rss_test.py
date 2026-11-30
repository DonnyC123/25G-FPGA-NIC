import ipaddress
import random

import cocotb
from scapy.layers.inet import IP, TCP, UDP
from scapy.layers.inet6 import IPv6
from scapy.layers.l2 import Ether
from scapy.packet import Packet, Raw

from hw.common.pkg import rss_pkg as pkg
from hw.rx_parser.tb.parser_frames import KNOWN_FRAMES, valid_frame
from hw.rx_parser.tb.rx_parser_model import parse
from hw.rx_rss.tb.rss_model import (
    DEFAULT_KEY,
    MS_VECTORS,
    FlowCmd,
    flow_idx,
    flow_key,
    toeplitz,
    vector_input,
)
from hw.rx_rss.tb.rx_rss_test_base import RxRssTestBase
from hw.tb_utils.net.packets import add_fcs, pad


def stream(data: bytes) -> bytes:
    return add_fcs(pad(data))


def vector_frame(src: str, dst: str, l4: Packet) -> bytes:
    l3 = IPv6(src=src, dst=dst) if ":" in src else IP(src=src, dst=dst)
    eth = Ether(src="02:00:00:00:00:01", dst="02:00:00:00:00:02")
    return stream(bytes(eth / l3 / l4))


def random_reta() -> list[int]:
    return [random.randrange(pkg.RSS_MAX_QUEUES) for _ in range(pkg.RETA_SIZE)]


ZERO_RETA = [0] * pkg.RETA_SIZE


def random_flow_frame() -> bytes:
    if random.random() < 0.5:
        src, dst = (str(ipaddress.IPv4Address(random.getrandbits(32))) for _ in range(2))
    else:
        src, dst = (str(ipaddress.IPv6Address(random.getrandbits(128))) for _ in range(2))
    l4_type = TCP if random.random() < 0.5 else UDP
    l4 = l4_type(sport=random.getrandbits(16), dport=random.getrandbits(16))
    return vector_frame(src, dst, l4 / Raw(random.randbytes(random.randint(0, 64))))


def flow_cmd(frame: bytes, chan: int) -> FlowCmd:
    key = flow_key(parse(frame))
    return FlowCmd(flow_idx(key), key, chan)


async def send_all(tb: RxRssTestBase, frames: list[bytes]) -> None:
    for frame in frames:
        await tb.sequence.add_frame(frame)
        await tb.sequence.add_idle(random.choice([0, 0, 1]))


@cocotb.test()
async def test_model_matches_microsoft_vectors(dut) -> None:
    for src, sport, dst, dport, l3_hash, l4_hash in MS_VECTORS:
        assert toeplitz(vector_input(src, dst), DEFAULT_KEY) == l3_hash
        assert toeplitz(vector_input(src, dst, sport, dport), DEFAULT_KEY) == l4_hash
    tb = await RxRssTestBase.start(dut)
    await tb.finish()


@cocotb.test()
async def test_microsoft_vectors(dut) -> None:
    tb = await RxRssTestBase.start(dut)
    seq = tb.sequence
    for src, sport, dst, dport, _, _ in MS_VECTORS:
        await seq.add_frame(vector_frame(src, dst, TCP(sport=sport, dport=dport)))
        await seq.add_frame(vector_frame(src, dst, UDP(sport=sport, dport=dport)))
        await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_microsoft_vectors_udp_ports(dut) -> None:
    tb = await RxRssTestBase.start(dut, udp_ports_en=True)
    seq = tb.sequence
    for src, sport, dst, dport, _, _ in MS_VECTORS:
        await seq.add_frame(vector_frame(src, dst, UDP(sport=sport, dport=dport)))
        await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_known_frames(dut) -> None:
    tb = await RxRssTestBase.start(dut, udp_ports_en=True)
    seq = tb.sequence
    for packet in KNOWN_FRAMES:
        await seq.add_frame(stream(bytes(packet)))
        await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_random_key_and_reta(dut) -> None:
    tb = await RxRssTestBase.start(
        dut,
        key=random.randbytes(pkg.RSS_KEY_BYTES),
        udp_ports_en=random.random() < 0.5,
        reta=random_reta(),
    )
    seq = tb.sequence
    seq.bubble_rate = 0.1
    for _ in range(300):
        await seq.add_frame(stream(valid_frame()))
        await seq.add_idle(random.choice([0, 0, 1, 3]))
    await tb.finish()


@cocotb.test()
async def test_flow_hits(dut) -> None:
    tb = await RxRssTestBase.start(dut, reta=random_reta())
    flows = [random_flow_frame() for _ in range(40)]
    for frame in flows[:30]:
        await tb.program_flow(flow_cmd(frame, random.randrange(pkg.RSS_MAX_QUEUES)))
    for _ in range(4):
        await send_all(tb, random.sample(flows, len(flows)))
    await tb.finish()


@cocotb.test()
async def test_flow_slot_collision(dut) -> None:
    tb = await RxRssTestBase.start(dut, reta=ZERO_RETA)
    hit = vector_frame("10.0.0.1", "10.0.0.2", TCP(sport=0x1234, dport=80))
    miss = vector_frame("10.0.0.1", "10.0.0.2", TCP(sport=0x3412, dport=80))
    cmd = flow_cmd(hit, 3)
    assert cmd.idx == flow_cmd(miss, 3).idx
    await tb.program_flow(cmd)
    await send_all(tb, [hit, miss] * 5)
    await tb.finish()


@cocotb.test()
async def test_flow_proto_and_version(dut) -> None:
    tb = await RxRssTestBase.start(dut, reta=ZERO_RETA)
    tcp = vector_frame("10.0.0.1", "10.0.0.2", TCP(sport=1000, dport=2000))
    udp = vector_frame("10.0.0.1", "10.0.0.2", UDP(sport=1000, dport=2000))
    v4 = vector_frame("10.0.0.1", "10.0.0.2", UDP(sport=0, dport=0))
    v6 = vector_frame("a00:1:a00:2::", "::", UDP(sport=0, dport=0))
    assert flow_cmd(v4, 1).idx == flow_cmd(v6, 1).idx
    await tb.program_flow(flow_cmd(tcp, 2))
    await tb.program_flow(flow_cmd(v4, 1))
    await send_all(tb, [tcp, udp, v4, v6] * 3)
    await tb.finish()


@cocotb.test()
async def test_flow_invalidate_and_flush(dut) -> None:
    tb = await RxRssTestBase.start(dut, reta=ZERO_RETA)
    flows = [random_flow_frame() for _ in range(8)]
    cmds = [flow_cmd(frame, 1 + i % 3) for i, frame in enumerate(flows)]
    for cmd in cmds:
        await tb.program_flow(cmd)
    await send_all(tb, flows)
    await tb.program_flow(FlowCmd(cmds[0].idx, cmds[0].key, 0, valid=False))
    await send_all(tb, flows)
    await tb.program_flow(FlowCmd(0, cmds[0].key, 0, flush=True))
    await send_all(tb, flows)
    await tb.finish()


@cocotb.test()
async def test_flow_reprogram(dut) -> None:
    tb = await RxRssTestBase.start(
        dut, key=random.randbytes(pkg.RSS_KEY_BYTES), udp_ports_en=random.random() < 0.5, reta=random_reta()
    )
    flows = [random_flow_frame() for _ in range(50)]
    for _ in range(3):
        for frame in random.sample(flows, 20):
            await tb.program_flow(flow_cmd(frame, random.randrange(pkg.RSS_MAX_QUEUES)))
        traffic = random.choices(flows, k=80) + [stream(valid_frame()) for _ in range(20)]
        await send_all(tb, random.sample(traffic, len(traffic)))
    await tb.finish()


@cocotb.test()
async def test_reta_reprogram(dut) -> None:
    tb = await RxRssTestBase.start(dut)
    seq = tb.sequence
    for _ in range(3):
        for _ in range(50):
            await seq.add_frame(stream(valid_frame()))
        await tb.program_reta(random_reta())
    await tb.finish()
