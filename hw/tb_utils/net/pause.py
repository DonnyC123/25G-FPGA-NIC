import struct

from hw.common.pkg import mac_filter_pkg, pause_pkg

ADDR_BYTES = mac_filter_pkg.ETH_ADDR_BYTES
PAUSE_DA = pause_pkg.PAUSE_ADDR.to_bytes(ADDR_BYTES, "little")
CTRL = struct.pack(">HH", pause_pkg.MAC_CTRL_TYPE, pause_pkg.PAUSE_OPCODE)
CTRL_OFF = 2 * ADDR_BYTES
XOFF_QUANTA = (1 << pause_pkg.PAUSE_QUANTA_W) - 1


def pause_frame(src: bytes, quanta: int) -> bytes:
    return PAUSE_DA + src + CTRL + struct.pack(">H", quanta)


def is_pause(frame: bytes) -> bool:
    return (
        len(frame) >= pause_pkg.PAUSE_FRAME_BYTES
        and frame[:ADDR_BYTES] == PAUSE_DA
        and frame[CTRL_OFF : CTRL_OFF + len(CTRL)] == CTRL
    )


def pack(widths: tuple[tuple[str, int], ...], **fields: int) -> int:
    value = 0
    for name, width in widths:
        value = value << width | fields[name]
    return value


def pause_req(src: bytes, quanta: int) -> int:
    return pack(pause_pkg.pause_req_t.WIDTHS, addr=int.from_bytes(src, "little"), quanta=quanta)


def pause_cfg(rx_en: bool, tx_en: bool) -> int:
    return pack(pause_pkg.pause_cfg_t.WIDTHS, rx_en=int(rx_en), tx_en=int(tx_en))
