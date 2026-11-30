from typing import Self

from cocotb.triggers import ClockCycles, ReadOnly, RisingEdge
from hw.common.pkg import nic_regs_pkg as regs
from hw.common.pkg import rx_meta_pkg as meta_pkg

from hw.tb_utils.axi_stream import (
    AxiStreamDriver,
    AxiStreamMonitor,
    AxiStreamReadyDriver,
    AxiStreamSequence,
)
from hw.tb_utils.generic_scoreboard import check_stream
from hw.tb_utils.tb_common import initialize_tb

CLK_PERIODS_PS = {"axi_clk": 4000}
DRAIN_CYCLES = 20_000
SETTLE_CYCLES = 16
CHAN_BITS = (regs.NIC_RX_CHANNELS - 1).bit_length()


def owned_masks(masks: list[int]) -> list[int]:
    claimed = 0
    owned = []
    for mask in masks:
        owned.append(mask & ~claimed)
        claimed |= mask
    return owned


def route(owned: int, queue_byte: int) -> int:
    queue = queue_byte & ((1 << CHAN_BITS) - 1)
    if owned >> queue & 1:
        return queue
    return (owned & -owned).bit_length() - 1


def rx_frame(queue_byte: int, payload: bytes) -> bytes:
    meta = bytearray(meta_pkg.RX_META_BYTES)
    meta[meta_pkg.RX_META_QUEUE_OFF] = queue_byte
    return bytes(meta) + payload


class RxQueueXbarTb:
    def __init__(self, dut, masks: list[int], ready_probability: float, manual_ready: set[int]) -> None:
        self.dut = dut
        self.owned = owned_masks(masks)
        self.drivers = [
            AxiStreamDriver(dut, axi=getattr(dut, f"s_axi_{p}"), clk=dut.axi_clk)
            for p in range(regs.NIC_PORTS)
        ]
        self.sequences = [AxiStreamSequence(driver) for driver in self.drivers]
        self.monitors = [
            AxiStreamMonitor(dut, axi=getattr(dut, f"m_axi_{c}"), clk=dut.axi_clk)
            for c in range(regs.NIC_RX_CHANNELS)
        ]
        self.ready_drivers = [
            AxiStreamReadyDriver(monitor.axi.ready, dut.axi_clk, ready_probability)
            for c, monitor in enumerate(self.monitors)
            if c not in manual_ready
        ]
        self.expected: list[list[bytes]] = [[] for _ in range(regs.NIC_RX_CHANNELS)]

    @classmethod
    async def start(
        cls, dut, masks: list[int], ready_probability: float = 1.0, manual_ready: set[int] = frozenset()
    ) -> Self:
        dut.chan_mask_0_i.value = masks[0]
        dut.chan_mask_1_i.value = masks[1]
        await initialize_tb(dut, CLK_PERIODS_PS)
        return cls(dut, masks, ready_probability, set(manual_ready))

    def set_masks(self, masks: list[int]) -> None:
        self.dut.chan_mask_0_i.value = masks[0]
        self.dut.chan_mask_1_i.value = masks[1]
        self.owned = owned_masks(masks)

    async def wait_transfers(self, channel: int, count: int) -> None:
        axi = self.monitors[channel].axi
        seen = 0
        for _ in range(DRAIN_CYCLES):
            await RisingEdge(self.dut.axi_clk)
            await ReadOnly()
            seen += int(axi.valid.value and axi.ready.value)
            if seen >= count:
                await RisingEdge(self.dut.axi_clk)
                return
        raise AssertionError(f"channel {channel} saw {seen} of {count} transfers")

    def busy(self, port: int) -> bool:
        return bool(int(self.dut.busy_o.value) >> port & 1)

    async def wait_not_busy(self, port: int) -> None:
        for _ in range(DRAIN_CYCLES):
            await RisingEdge(self.dut.axi_clk)
            await ReadOnly()
            if not self.busy(port):
                await RisingEdge(self.dut.axi_clk)
                return
        raise AssertionError(f"port {port} busy for {DRAIN_CYCLES} cycles")

    async def wait_idle(self, port: int) -> None:
        for _ in range(DRAIN_CYCLES):
            if not self.drivers[port].busy():
                return
            await RisingEdge(self.dut.axi_clk)
        raise AssertionError(f"port {port} input stalled for {DRAIN_CYCLES} cycles")

    async def send(self, port: int, queue_byte: int, payload: bytes, channel: int | None = None) -> None:
        frame = rx_frame(queue_byte, payload)
        if channel is None:
            channel = route(self.owned[port], queue_byte)
        self.expected[channel].append(frame)
        await self.sequences[port].add_frame(frame)

    def received(self) -> int:
        return sum(len(monitor.items) for monitor in self.monitors)

    async def finish(self) -> None:
        for p in range(regs.NIC_PORTS):
            await self.wait_idle(p)
        total = sum(len(frames) for frames in self.expected)
        for _ in range(DRAIN_CYCLES):
            if self.received() >= total:
                break
            await RisingEdge(self.dut.axi_clk)
        await ClockCycles(self.dut.axi_clk, SETTLE_CYCLES)
        for c in range(regs.NIC_RX_CHANNELS):
            check_stream(self.expected[c], self.monitors[c].items, bytes.hex)
