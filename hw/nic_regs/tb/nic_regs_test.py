import random

import cocotb

from hw.common.pkg import nic_regs_pkg as regs
from hw.nic_regs.tb.nic_regs_test_base import RESET_MASK, WORD_BYTES, NicRegsTestBase, expected_flow_cmd

KEY_OFFSETS = [regs.REG_RSS_KEY_OFF + WORD_BYTES * k for k in range(regs.RSS_KEY_WORDS)]
RETA_OFFSETS = [regs.REG_RETA_OFF + WORD_BYTES * k for k in range(regs.RETA_WORDS)]
FILTER_OFFSETS = (
    [regs.REG_MAC_OFF + WORD_BYTES * k for k in range(regs.MAC_WORDS)]
    + [regs.REG_MC_HASH_OFF + WORD_BYTES * k for k in range(regs.MC_HASH_WORDS)]
    + [regs.REG_FILTER_OFF, regs.REG_PAUSE_OFF, regs.REG_VLAN_OFF]
)
UNMAPPED_OFFSETS = [0x068, 0x070, 0x100, 0xFFC]
SLOW_ETH_PERIOD_PS = 20000


async def write_everything(tb: NicRegsTestBase) -> None:
    for offset in KEY_OFFSETS + RETA_OFFSETS + FILTER_OFFSETS + [regs.REG_TX_CHAN_OFF]:
        await tb.write(offset, random.getrandbits(32))
    await tb.write(regs.REG_RSS_CTRL_OFF, 1 << regs.RSS_CTRL_UDP_PORTS_BIT)


@cocotb.test()
async def test_reset_values(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    await tb.check_all_reads()
    for offset in UNMAPPED_OFFSETS:
        await tb.check_read(offset)
    await tb.check_outputs()


@cocotb.test()
async def test_key_table_and_ctrl(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    await write_everything(tb)
    await tb.check_all_reads()
    await tb.check_outputs()


@cocotb.test()
async def test_partial_strobes(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    for _ in range(40):
        offset = random.choice(
            KEY_OFFSETS + RETA_OFFSETS + FILTER_OFFSETS + [regs.REG_RSS_CTRL_OFF, regs.REG_TX_CHAN_OFF]
        )
        await tb.write(offset, random.getrandbits(32), random.getrandbits(4))
    await tb.check_all_reads()
    await tb.check_outputs()


@cocotb.test()
async def test_read_only_and_unmapped(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    await tb.write(regs.REG_VERSION_OFF, 0xDEADBEEF)
    for offset in UNMAPPED_OFFSETS:
        await tb.write(offset, random.getrandbits(32))
    await tb.check_all_reads()
    for offset in UNMAPPED_OFFSETS:
        await tb.check_read(offset)
    await tb.check_outputs()


@cocotb.test()
async def test_slow_eth_clock(dut) -> None:
    tb = await NicRegsTestBase.start(dut, eth_period_ps=SLOW_ETH_PERIOD_PS)
    for _ in range(3):
        await write_everything(tb)
    await tb.check_all_reads()
    await tb.check_outputs()


@cocotb.test()
async def test_rx_busy(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    for busy in range(1 << regs.NIC_PORTS):
        dut.rx_busy_i.value = busy
        for p in range(regs.NIC_PORTS):
            data, _ = await tb.axil.read(p * regs.NIC_REGS_PORT_STRIDE + regs.REG_RX_BUSY_OFF)
            assert data == busy >> p & 1, f"port {p} busy {data}, want {busy >> p & 1}"


@cocotb.test()
async def test_datapath_reset(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    assert int(dut.tx_rst_o.value) == 0 and int(dut.rx_rst_o.value) == 0
    for _ in range(20):
        values = [random.getrandbits(32) for _ in range(regs.NIC_PORTS)]
        strbs = [random.getrandbits(4) for _ in range(regs.NIC_PORTS)]
        want = []
        for p in range(regs.NIC_PORTS):
            offset = p * regs.NIC_REGS_PORT_STRIDE + regs.REG_RESET_OFF
            old, _ = await tb.axil.read(offset)
            await tb.axil.write(offset, values[p], strbs[p])
            want.append(values[p] & RESET_MASK if strbs[p] & 1 else old)
        for p in range(regs.NIC_PORTS):
            data, _ = await tb.axil.read(p * regs.NIC_REGS_PORT_STRIDE + regs.REG_RESET_OFF)
            assert data == want[p], f"port {p} reset {data:#x}, want {want[p]:#x}"
            tx_rst = int(dut.tx_rst_o.value) >> p & 1
            rx_rst = int(dut.rx_rst_o.value) >> p & 1
            assert tx_rst == want[p] >> regs.RESET_TX_BIT & 1, f"port {p} tx_rst {tx_rst}"
            assert rx_rst == want[p] >> regs.RESET_RX_BIT & 1, f"port {p} rx_rst {rx_rst}"
    await tb.check_outputs()


@cocotb.test()
async def test_flow_cmd(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    expected = []
    for _ in range(20):
        words = [random.getrandbits(32) for _ in range(regs.FLOW_TUPLE_WORDS)]
        for k, word in enumerate(words):
            await tb.write(regs.REG_FLOW_TUPLE_OFF + WORD_BYTES * k, word)
        cmd_word = random.getrandbits(32)
        await tb.wait_flow_idle(0)
        await tb.axil.write(regs.REG_FLOW_CMD_OFF, cmd_word)
        expected.append(expected_flow_cmd(words, cmd_word))
    await tb.wait_flow_idle(0)
    await tb.axil.write(regs.NIC_REGS_PORT_STRIDE + regs.REG_FLOW_CMD_OFF, random.getrandbits(32))
    await tb.wait_flow_idle(1)
    assert tb.flow_cmds == expected, f"got {len(tb.flow_cmds)} commands, want {len(expected)}"
    await tb.check_all_reads()


@cocotb.test()
async def test_random_backpressure(dut) -> None:
    tb = await NicRegsTestBase.start(dut)
    tb.axil.ready_probability = 0.3
    offsets = KEY_OFFSETS + RETA_OFFSETS + FILTER_OFFSETS + [regs.REG_RSS_CTRL_OFF, regs.REG_VERSION_OFF]
    for _ in range(100):
        offset = random.choice(offsets)
        if random.random() < 0.6:
            await tb.write(offset, random.getrandbits(32), random.getrandbits(4))
        else:
            await tb.check_read(offset)
    await tb.check_all_reads()
    await tb.check_outputs()
