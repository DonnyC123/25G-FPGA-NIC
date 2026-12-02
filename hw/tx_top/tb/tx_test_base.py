from dataclasses import replace
from typing import Self

from cocotb.triggers import ClockCycles, RisingEdge
from hw.common.pkg.tx_meta_pkg import TX_META_BYTES

from hw.tb_utils.axi_stream import (
    AXI_WORD_BYTES,
    AxiStreamDriver,
    AxiStreamItem,
    AxiStreamSequence,
)
from hw.tb_utils.generic_test_base import GenericTestBase
from hw.tb_utils.net.pause import pause_frame, pause_req
from hw.tb_utils.net.pcs_raw import PcsRawMonitor
from hw.tb_utils.net.tx_frame_model import TxFrameModel
from hw.tb_utils.random_utils import random_frame
from hw.tb_utils.tb_common import initialize_tb, reset_dut
from hw.tx_csum.tb.tx_offload_model import TxMeta, expected_offload, insert_vlan
from hw.tx_tso.tb.tso_model import TsoMeta, expected_wire_frames, super_frame, tso_meta

CLK_PERIODS_PS = {"axi_clk": 4000, "eth_clk": 3102}
DRAIN_CYCLES = 20_000


class TxTopModel(TxFrameModel):
    def process(self, data: bytes) -> None:
        frame = data[TX_META_BYTES:]
        meta = TxMeta.unpack(data)
        tso = TsoMeta.unpack(data)
        if tso is not None:
            self.items.extend(insert_vlan(seg, meta) for seg in expected_wire_frames(frame, tso))
        elif frame:
            self.items.append(insert_vlan(expected_offload(frame, meta), meta))


class TxTopMonitor(PcsRawMonitor):
    def __init__(self, dut, output_transaction=None) -> None:
        super().__init__(dut, output_transaction, clk=dut.eth_clk, rst=dut.eth_rst)


class TxTestBase(
    GenericTestBase[AxiStreamDriver, AxiStreamSequence, TxTopMonitor, TxTopModel]
):
    def __init__(self, dut) -> None:
        super().__init__(
            dut,
            driver=AxiStreamDriver,
            sequence_item=AxiStreamItem,
            sequence=AxiStreamSequence,
            monitor=TxTopMonitor,
            model=TxTopModel,
        )
        self.max_frame = (int(dut.FIFO_DEPTH.value) - 1) * AXI_WORD_BYTES - 1
        dut.paused_i.value = 0
        dut.pause_valid_i.value = 0
        dut.pause_req_i.value = 0

    @classmethod
    async def start(cls, dut, periods_ps: dict[str, int] | None = None) -> Self:
        await initialize_tb(dut, periods_ps or CLK_PERIODS_PS)
        return cls(dut)

    async def send(self, frame: bytes, meta: TxMeta | None = None) -> None:
        await self.sequence.add_frame((meta or TxMeta(frame_len=len(frame))).pack() + frame)

    async def send_tso(self, payload_len: int, mss: int, tci: int | None = None, **kwargs) -> None:
        frame, l3_pos = super_frame(payload_len, **kwargs)
        meta = tso_meta(frame, l3_pos, mss)
        if tci is not None:
            meta = replace(meta, tx=replace(meta.tx, vlan=True, vlan_tci=tci))
        await self.sequence.add_frame(meta.pack() + frame)

    async def request_pause(self, src: bytes, quanta: int) -> None:
        await RisingEdge(self.dut.eth_clk)
        self.dut.pause_req_i.value = pause_req(src, quanta)
        self.dut.pause_valid_i.value = 1
        await RisingEdge(self.dut.eth_clk)
        self.dut.pause_valid_i.value = 0
        self.model.items.append(pause_frame(src, quanta))

    def random_frame(self, high: int) -> bytes:
        return random_frame(1, min(high, self.max_frame))

    async def reset(self) -> None:
        await reset_dut(self.dut)

    async def wait_for_driver_done(self) -> None:
        while self.driver.busy():
            await RisingEdge(self.dut.axi_clk)
        for _ in range(DRAIN_CYCLES):
            if self.monitor.terms >= len(self.model.items):
                break
            await RisingEdge(self.dut.eth_clk)
        await ClockCycles(self.dut.eth_clk, self.settle_cycles)

    def check(self) -> None:
        if self.monitor.bubbles:
            raise AssertionError(f"raw_valid_o dropped for {self.monitor.bubbles} cycles")
        self.model.check(self.monitor.blocks)
