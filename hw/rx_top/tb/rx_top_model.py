import zlib
from dataclasses import dataclass

from hw.common.pkg import mac_filter_pkg as filt
from hw.common.pkg import parser_pkg as parse_pkg
from hw.common.pkg import rx_meta_pkg as meta_pkg
from hw.common.pkg.rx_meta_pkg import rx_meta_t
from hw.rx_csum.tb.rx_csum_model import expected_csum
from hw.rx_fifo.tb.rx_meta_model import CSUM_BYTES, meta_beat
from hw.rx_parser.tb.rx_parser_model import VLAN_TYPES, parse
from hw.rx_rss.tb.rss_model import expected_rss
from hw.tb_utils.net.checksum import CSUM_MASK, ones_sum_fold

META_BYTES = meta_pkg.RX_META_BYTES
TCI_BYTES = 2
BROADCAST = b"\xff" * filt.ETH_ADDR_BYTES
CRC_W = 32


def mc_hash_bucket(dmac: bytes) -> int:
    crc = ~zlib.crc32(dmac) & ((1 << CRC_W) - 1)
    return crc >> (CRC_W - filt.MC_HASH_W)


@dataclass
class MacFilter:
    addr: bytes = bytes(filt.ETH_ADDR_BYTES)
    mc_hash: int = 0
    promisc: bool = True
    allmulti: bool = False

    def accepts(self, frame: bytes) -> bool:
        dmac = frame[: filt.ETH_ADDR_BYTES]
        if self.promisc or dmac in (BROADCAST, self.addr):
            return True
        if not dmac[0] & 1:
            return False
        return self.allmulti or bool(self.mc_hash >> mc_hash_bucket(dmac) & 1)

    def packed(self) -> int:
        fields = {
            "promisc": int(self.promisc),
            "allmulti": int(self.allmulti),
            "mc_hash": self.mc_hash,
            "addr": int.from_bytes(self.addr, "little"),
        }
        value = 0
        for name, width in filt.mac_filter_cfg_t.WIDTHS:
            value = (value << width) | fields[name]
        return value


def be16(data: bytes, offset: int) -> int:
    return int.from_bytes(data[offset : offset + 2], "big")


def header_predictable(wire: bytes) -> bool:
    def type_off(vlans: int) -> int:
        return parse_pkg.ETH_TYPE_OFF + parse_pkg.VLAN_TAG_BYTES * vlans

    vlans = 0
    while vlans < parse_pkg.MAX_VLANS and be16(wire, type_off(vlans)) in VLAN_TYPES:
        vlans += 1
    ip = type_off(vlans) + parse_pkg.ETHERTYPE_BYTES
    ethertype = be16(wire, type_off(vlans))
    if ethertype == parse_pkg.ETHERTYPE_IPV4:
        return len(wire) >= ip + parse_pkg.IPV4_HDR_BYTES
    if ethertype == parse_pkg.ETHERTYPE_IPV6:
        return len(wire) >= ip + parse_pkg.IPV6_HDR_BYTES
    return True


def expected_meta(
    wire: bytes, key: bytes, udp_ports_en: bool, reta: list[int]
) -> rx_meta_t:
    rss = expected_rss(parse(wire), key, udp_ports_en, reta)
    return rx_meta_t(
        hash=rss.hash,
        csum=expected_csum(wire),
        hash_type=int(rss.hash_type),
        rx_queue=rss.rx_queue,
    )


def normalize(delivered: bytes) -> bytes:
    meta, wire = delivered[:META_BYTES], delivered[META_BYTES:]
    if header_predictable(wire):
        return delivered
    blanked = bytearray(META_BYTES)
    for off, size in ((meta_pkg.RX_META_CSUM_OFF, CSUM_BYTES), (meta_pkg.RX_META_TCI_OFF, TCI_BYTES + 1)):
        blanked[off : off + size] = meta[off : off + size]
    return bytes(blanked) + wire


def strip_vlan(beat: bytes, wire: bytes) -> bytes:
    tci_off = parse_pkg.ETH_TYPE_OFF + parse_pkg.ETHERTYPE_BYTES
    inner_off = parse_pkg.ETH_TYPE_OFF + parse_pkg.VLAN_TAG_BYTES
    tci = be16(wire, tci_off)
    csum_end = meta_pkg.RX_META_CSUM_OFF + CSUM_BYTES
    csum = be16(beat, meta_pkg.RX_META_CSUM_OFF)
    csum = ones_sum_fold(csum + (~tci & CSUM_MASK) + (~be16(wire, inner_off) & CSUM_MASK))
    out = bytearray(beat)
    out[meta_pkg.RX_META_CSUM_OFF : csum_end] = csum.to_bytes(CSUM_BYTES, "big")
    out[meta_pkg.RX_META_TCI_OFF : meta_pkg.RX_META_TCI_OFF + TCI_BYTES] = tci.to_bytes(TCI_BYTES, "little")
    out[meta_pkg.RX_META_FLAGS_OFF] |= 1 << meta_pkg.RX_META_VLAN_BIT
    return bytes(out) + wire[: parse_pkg.ETH_TYPE_OFF] + wire[inner_off:]


def expected_delivery(
    wire: bytes, key: bytes, udp_ports_en: bool, reta: list[int], vlan_strip: bool = False
) -> bytes:
    beat = meta_beat(expected_meta(wire, key, udp_ports_en, reta))
    if vlan_strip and be16(wire, parse_pkg.ETH_TYPE_OFF) == parse_pkg.ETHERTYPE_VLAN:
        return normalize(strip_vlan(beat, wire))
    return normalize(beat + wire)
