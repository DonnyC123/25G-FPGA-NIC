import random

import cocotb
from cocotb.triggers import ClockCycles

from hw.common.pkg import nic_regs_pkg as regs
from hw.tb_utils.axi_stream import AXI_WORD_BYTES
from hw.tx_queue.tb.tx_queue_xbar_test_base import TxQueueXbarTb

ROUNDS = 6
RESET_SINK_WORDS = 40


async def random_traffic(tb: TxQueueXbarTb, channels: list[int], count: int, high: int = 300) -> None:
    for _ in range(count):
        await tb.send(random.choice(channels), random.randbytes(random.randint(1, high)))
    await tb.finish()


@cocotb.test()
async def test_reset_mapping(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0001, 0b0010])
    await random_traffic(tb, [0, 1], 200)


@cocotb.test()
async def test_two_two(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0011, 0b1100])
    await random_traffic(tb, [0, 1, 2, 3], 300)


@cocotb.test()
async def test_three_one(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0111, 0b1000])
    await random_traffic(tb, [0, 1, 2, 3], 300)


@cocotb.test()
async def test_all_on_one_port(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b1111, 0b0000])
    await random_traffic(tb, [0, 1, 2, 3], 300)


@cocotb.test()
async def test_interleaved_channels(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0101, 0b1010])
    await random_traffic(tb, [0, 1, 2, 3], 300)


@cocotb.test()
async def test_overlap_lower_port_wins(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0011, 0b0110])
    await random_traffic(tb, [0, 1, 2], 300)


@cocotb.test()
async def test_round_robin(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b1111, 0b0000], manual_ready={0})
    dut.m_axi_0.ready.value = 0
    for _ in range(ROUNDS):
        for c in range(regs.NIC_TX_CHANNELS):
            await tb.send(c, random.randbytes(random.randint(1, 100)))
    await ClockCycles(dut.axi_clk, 10)
    dut.m_axi_0.ready.value = 1
    await tb.finish()
    chans = tb.channels(0)
    want = [(chans[0] + i) % regs.NIC_TX_CHANNELS for i in range(len(chans))]
    assert chans == want, f"grant order {chans}, want {want}"


@cocotb.test()
async def test_revoke_mid_frame(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0011, 0b1100], manual_ready={0})
    dut.m_axi_0.ready.value = 1
    await tb.send(1, random.randbytes(300))
    await tb.wait_transfers(0, 3)
    dut.m_axi_0.ready.value = 0
    tb.set_masks([0b0001, 0b1110])
    for _ in range(10):
        await tb.send(1, random.randbytes(random.randint(1, 200)))
        await tb.send(2, random.randbytes(random.randint(1, 200)))
    await ClockCycles(dut.axi_clk, 50)
    assert tb.busy(0), "port 0 released channel 1 mid-frame"
    assert 1 not in tb.channels(1), "port 1 took channel 1 before its frame on port 0 ended"
    dut.m_axi_0.ready.value = 1
    await tb.finish()


@cocotb.test()
async def test_reset_sinks_input(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0011, 0b1100])
    dut.axi_rst.value = 1
    for c in range(regs.NIC_TX_CHANNELS):
        for i in range(RESET_SINK_WORDS):
            last = i % 7 == 6 or i == RESET_SINK_WORDS - 1
            await tb.sequences[c].add_word(random.randbytes(AXI_WORD_BYTES), last=last)
    for c in range(regs.NIC_TX_CHANNELS):
        await tb.wait_idle(c)
    await ClockCycles(dut.axi_clk, 4)
    assert tb.received() == 0, "frames came out while in reset"
    dut.axi_rst.value = 0
    await random_traffic(tb, [0, 1, 2, 3], 100)


@cocotb.test()
async def test_backpressure_and_gaps(dut) -> None:
    tb = await TxQueueXbarTb.start(dut, [0b0011, 0b1100], ready_probability=0.4)
    for sequence in tb.sequences:
        sequence.gap_rate = 0.3
    await random_traffic(tb, [0, 1, 2, 3], 300, high=1600)
