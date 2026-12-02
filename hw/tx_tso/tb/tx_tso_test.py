import random

import cocotb

from hw.tx_tso.tb.tso_model import SACK_OPTS, TS_OPTS, expected_wire_frames, super_frame, tso_meta, valid_segment
from hw.tx_tso.tb.tx_tso_test_base import TxTsoTestBase

MSS = 1448


@cocotb.test()
async def test_passthrough(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    for length in (0, 1, 31, 32, 33, 60, 64, 1514, 9018):
        await tb.send_plain(random.randbytes(length))
    await tb.finish()


@cocotb.test()
async def test_two_segments(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    await tb.send_tso(MSS + 100, MSS, options=TS_OPTS)
    await tb.finish()


@cocotb.test()
async def test_full_super_frame(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    await tb.send_tso(45 * MSS, MSS, options=TS_OPTS)
    await tb.send_tso(65535 - 66, MSS, options=TS_OPTS)
    await tb.finish()


@cocotb.test()
async def test_header_lengths(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    for vlan in (False, True):
        for options in ([], TS_OPTS, SACK_OPTS):
            await tb.send_tso(3 * MSS + 17, MSS, vlan=vlan, options=options)
    await tb.finish()


@cocotb.test()
async def test_ipv6(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    for vlan in (False, True):
        for ext in (False, True):
            for options in ([], TS_OPTS, SACK_OPTS):
                await tb.send_tso(3 * MSS + 17, MSS, vlan=vlan, options=options, ipv6=True, ext=ext)
    await tb.send_tso(65535 - 86, MSS, options=TS_OPTS, ipv6=True)
    await tb.finish()


@cocotb.test()
async def test_mss_and_tails(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    for mss in (64, 65, 100, 536, 1000, 1447, 1460, 8948):
        for tail in (0, 1, 5, 31, 32, 33, mss - 1):
            await tb.send_tso(3 * mss + tail, mss, options=TS_OPTS)
    await tb.finish()


@cocotb.test()
async def test_flags(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    for flags in ("A", "PA", "FPA", "CPA", "FCPA"):
        await tb.send_tso(4 * MSS + 3, MSS, options=TS_OPTS, flags=flags)
    await tb.finish()


@cocotb.test()
async def test_wraps(dut) -> None:
    tb = await TxTsoTestBase.start(dut)
    await tb.send_tso(5 * MSS, MSS, options=TS_OPTS, seq=0xFFFFF000, ip_id=0xFFFE)
    await tb.finish()


@cocotb.test()
async def test_mixed_backpressure(dut) -> None:
    tb = await TxTsoTestBase.start(dut, ready_probability=0.5)
    tb.sequence.gap_rate = 0.2
    for _ in range(40):
        if random.random() < 0.5:
            await tb.send_plain(random.randbytes(random.randint(1, 1600)))
        else:
            mss = random.choice((536, 1448, 1460, random.randint(64, 2000)))
            options = random.choice(([], TS_OPTS, SACK_OPTS))
            await tb.send_tso(
                random.randint(mss + 1, 12 * mss),
                mss,
                vlan=random.random() < 0.3,
                options=options,
                ipv6=random.random() < 0.4,
                ext=random.random() < 0.3,
            )
    await tb.finish()


@cocotb.test()
async def test_model_segments_are_valid(dut) -> None:
    for vlan in (False, True):
        for ipv6, ext in ((False, False), (True, False), (True, True)):
            for options in ([], TS_OPTS, SACK_OPTS):
                frame, l3_pos = super_frame(7 * MSS + 9, vlan=vlan, options=options, ipv6=ipv6, ext=ext)
                for seg in expected_wire_frames(frame, tso_meta(frame, l3_pos, MSS)):
                    assert valid_segment(seg, l3_pos)
