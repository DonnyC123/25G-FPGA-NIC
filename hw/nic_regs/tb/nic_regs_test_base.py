from typing import Self

import cocotb
from cocotb.triggers import ClockCycles, ReadOnly, RisingEdge

from hw.common.pkg import mac_filter_pkg as filt
from hw.common.pkg import nic_regs_pkg as regs
from hw.common.pkg import pause_pkg
from hw.common.pkg import rss_pkg as pkg
from hw.tb_utils.axi4_lite import Axi4LiteMaster
from hw.tb_utils.tb_common import initialize_tb

AXI_PERIOD_PS = 4000
ETH_PERIOD_PS = 2482
WORD_BYTES = regs.NIC_REGS_DATA_W // 8
WORD_MASK = (1 << regs.NIC_REGS_DATA_W) - 1
IDX_MASK = (1 << regs.NIC_REGS_IDX_W) - 1
RESP_OKAY = 0
SETTLE_CYCLES = 64

VERSION_IDX = regs.REG_VERSION_OFF // WORD_BYTES
RESET_IDX = regs.REG_RESET_OFF // WORD_BYTES
RESET_MASK = (1 << regs.RESET_W) - 1
TX_CHAN_IDX = regs.REG_TX_CHAN_OFF // WORD_BYTES
NARROW_MASKS = {RESET_IDX: RESET_MASK, TX_CHAN_IDX: (1 << regs.NIC_TX_CHANNELS) - 1}
CTRL_IDX = regs.REG_RSS_CTRL_OFF // WORD_BYTES
KEY_IDX = regs.REG_RSS_KEY_OFF // WORD_BYTES
RETA_IDX = regs.REG_RETA_OFF // WORD_BYTES
MAC_IDX = regs.REG_MAC_OFF // WORD_BYTES
MC_HASH_IDX = regs.REG_MC_HASH_OFF // WORD_BYTES
FILTER_IDX = regs.REG_FILTER_OFF // WORD_BYTES
PAUSE_IDX = regs.REG_PAUSE_OFF // WORD_BYTES
VLAN_IDX = regs.REG_VLAN_OFF // WORD_BYTES
TUPLE_IDX = regs.REG_FLOW_TUPLE_OFF // WORD_BYTES
FLOW_IDLE_POLLS = 64


def pack_fields(widths: tuple[tuple[str, int], ...], **fields: int) -> int:
    value = 0
    for name, width in widths:
        value = (value << width) | (fields[name] & ((1 << width) - 1))
    return value


def expected_flow_cmd(words: list[int], cmd_word: int) -> int:
    addr_ports = 0
    for word in words:
        addr_ports = (addr_ports << regs.NIC_REGS_DATA_W) | word
    key = pack_fields(
        pkg.flow_key_t.WIDTHS,
        ip_v6=cmd_word >> regs.FLOW_CMD_V6_BIT,
        l4_proto=cmd_word >> regs.FLOW_CMD_PROTO_OFF,
        addr_ports=addr_ports,
    )
    entry = pack_fields(pkg.flow_entry_t.WIDTHS, key=key, chan=cmd_word >> regs.FLOW_CMD_CHAN_OFF)
    return pack_fields(
        pkg.flow_cmd_t.WIDTHS,
        flush=cmd_word >> regs.FLOW_CMD_FLUSH_BIT,
        valid=cmd_word >> regs.FLOW_CMD_VALID_BIT,
        idx=cmd_word >> regs.FLOW_CMD_IDX_OFF,
        entry=entry,
    )


def default_key_words() -> list[int]:
    return [
        (pkg.RSS_DEFAULT_KEY >> (pkg.RSS_KEY_W - regs.NIC_REGS_DATA_W * (k + 1)))
        & WORD_MASK
        for k in range(regs.RSS_KEY_WORDS)
    ]


