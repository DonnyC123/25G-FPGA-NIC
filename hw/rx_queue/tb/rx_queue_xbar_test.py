import random

import cocotb
from cocotb.triggers import ClockCycles

from hw.rx_queue.tb.rx_queue_xbar_test_base import RxQueueXbarTb, owned_masks, route


async def random_traffic(tb: RxQueueXbarTb, ports: list[int], count: int, high: int = 300) -> None:
    for _ in range(count):
        port = random.choice(ports)
        await tb.send(port, random.randrange(256), random.randbytes(random.randint(1, high)))
    await tb.finish()


@cocotb.test()
async def test_reset_mapping(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0001, 0b0010])
    await random_traffic(tb, [0, 1], 200)


@cocotb.test()
async def test_two_two(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0011, 0b1100])
    await random_traffic(tb, [0, 1], 300)


@cocotb.test()
async def test_three_one(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0111, 0b1000])
    await random_traffic(tb, [0, 1], 300)


@cocotb.test()
async def test_all_on_one_port(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b1111, 0b0000])
    await random_traffic(tb, [0], 300)


@cocotb.test()
async def test_interleaved_channels(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0101, 0b1010])
    await random_traffic(tb, [0, 1], 300)


@cocotb.test()
async def test_overlap_lower_port_wins(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0011, 0b0110])
    await random_traffic(tb, [0, 1], 300)


@cocotb.test()
async def test_every_queue_byte(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0110, 0b1001])
    for port in (0, 1):
        for queue_byte in range(256):
            await tb.send(port, queue_byte, random.randbytes(random.randint(1, 70)))
    await tb.finish()


async def start_mid_frame(dut, masks: list[int]) -> RxQueueXbarTb:
    tb = await RxQueueXbarTb.start(dut, masks, manual_ready={1})
    dut.m_axi_1.ready.value = 1
    await tb.send(1, 1, random.randbytes(300))
    await tb.wait_transfers(1, 3)
    dut.m_axi_1.ready.value = 0
    return tb


@cocotb.test()
async def test_revoke_mid_frame(dut) -> None:
    tb = await start_mid_frame(dut, [0b0001, 0b0110])
    tb.set_masks([0b0011, 0b0100])
    for _ in range(20):
        await tb.send(0, 1, random.randbytes(random.randint(1, 200)), channel=0)
    await tb.wait_idle(0)
    assert tb.busy(1), "port 1 released channel 1 mid-frame"
    assert not tb.monitors[1].items, "channel 1 finished a frame before its last word"
    dut.m_axi_1.ready.value = 1
    await tb.wait_not_busy(1)
    for _ in range(20):
        await tb.send(0, 1, random.randbytes(random.randint(1, 200)))
        await tb.send(1, random.randrange(256), random.randbytes(random.randint(1, 200)))
    await tb.finish()


@cocotb.test()
async def test_disable_mid_frame(dut) -> None:
    tb = await start_mid_frame(dut, [0b0001, 0b0110])
    tb.set_masks([0b0001, 0b0000])
    restored = owned_masks([0b0001, 0b0110])
    for _ in range(10):
        queue_byte = random.randrange(256)
        await tb.send(1, queue_byte, random.randbytes(random.randint(1, 200)), channel=route(restored[1], queue_byte))
    await ClockCycles(dut.axi_clk, 20)
    assert tb.busy(1), "port 1 dropped its frame when disabled"
    dut.m_axi_1.ready.value = 1
    await tb.wait_not_busy(1)
    await ClockCycles(dut.axi_clk, 50)
    assert len(tb.monitors[1].items) == 1, "disabled port started a new frame"
    assert not tb.monitors[2].items, "disabled port started a new frame"
    tb.set_masks([0b0001, 0b0110])
    await tb.finish()


@cocotb.test()
async def test_backpressure_and_gaps(dut) -> None:
    tb = await RxQueueXbarTb.start(dut, [0b0011, 0b1100], ready_probability=0.4)
    for sequence in tb.sequences:
        sequence.gap_rate = 0.3
    await random_traffic(tb, [0, 1], 300, high=1600)
