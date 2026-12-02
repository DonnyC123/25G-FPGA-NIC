import random
from collections.abc import Callable
from typing import NoReturn, Self

import cocotb
from cocotb.triggers import ReadOnly, RisingEdge

from hw.common.pkg import pcs_pkg, rss_pkg
from hw.rx_rss.tb.rss_model import DEFAULT_KEY, pack_reta
from hw.rx_top.tb.rx_top_model import MacFilter, expected_delivery, normalize
from hw.tb_utils.axi_stream import AxiStreamMonitor, AxiStreamReadyDriver
from hw.tb_utils.generic_model import GenericModel
from hw.tb_utils.generic_scoreboard import Expected, check_lossy_stream
from hw.tb_utils.generic_test_base import GenericTestBase
from hw.tb_utils.net.packets import add_fcs
from hw.tb_utils.net.pause import is_pause, pause_cfg
from hw.tb_utils.net.pcs_blocks import encode
from hw.tb_utils.net.pcs_raw import PcsRawDriver, PcsRawItem, PcsRawSequence
from hw.tb_utils.tb_common import initialize_tb, reset_dut

CLK_PERIODS_PS = {"eth_clk": 2482, "axi_clk": 4000}
LOCK_CYCLES = 64
DRAIN_QUIET_CYCLES = 64
COUNTERS = (
    "overflow_drops_o",
    "crc_drops_o",
    "pcs_drops_o",
    "undersize_drops_o",
    "filter_drops_o",
    "pause_rx_o",
    "pause_tx_o",
)
DEFAULT_RETA = [i % rss_pkg.RSS_MAX_QUEUES for i in range(rss_pkg.RETA_SIZE)]


def undersize(frame: bytes) -> bool:
    return len(frame) + pcs_pkg.ETH_FCS_BYTES < pcs_pkg.ETH_MIN_FRAME_BYTES


class RxTopDriver(PcsRawDriver):
    def __init__(self, dut, seq_item_type=None) -> None:
        super().__init__(dut, clk=dut.eth_clk)


class RxTopSequence(PcsRawSequence):
    def __init__(self, driver) -> None:
        super().__init__(driver)
        self.short_good = 0
        self.short_bad = 0
        self.filtered = 0
        self.pause = 0
        self.mac_filter = MacFilter()

    async def add_frame(self, frame: bytes, sof_lane: int = 0) -> None:
        if undersize(frame):
            self.short_good += 1
        elif is_pause(frame):
            self.pause += 1
        elif not self.mac_filter.accepts(frame):
            self.filtered += 1
        else:
            await super().add_frame(frame, sof_lane)
            return
        await self.add_blocks(encode(add_fcs(frame), sof_lane))

    async def add_bad_fcs_frame(self, frame: bytes, sof_lane: int = 0) -> None:
        self.short_bad += undersize(frame)
        await super().add_bad_fcs_frame(frame, sof_lane)


