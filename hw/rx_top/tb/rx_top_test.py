import random
from enum import Enum, auto

import cocotb
from cocotb.triggers import ClockCycles

from hw.common.pkg import parser_pkg, pause_pkg, pcs_pkg, rss_pkg
from hw.common.pkg.rx_meta_pkg import (
    RX_META_BYTES,
    RX_META_CSUM_OFF,
    RX_META_FLAGS_OFF,
    RX_META_TYPE_OFF,
    RX_META_VLAN_BIT,
)
from hw.rx_csum.tb.rx_csum_model import expected_csum
from hw.rx_parser.tb.parser_frames import valid_frame
from hw.rx_rss.tb.rss_model import HashType
from hw.rx_top.tb.rx_top_model import BROADCAST, MacFilter, mc_hash_bucket
from hw.rx_top.tb.rx_top_test_base import RxTopTestBase
from hw.tb_utils.net.checksum import CSUM_MASK
from hw.tb_utils.net.packets import ETH_MAX_LEN, pad, random_ip_frame
from hw.tb_utils.net.pause import ADDR_BYTES, XOFF_QUANTA, pause_frame
from hw.tb_utils.net.pcs_blocks import corruptions, encode
from hw.tb_utils.random_utils import pick, random_frame


class Action(Enum):
    FRAME = auto()
    IP = auto()
    IDLE = auto()
    CORRUPT = auto()
    BAD_FCS = auto()
    SLIP = auto()


ACTION_WEIGHTS = {
    Action.FRAME: 45,
    Action.IP: 10,
    Action.IDLE: 22,
    Action.CORRUPT: 10,
    Action.BAD_FCS: 10,
    Action.SLIP: 3,
}


MIN_LEN = pcs_pkg.ETH_MIN_FRAME_BYTES - pcs_pkg.ETH_FCS_BYTES
MC_GROUPS = 4
PAUSE_QUANTA = (1, 37, 300)
PAUSE_SETTLE_CYCLES = 100
XOFF_FRAMES = 12
XOFF_FRAME_LEN = 400


def random_lane() -> int:
    return random.choice((0, 4))


def random_unicast() -> bytes:
    return bytes([random.randrange(256) & 0xFE]) + random.randbytes(5)


def random_multicast() -> bytes:
    return bytes([random.randrange(256) | 1]) + random.randbytes(5)


def random_pause(quanta: int) -> bytes:
    return pad(pause_frame(random.randbytes(ADDR_BYTES), quanta))


def addressed_frame(dmac: bytes) -> bytes:
    return dmac + random.randbytes(random.randint(MIN_LEN, 128) - len(dmac))


def random_mac_filter() -> MacFilter:
    return MacFilter(
        addr=random_unicast(),
        mc_hash=random.getrandbits(64),
        promisc=random.random() < 0.2,
        allmulti=random.random() < 0.2,
    )