def merge(old: int, new: int, strb: int) -> int:
    for b in range(WORD_BYTES):
        if (strb >> b) & 1:
            byte = 0xFF << (8 * b)
            old = (old & ~byte) | (new & byte)
    return old


class NicRegsModel:
    def __init__(self) -> None:
        self.regs: dict[int, int] = {
            VERSION_IDX: regs.NIC_REGS_VERSION,
            RESET_IDX: 0,
            TX_CHAN_IDX: 1,
            CTRL_IDX: 1 << regs.RSS_CTRL_CHAN_OFF,
            FILTER_IDX: 1 << regs.FILTER_PROMISC_BIT,
            PAUSE_IDX: 1 << regs.PAUSE_RX_BIT | 1 << regs.PAUSE_TX_BIT,
            VLAN_IDX: 0,
        }
        for k, word in enumerate(default_key_words()):
            self.regs[KEY_IDX + k] = word
        for k in range(regs.RETA_WORDS):
            self.regs[RETA_IDX + k] = 0
        for k in range(regs.MAC_WORDS):
            self.regs[MAC_IDX + k] = 0
        for k in range(regs.MC_HASH_WORDS):
            self.regs[MC_HASH_IDX + k] = 0
        for k in range(regs.FLOW_TUPLE_WORDS):
            self.regs[TUPLE_IDX + k] = 0

    def write(self, offset: int, data: int, strb: int) -> None:
        idx = (offset // WORD_BYTES) & IDX_MASK
        if idx in NARROW_MASKS:
            if strb & 1:
                self.regs[idx] = data & NARROW_MASKS[idx]
        elif idx in self.regs and idx != VERSION_IDX:
            self.regs[idx] = merge(self.regs[idx], data, strb)

    def read(self, offset: int) -> int:
        return self.regs.get((offset // WORD_BYTES) & IDX_MASK, 0)

    @property
    def key(self) -> int:
        value = 0
        for k in range(regs.RSS_KEY_WORDS):
            value = (value << regs.NIC_REGS_DATA_W) | self.regs[KEY_IDX + k]
        return value

    @property
    def reta(self) -> int:
        return sum(
            self.regs[RETA_IDX + k] << (regs.NIC_REGS_DATA_W * k)
            for k in range(regs.RETA_WORDS)
        )

    @property
    def udp_ports_en(self) -> int:
        return (self.regs[CTRL_IDX] >> regs.RSS_CTRL_UDP_PORTS_BIT) & 1

    @property
    def chan_mask(self) -> int:
        return (self.regs[CTRL_IDX] >> regs.RSS_CTRL_CHAN_OFF) & ((1 << regs.NIC_RX_CHANNELS) - 1)

    @property
    def tx_chan_mask(self) -> int:
        return self.regs[TX_CHAN_IDX]

    @property
    def vlan_strip(self) -> int:
        return (self.regs[VLAN_IDX] >> regs.VLAN_STRIP_BIT) & 1

    def words(self, base: int, count: int) -> int:
        return sum(self.regs[base + k] << (regs.NIC_REGS_DATA_W * k) for k in range(count))

    @property
    def filter_cfg(self) -> int:
        ctrl = self.regs[FILTER_IDX]
        return pack_fields(
            filt.mac_filter_cfg_t.WIDTHS,
            promisc=ctrl >> regs.FILTER_PROMISC_BIT,
            allmulti=ctrl >> regs.FILTER_ALLMULTI_BIT,
            mc_hash=self.words(MC_HASH_IDX, regs.MC_HASH_WORDS),
            addr=self.words(MAC_IDX, regs.MAC_WORDS),
        )

    @property
    def pause_cfg(self) -> int:
        ctrl = self.regs[PAUSE_IDX]
        return pack_fields(
            pause_pkg.pause_cfg_t.WIDTHS,
            tx_en=ctrl >> regs.PAUSE_TX_BIT,
            rx_en=ctrl >> regs.PAUSE_RX_BIT,
        )


class NicRegsTestBase:
    def __init__(self, dut) -> None:
        self.dut = dut
        self.axil = Axi4LiteMaster(dut, dut.axi_clk)
        self.model = NicRegsModel()
        self.flow_cmds: list[int] = []

    @classmethod
    async def start(cls, dut, eth_period_ps: int = ETH_PERIOD_PS) -> Self:
        tb = cls(dut)
        dut.rx_busy_i.value = 0
        await initialize_tb(dut, {"axi_clk": AXI_PERIOD_PS, "eth_clk": eth_period_ps})
        cocotb.start_soon(tb.collect_flow_cmds())
        return tb

    async def collect_flow_cmds(self) -> None:
        while True:
            await RisingEdge(self.dut.eth_clk)
            await ReadOnly()
            if self.dut.flow_cmd_valid_o.value:
                self.flow_cmds.append(int(self.dut.flow_cmd_o.value))

    async def wait_flow_idle(self, port: int) -> None:
        offset = port * regs.NIC_REGS_PORT_STRIDE + regs.REG_FLOW_CMD_OFF
        for _ in range(FLOW_IDLE_POLLS):
            busy, _ = await self.axil.read(offset)
            if not busy:
                await ClockCycles(self.dut.eth_clk, SETTLE_CYCLES)
                return
        raise AssertionError(f"port {port} flow command stuck busy")

    async def write(self, offset: int, data: int, strb: int = 0xF) -> None:
        resp = await self.axil.write(offset, data, strb)
        assert resp == RESP_OKAY, f"write {offset:#x}: bresp {resp}"
        self.model.write(offset, data, strb)

    async def check_read(self, offset: int) -> None:
        data, resp = await self.axil.read(offset)
        assert resp == RESP_OKAY, f"read {offset:#x}: rresp {resp}"
        want = self.model.read(offset)
        assert data == want, f"read {offset:#x}: got {data:#010x}, want {want:#010x}"

    async def check_all_reads(self) -> None:
        for idx in sorted(self.model.regs):
            await self.check_read(idx * WORD_BYTES)

    def outputs_match(self) -> bool:
        return (
            int(self.dut.rss_key_o.value) == self.model.key
            and int(self.dut.reta_o.value) == self.model.reta
            and int(self.dut.udp_ports_en_o.value) == self.model.udp_ports_en
            and int(self.dut.rx_chan_mask_o.value) == self.model.chan_mask
            and int(self.dut.tx_chan_mask_o.value) == self.model.tx_chan_mask
            and int(self.dut.vlan_strip_o.value) == self.model.vlan_strip
            and int(self.dut.filter_cfg_o.value) == self.model.filter_cfg
            and int(self.dut.pause_cfg_o.value) == self.model.pause_cfg
        )

    async def check_outputs(self) -> None:
        for _ in range(SETTLE_CYCLES):
            await RisingEdge(self.dut.eth_clk)
            await ReadOnly()
            if self.outputs_match():
                return
        raise AssertionError(
            f"eth outputs never matched: key {int(self.dut.rss_key_o.value):#x} "
            f"vs {self.model.key:#x}, reta {int(self.dut.reta_o.value):#x} "
            f"vs {self.model.reta:#x}, udp {int(self.dut.udp_ports_en_o.value)} "
            f"vs {self.model.udp_ports_en}, chan {int(self.dut.rx_chan_mask_o.value):#x} "
            f"vs {self.model.chan_mask:#x}, tx chan {int(self.dut.tx_chan_mask_o.value):#x} "
            f"vs {self.model.tx_chan_mask:#x}, vlan {int(self.dut.vlan_strip_o.value)} "
            f"vs {self.model.vlan_strip}, filter {int(self.dut.filter_cfg_o.value):#x} "
            f"vs {self.model.filter_cfg:#x}, pause {int(self.dut.pause_cfg_o.value):#x} "
            f"vs {self.model.pause_cfg:#x}"
        )