class RxTopTestBase(
    GenericTestBase[RxTopDriver, RxTopSequence, AxiStreamMonitor, GenericModel]
):
    idle_cycles = 8
    settle_cycles = 64

    def __init__(self, dut, ready_probability: float) -> None:
        super().__init__(
            dut,
            driver=RxTopDriver,
            sequence_item=PcsRawItem,
            sequence=RxTopSequence,
            monitor=AxiStreamMonitor,
        )
        self.ready_driver = AxiStreamReadyDriver(
            dut.m_axi.ready, dut.axi_clk, ready_probability
        )
        self.lossless = ready_probability == 1.0
        self.exact_drops = True
        self.key = DEFAULT_KEY
        self.udp_ports_en = False
        self.reta = list(DEFAULT_RETA)
        self.configure(self.key, self.udp_ports_en)
        self.set_reta(self.reta)
        self.dut.filter_cfg_i.value = MacFilter().packed()
        self.dut.pause_cfg_i.value = 0
        self.dut.pause_ready_i.value = 1
        self.vlan_strip = False
        self.dut.vlan_strip_i.value = 0
        self.pause_reqs: list[int] = []
        self.paused_cycles = 0
        self.locked_cycles = 0
        self.base_drops = self.drops()
        cocotb.start_soon(self._track_lock())
        cocotb.start_soon(self._track_pause())

    @classmethod
    async def start(
        cls,
        dut,
        ready_probability: float = 1.0,
        key: bytes = DEFAULT_KEY,
        udp_ports_en: bool = False,
        reta: list[int] | None = None,
    ) -> Self:
        await initialize_tb(dut, CLK_PERIODS_PS)
        tb = cls(dut, ready_probability)
        tb.configure(key, udp_ports_en)
        tb.set_reta(DEFAULT_RETA if reta is None else reta)
        await tb.sequence.add_garbage(random.randrange(pcs_pkg.PCS_BLOCK_W))
        await tb.lock()
        await tb.wait_for_driver_done()
        tb.base_drops = tb.drops()
        return tb

    async def wait_for_driver_done(self) -> None:
        await super().wait_for_driver_done()
        quiet = 0
        while quiet < DRAIN_QUIET_CYCLES:
            await RisingEdge(self.dut.axi_clk)
            await ReadOnly()
            quiet = 0 if self.dut.m_axi.valid.value else quiet + 1
        await RisingEdge(self.dut.axi_clk)

    def configure(self, key: bytes, udp_ports_en: bool) -> None:
        self.key = key
        self.udp_ports_en = udp_ports_en
        self.dut.rss_key_i.value = int.from_bytes(key, "big")
        self.dut.udp_ports_en_i.value = int(udp_ports_en)

    def set_reta(self, reta: list[int]) -> None:
        self.reta = list(reta)
        self.dut.reta_i.value = pack_reta(reta)

    async def set_filter(self, mac_filter: MacFilter) -> None:
        await self.wait_for_driver_done()
        self.sequence.mac_filter = mac_filter
        self.dut.filter_cfg_i.value = mac_filter.packed()

    def set_pause(self, rx_en: bool, tx_en: bool) -> None:
        self.dut.pause_cfg_i.value = pause_cfg(rx_en, tx_en)

    def set_vlan_strip(self, en: bool) -> None:
        self.vlan_strip = en
        self.dut.vlan_strip_i.value = int(en)

    def drops(self) -> dict[str, int]:
        return {name: int(getattr(self.dut, name).value) for name in COUNTERS}

    async def _track_lock(self) -> NoReturn:
        while True:
            await RisingEdge(self.dut.eth_clk)
            await ReadOnly()
            if self.dut.locked_o.value != 1:
                self.locked_cycles = 0
            elif self.dut.raw_valid_i.value == 1:
                self.locked_cycles += 1

    async def _track_pause(self) -> NoReturn:
        while True:
            await RisingEdge(self.dut.eth_clk)
            await ReadOnly()
            self.paused_cycles += int(self.dut.paused_o.value)
            if self.dut.pause_valid_o.value and self.dut.pause_ready_i.value:
                self.pause_reqs.append(int(self.dut.pause_quanta_o.value))

    async def _idle_while(self, condition: Callable[[], bool]) -> None:
        while condition():
            await self.sequence.add_idle(4)
            while self.driver.seq_item_queue.qsize() > 4:
                await RisingEdge(self.dut.eth_clk)

    async def lock(self) -> None:
        self.sequence.required = False
        await self._idle_while(lambda: self.locked_cycles < LOCK_CYCLES)
        self.sequence.required = self.lossless

    async def relock(self) -> None:
        self.exact_drops = False
        self.sequence.required = False
        await self._idle_while(lambda: self.locked_cycles > 0)
        await self.lock()

    async def reset(self) -> None:
        self.exact_drops = False
        await self.wait_for_driver_done()
        await reset_dut(self.dut)
        await self.lock()

    async def set_ready(self, probability: float) -> None:
        while self.driver.busy():
            await RisingEdge(self.dut.eth_clk)
        self.ready_driver.probability = probability
        self.lossless = probability == 1.0
        self.sequence.required = self.lossless

    def check(self) -> None:
        sent = [
            Expected(
                expected_delivery(e.data, self.key, self.udp_ports_en, self.reta, self.vlan_strip),
                e.required,
            )
            for e in self.model.items
        ]
        got = [normalize(item) for item in self.monitor.items]
        dropped = check_lossy_stream(sent, got, bytes.hex)
        now = self.drops()
        overflow, crc, pcs, short, filtered, pause_rx, pause_tx = (
            now[name] - self.base_drops[name] for name in COUNTERS
        )
        cocotb.log.info(
            "delivered %d of %d frames; drops: overflow %d, crc %d, pcs %d, undersize %d, "
            "filter %d; pause rx %d, tx %d",
            len(got),
            len(sent),
            overflow,
            crc,
            pcs,
            short,
            filtered,
            pause_rx,
            pause_tx,
        )
        if pause_tx != len(self.pause_reqs):
            raise AssertionError(f"{len(self.pause_reqs)} pause requests but pause_tx {pause_tx}")
        if not self.exact_drops:
            return
        seq = self.sequence
        if pause_rx != seq.pause:
            raise AssertionError(f"sent {seq.pause} pause frames but pause_rx {pause_rx}")
        if overflow != dropped:
            raise AssertionError(f"{dropped} frames lost but {overflow} overflow drops")
        bad = seq.bad_fcs + seq.corrupted + seq.short_good + seq.filtered
        if (
            crc + pcs + short + filtered != bad
            or crc < seq.bad_fcs - seq.short_bad
            or short < seq.short_good + seq.short_bad
            or filtered < seq.filtered
        ):
            raise AssertionError(
                f"sent {seq.bad_fcs} bad-FCS ({seq.short_bad} undersize), "
                f"{seq.corrupted} corrupted, {seq.short_good} undersize and "
                f"{seq.filtered} filtered frames, counted {crc} crc, {pcs} pcs, "
                f"{short} undersize and {filtered} filter drops"
            )
