from typing import Self

from cocotb.triggers import ClockCycles, RisingEdge

from hw.tb_utils.axi_stream import (
    AxiStreamDriver,
    AxiStreamMonitor,
    AxiStreamReadyDriver,
    AxiStreamSequence,
    AxiStreamItem,
)
from hw.tb_utils.generic_test_base import GenericTestBase
from hw.tb_utils.tb_common import initialize_tb
from hw.tx_csum.tb.tx_offload_model import TxMeta
from hw.tx_tso.tb.tso_model import TsoMeta, TsoModel, super_frame, tso_meta

CLK_PERIODS_PS = {"axi_clk": 4000}
DRAIN_CYCLES = 20_000


class TxTsoTestBase(
    GenericTestBase[AxiStreamDriver, AxiStreamSequence, AxiStreamMonitor, TsoModel]
):
    def __init__(self, dut, ready_probability: float) -> None:
        super().__init__(
            dut,
            driver=AxiStreamDriver,
            sequence_item=AxiStreamItem,
            sequence=AxiStreamSequence,
            monitor=AxiStreamMonitor,
            model=TsoModel,
        )
        self.ready_driver = AxiStreamReadyDriver(dut.m_axi.ready, dut.axi_clk, ready_probability)

    @classmethod
    async def start(cls, dut, ready_probability: float = 1.0) -> Self:
        await initialize_tb(dut, CLK_PERIODS_PS)
        return cls(dut, ready_probability)

    async def send_plain(self, frame: bytes) -> None:
        await self.sequence.add_frame(TxMeta(frame_len=len(frame)).pack() + frame)

    async def send_tso(self, payload_len: int, mss: int, **kwargs) -> TsoMeta:
        frame, l3_pos = super_frame(payload_len, **kwargs)
        meta = tso_meta(frame, l3_pos, mss)
        await self.sequence.add_frame(meta.pack() + frame)
        return meta

    async def wait_for_driver_done(self) -> None:
        await super().wait_for_driver_done()
        for _ in range(DRAIN_CYCLES):
            if len(self.monitor.items) >= len(self.model.items):
                break
            await RisingEdge(self.dut.axi_clk)
        await ClockCycles(self.dut.axi_clk, self.settle_cycles)

    def check(self) -> None:
        self.scoreboard.check(bytes.hex)