@cocotb.test()
async def test_frame_sizes(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for lane in (0, 4):
        for length in range(max(lane, 1), 100):
            await seq.add_frame(random.randbytes(length), lane)
            await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_back_to_back(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for _ in range(60):
        await seq.add_frame(random_frame(4, 128), random_lane())
    await tb.finish()


@cocotb.test()
async def test_ip_frames(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for i in range(20):
        await seq.add_frame(random_ip_frame(ipv6=i % 2 == 1, fcs=False), random_lane())
        await seq.add_idle(random.randint(1, 4))
    await tb.finish()


@cocotb.test()
async def test_bubbles(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    tb.driver.bubble_rate = 0.3
    seq = tb.sequence
    for _ in range(40):
        await seq.add_frame(random_frame(4, 128), random_lane())
        await seq.add_idle(random.randint(0, 3))
    await tb.finish()


@cocotb.test()
async def test_backpressure(dut) -> None:
    tb = await RxTopTestBase.start(dut, ready_probability=0.3)
    seq = tb.sequence
    for _ in range(60):
        await seq.add_frame(random_frame(4, 128), random_lane())
        await seq.add_idle(random.randint(1, 4))
    await tb.finish()


@cocotb.test()
async def test_fifo_overflow_recovers(dut) -> None:
    tb = await RxTopTestBase.start(dut, ready_probability=0.05)
    seq = tb.sequence
    for _ in range(40):
        await seq.add_frame(random_frame(200, 600), random_lane())
        await seq.add_idle(2)
    await tb.set_ready(1.0)
    await seq.add_idle(64)
    for _ in range(40):
        await seq.add_frame(random_frame(4, 600), random_lane())
        await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    if tb.drops()["overflow_drops_o"] == tb.base_drops["overflow_drops_o"]:
        raise AssertionError("FIFO never overflowed")


@cocotb.test()
async def test_largest_frame(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for _ in range(5):
        await seq.add_frame(random.randbytes(ETH_MAX_LEN))
        await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_corrupted_frames_dropped(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for lane in (0, 4):
        for kind in corruptions(encode(bytes(30), lane)):
            await seq.add_corrupted_frame(random.randbytes(30), lane, kind)
            await seq.add_frame(random_frame(4, 128), random_lane())
            await seq.add_idle(2)
    await tb.finish()


@cocotb.test()
async def test_bad_fcs_dropped(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for lane in (0, 4):
        for length in range(4, 80):
            await seq.add_bad_fcs_frame(random.randbytes(length), lane)
            await seq.add_frame(random_frame(4, 128), random_lane())
    await tb.finish()


@cocotb.test()
async def test_undersize_dropped(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for lane in (0, 4):
        for length in range(MIN_LEN - 9, MIN_LEN + 9):
            await seq.add_frame(random.randbytes(length), lane)
            await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    short = tb.drops()["undersize_drops_o"] - tb.base_drops["undersize_drops_o"]
    assert short == 18, f"counted {short} undersize drops, want 18"


@cocotb.test()
async def test_mac_filter_unicast(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    own = random_unicast()
    await tb.set_filter(MacFilter(addr=own, promisc=False))
    for _ in range(80):
        dmac = random.choice((own, BROADCAST, random_unicast(), random_multicast()))
        await seq.add_frame(addressed_frame(dmac), random_lane())
        await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    assert seq.filtered > 0, "no frame was filtered"


@cocotb.test()
async def test_mac_filter_multicast(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    groups = [random_multicast() for _ in range(MC_GROUPS)]
    mc_hash = sum(1 << mc_hash_bucket(group) for group in groups)
    await tb.set_filter(MacFilter(addr=random_unicast(), mc_hash=mc_hash, promisc=False))
    for _ in range(60):
        dmac = random.choice(groups) if random.random() < 0.5 else random_multicast()
        await seq.add_frame(addressed_frame(dmac), random_lane())
        await seq.add_idle(random.randint(0, 2))
    filtered = seq.filtered
    await tb.set_filter(MacFilter(addr=random_unicast(), promisc=False, allmulti=True))
    for _ in range(20):
        await seq.add_frame(addressed_frame(random_multicast()), random_lane())
    await tb.finish()
    assert filtered > 0, "no multicast frame was filtered"
    assert seq.filtered == filtered, "allmulti filtered a multicast frame"


@cocotb.test()
async def test_mac_filter_random(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for _ in range(6):
        mac_filter = random_mac_filter()
        await tb.set_filter(mac_filter)
        dmacs = (mac_filter.addr, BROADCAST, random_unicast(), random_multicast())
        for _ in range(30):
            frame = addressed_frame(random.choice(dmacs))
            if random.random() < 0.15:
                await seq.add_bad_fcs_frame(frame, random_lane())
            else:
                await seq.add_frame(frame, random_lane())
            await seq.add_idle(random.randint(0, 2))
    await tb.finish()


@cocotb.test()
async def test_relock_after_slip(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for _ in range(5):
        await seq.add_frame(random_frame(4, 128), random_lane())
        await seq.add_garbage(random.randint(1, 65))
        await tb.relock()
        await seq.add_frame(random_frame(4, 128), random_lane())
    await tb.finish()


@cocotb.test()
async def test_reset_mid_frame(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    await seq.add_blocks(encode(random.randbytes(64))[:4])
    await tb.reset()
    await seq.add_frame(random_frame(4, 128))
    await tb.finish()


@cocotb.test()
async def test_random_traffic(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for _ in range(300):
        lane = random_lane()
        match pick(ACTION_WEIGHTS):
            case Action.FRAME:
                await seq.add_frame(random_frame(4, 128), lane)
            case Action.IP:
                await seq.add_frame(random_ip_frame(random.random() < 0.5, fcs=False), lane)
            case Action.IDLE:
                await seq.add_idle(random.randint(1, 4))
            case Action.CORRUPT:
                await seq.add_corrupted_frame(random_frame(4, 128), lane)
            case Action.BAD_FCS:
                await seq.add_bad_fcs_frame(random_frame(4, 128), lane)
            case Action.SLIP:
                await seq.add_garbage(random.randint(1, 65))
                await tb.relock()
    await tb.finish()


@cocotb.test()
async def test_rss_metadata(dut) -> None:
    queues = rss_pkg.RSS_MAX_QUEUES
    reta = [random.randrange(queues) for _ in range(rss_pkg.RETA_SIZE)]
    tb = await RxTopTestBase.start(
        dut,
        key=random.randbytes(rss_pkg.RSS_KEY_BYTES),
        udp_ports_en=True,
        reta=reta,
    )
    seq = tb.sequence
    for _ in range(150):
        await seq.add_frame(valid_frame(), random_lane())
        await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    types = {item[RX_META_TYPE_OFF] for item in tb.monitor.items}
    assert {HashType.L3, HashType.L4} <= types


@cocotb.test()
async def test_pause_frames_dropped(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    await tb.set_filter(MacFilter(addr=random_unicast(), promisc=False))
    for _ in range(60):
        quanta = random.randint(0, XOFF_QUANTA)
        match random.randrange(4):
            case 0:
                await seq.add_frame(random_pause(quanta), random_lane())
            case 1:
                await seq.add_bad_fcs_frame(random_pause(quanta), random_lane())
            case _:
                await seq.add_frame(addressed_frame(BROADCAST), random_lane())
        await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    assert seq.pause > 0, "no pause frame was sent"


@cocotb.test()
async def test_pause_timer(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    seq = tb.sequence
    for rx_en in (True, False):
        tb.set_pause(rx_en, False)
        for quanta in PAUSE_QUANTA:
            tb.paused_cycles = 0
            await seq.add_frame(random_pause(quanta))
            await seq.add_idle(tb.idle_cycles)
            await tb.wait_for_driver_done()
            await ClockCycles(dut.eth_clk, quanta * pause_pkg.PAUSE_QUANTUM_WORDS)
            want = quanta * pause_pkg.PAUSE_QUANTUM_WORDS if rx_en else 0
            assert tb.paused_cycles == want, f"quanta {quanta}: paused {tb.paused_cycles} cycles, want {want}"
    tb.set_pause(True, False)
    await seq.add_frame(random_pause(XOFF_QUANTA))
    await seq.add_frame(random_pause(0))
    await seq.add_idle(tb.idle_cycles)
    await tb.wait_for_driver_done()
    assert not dut.paused_o.value, "a zero-quanta pause frame did not resume"
    await tb.finish()


@cocotb.test()
async def test_xoff_xon(dut) -> None:
    tb = await RxTopTestBase.start(dut, ready_probability=0.0)
    seq = tb.sequence
    tb.set_pause(False, True)
    for _ in range(XOFF_FRAMES):
        await seq.add_frame(random_frame(XOFF_FRAME_LEN, XOFF_FRAME_LEN), random_lane())
    await tb.set_ready(0.0)
    await ClockCycles(dut.eth_clk, PAUSE_SETTLE_CYCLES)
    assert tb.pause_reqs == [XOFF_QUANTA], f"pause requests {tb.pause_reqs} while full"
    await tb.set_ready(1.0)
    await tb.finish()
    assert tb.pause_reqs == [XOFF_QUANTA, 0], f"pause requests {tb.pause_reqs} after draining"


def tagged_frame(length: int) -> bytes:
    hdr = random.randbytes(parser_pkg.ETH_TYPE_OFF) + parser_pkg.ETHERTYPE_VLAN.to_bytes(2, "big")
    return hdr + random.randbytes(length - len(hdr))


def stripped_csums_valid(items: list[bytes]) -> int:
    stripped = 0
    for item in items:
        meta, wire = item[:RX_META_BYTES], item[RX_META_BYTES:]
        if not meta[RX_META_FLAGS_OFF] >> RX_META_VLAN_BIT & 1:
            continue
        stripped += 1
        csum = int.from_bytes(meta[RX_META_CSUM_OFF : RX_META_CSUM_OFF + 2], "big")
        assert csum % CSUM_MASK == expected_csum(wire) % CSUM_MASK, f"stripped csum {csum:#x} wrong for {wire[:32].hex()}"
    return stripped


@cocotb.test()
async def test_vlan_strip(dut) -> None:
    tb = await RxTopTestBase.start(dut)
    tb.set_vlan_strip(True)
    seq = tb.sequence
    for length in range(MIN_LEN, MIN_LEN + 80):
        await seq.add_frame(tagged_frame(length), random_lane())
        await seq.add_idle(random.randint(0, 2))
    for _ in range(150):
        await seq.add_frame(valid_frame(), random_lane())
        await seq.add_idle(random.randint(0, 2))
    await tb.finish()
    assert stripped_csums_valid(tb.monitor.items) >= 80


@cocotb.test()
async def test_vlan_strip_backpressure(dut) -> None:
    tb = await RxTopTestBase.start(dut, ready_probability=0.3)
    tb.set_vlan_strip(True)
    seq = tb.sequence
    for _ in range(80):
        if random.random() < 0.5:
            await seq.add_frame(tagged_frame(random.randint(MIN_LEN, 300)), random_lane())
        else:
            await seq.add_frame(valid_frame(), random_lane())
        await seq.add_idle(random.randint(1, 4))
    await tb.finish()
    assert stripped_csums_valid(tb.monitor.items) > 0
