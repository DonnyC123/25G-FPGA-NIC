from typing import Self

from cocotb.triggers import ClockCycles, ReadOnly, RisingEdge
from hw.common.pkg import nic_regs_pkg as regs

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


def owned_masks(masks: list[int]) -> list[int]:
    claimed = 0
    owned = []
    for mask in masks:
        owned.append(mask & ~claimed)
        claimed |= mask
    return owned


def owner(owned: list[int], channel: int) -> int:
    for port, mask in enumerate(owned):
        if mask >> channel & 1:
            return port
    raise ValueError(f"channel {channel} has no port")


class TxQueueXbarTb:
    def __init__(self, dut, masks: list[int], ready_probability: float, manual_ready: set[int]) -> None:
        self.dut = dut
        self.owned = owned_masks(masks)
        self.drivers = [
            AxiStreamDriver(dut, axi=getattr(dut, f"s_axi_{c}"), clk=dut.axi_clk)
            for c in range(regs.NIC_TX_CHANNELS)
        ]
        self.sequences = [AxiStreamSequence(driver) for driver in self.drivers]
        self.monitors = [
            AxiStreamMonitor(dut, axi=getattr(dut, f"m_axi_{p}"), clk=dut.axi_clk)
            for p in range(regs.NIC_PORTS)
        ]
        self.ready_drivers = [
            AxiStreamReadyDriver(monitor.axi.ready, dut.axi_clk, ready_probability)
            for p, monitor in enumerate(self.monitors)
            if p not in manual_ready
        ]
        self.expected = [[[] for _ in range(regs.NIC_TX_CHANNELS)] for _ in range(regs.NIC_PORTS)]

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

    async def send(self, channel: int, payload: bytes, port: int | None = None) -> None:
        frame = bytes([channel]) + payload
        if port is None:
            port = owner(self.owned, channel)
        self.expected[port][channel].append(frame)
        await self.sequences[channel].add_frame(frame)

    def busy(self, port: int) -> bool:
        return bool(int(self.dut.busy_o.value) >> port & 1)

    def channels(self, port: int) -> list[int]:
        return [frame[0] for frame in self.monitors[port].items]

    async def wait_transfers(self, port: int, count: int) -> None:
        axi = self.monitors[port].axi
        seen = 0
        for _ in range(DRAIN_CYCLES):
            await RisingEdge(self.dut.axi_clk)
            await ReadOnly()
            seen += int(axi.valid.value and axi.ready.value)
            if seen >= count:
                await RisingEdge(self.dut.axi_clk)
                return
        raise AssertionError(f"port {port} saw {seen} of {count} transfers")

    async def wait_idle(self, channel: int) -> None:
        for _ in range(DRAIN_CYCLES):
            if not self.drivers[channel].busy():
                return
            await RisingEdge(self.dut.axi_clk)
        raise AssertionError(f"channel {channel} input stalled for {DRAIN_CYCLES} cycles")

    def received(self) -> int:
        return sum(len(monitor.items) for monitor in self.monitors)

    async def finish(self) -> None:
        for c in range(regs.NIC_TX_CHANNELS):
            await self.wait_idle(c)
        total = sum(len(frames) for port in self.expected for frames in port)
        for _ in range(DRAIN_CYCLES):
            if self.received() >= total:
                break
            await RisingEdge(self.dut.axi_clk)
        await ClockCycles(self.dut.axi_clk, SETTLE_CYCLES)
        for p in range(regs.NIC_PORTS):
            got = [[] for _ in range(regs.NIC_TX_CHANNELS)]
            for frame in self.monitors[p].items:
                assert frame[0] < regs.NIC_TX_CHANNELS, f"port {p} frame from unknown channel {frame[0]}"
                got[frame[0]].append(frame)
            for c in range(regs.NIC_TX_CHANNELS):
                check_stream(self.expected[p][c], got[c], bytes.hex)
