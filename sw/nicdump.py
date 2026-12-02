import mmap
import os
import struct

DEV = "/sys/bus/pci/devices/0000:01:00.0"


def bar(n, size):
    return mmap.mmap(os.open(f"{DEV}/resource{n}", os.O_RDWR | os.O_SYNC), size)


def rd(m, off):
    return struct.unpack_from("<I", m, off)[0]


regs = bar(0, 0x1000)
dma = bar(2, 0x10000)

for p in range(2):
    b = p * 0x400
    print(
        f"port{p} rst={rd(regs, b + 0x04):#x} txchan={rd(regs, b + 0x08):#x} "
        f"rssctrl={rd(regs, b + 0x10):#x} status={rd(regs, b + 0x80):#x} "
        f"busy={rd(regs, b + 0x0C)} pause_ctrl={rd(regs, b + 0x60):#x}"
    )
    print(
        f"      ovf={rd(regs, b + 0x84)} crc={rd(regs, b + 0x88)} pcs={rd(regs, b + 0x8C)} "
        f"undersize={rd(regs, b + 0x90)} filtered={rd(regs, b + 0x94)} "
        f"rx_pause={rd(regs, b + 0x98)} tx_pause={rd(regs, b + 0x9C)}"
    )
    tx = rd(regs, b + 0x68)
    print(
        f"      tx_state={tx:#06x} lock={tx & 0xF:#x} h2c_valid={tx >> 4 & 0xF:#x} "
        f"h2c_ready={tx >> 8 & 0xF:#x} out_valid={tx >> 12 & 1} out_ready={tx >> 13 & 1}"
    )

for c in range(4):
    for name, eng, sg in (("h2c", 0x0000, 0x4000), ("c2h", 0x1000, 0x5000)):
        e = eng + c * 0x100
        s = sg + c * 0x100
        print(
            f"{name}{c} ctrl={rd(dma, e + 0x04):#x} status={rd(dma, e + 0x40):#x} "
            f"done={rd(dma, e + 0x48)} credits={rd(dma, s + 0x8C)}"
        )

print(f"credit_mode={rd(dma, 0x6020):#x}")
