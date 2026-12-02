from dataclasses import dataclass, replace

from hw.common.pkg import parser_pkg as ppkg
from hw.common.pkg import tx_meta_pkg as pkg
from scapy.layers.inet import IP, TCP
from scapy.layers.inet6 import IPv6, IPv6ExtHdrDestOpt
from scapy.layers.l2 import Dot1Q, Ether
from scapy.packet import Raw

from hw.tb_utils.generic_model import GenericModel
from hw.tb_utils.net.checksum import CSUM_MASK, ones_sum, ones_sum_fold
from hw.tx_csum.tb.tx_offload_model import TxMeta, expected_offload

IP_TOT_LEN_OFF = 2
IP_ID_OFF = 4
IP_CHECK_OFF = 10
IP6_PAYLOAD_LEN_OFF = 4
TCP_SEQ_OFF = 4
TCP_DOFF_OFF = 12
TCP_FLAGS_OFF = 13
TCP_CHECK_OFF = 16
TCP_FIN = 0x01
TCP_PSH = 0x08
TCP_CWR = 0x80
ID_MASK = 0xFFFF
SEQ_MASK = 0xFFFFFFFF

TSO_FIELDS = (
    ("mss", pkg.TX_META_MSS_OFF, 2),
    ("hdr_len", pkg.TX_META_HDR_LEN_OFF, 1),
    ("l3_pos", pkg.TX_META_L3_POS_OFF, 1),
    ("ip_id", pkg.TX_META_IP_ID_OFF, 2),
    ("ip_csum_base", pkg.TX_META_IP_CSUM_OFF, 2),
    ("tcp_seq", pkg.TX_META_TCP_SEQ_OFF, 4),
    ("tcp_flags", pkg.TX_META_TCP_FLAGS_OFF, 1),
    ("tcp_csum_seed", pkg.TX_META_TCP_CSUM_OFF, 2),
)

TS_OPTS = [("NOP", None), ("NOP", None), ("Timestamp", (1, 2))]
SACK_OPTS = TS_OPTS + [("NOP", None), ("NOP", None), ("SAck", (100, 200))]


@dataclass(frozen=True)
class TsoMeta:
    tx: TxMeta
    mss: int
    hdr_len: int
    l3_pos: int
    ip_id: int
    ip_csum_base: int
    tcp_seq: int
    tcp_flags: int
    tcp_csum_seed: int
    ipv6: bool = False

    def pack(self) -> bytes:
        out = bytearray(self.tx.pack())
        out[pkg.TX_META_FLAGS_OFF] |= 1 << pkg.TX_META_TSO_BIT | self.ipv6 << pkg.TX_META_IPV6_BIT
        for name, off, size in TSO_FIELDS:
            out[off : off + size] = getattr(self, name).to_bytes(size, "little")
        return bytes(out)

    @classmethod
    def unpack(cls, data: bytes) -> "TsoMeta | None":
        flags = data[pkg.TX_META_FLAGS_OFF]
        if not flags >> pkg.TX_META_TSO_BIT & 1:
            return None
        fields = {name: int.from_bytes(data[off : off + size], "little") for name, off, size in TSO_FIELDS}
        return cls(TxMeta.unpack(data), **fields, ipv6=bool(flags >> pkg.TX_META_IPV6_BIT & 1))


def super_frame(
    payload_len: int,
    vlan: bool = False,
    options: list | None = None,
    flags: str = "PA",
    seq: int = 1000,
    ip_id: int = 7,
    ipv6: bool = False,
    ext: bool = False,
) -> tuple[bytes, int]:
    eth = Ether(src="02:00:00:00:00:01", dst="02:00:00:00:00:02")
    l2 = eth / Dot1Q(vlan=5) if vlan else eth
    if ipv6:
        ip = IPv6(src="fd00::1", dst="fd00::2")
        ip = ip / IPv6ExtHdrDestOpt() if ext else ip
    else:
        ip = IP(src="10.25.0.1", dst="10.25.0.2", id=ip_id, flags="DF")
    tcp = TCP(sport=40000, dport=5201, seq=seq, flags=flags, options=options or [])
    payload = Raw(bytes((i * 7 + 3) & 0xFF for i in range(payload_len)))
    l3_pos = ppkg.ETH_TYPE_OFF + ppkg.ETHERTYPE_BYTES + (ppkg.VLAN_TAG_BYTES if vlan else 0)
    return bytes(l2 / ip / tcp / payload), l3_pos


def be(data: bytes, off: int, size: int) -> int:
    return int.from_bytes(data[off : off + size], "big")


def put(data: bytearray, off: int, size: int, value: int) -> None:
    data[off : off + size] = value.to_bytes(size, "big")


def is_ipv6(frame: bytes, l3_pos: int) -> bool:
    return frame[l3_pos] >> 4 == ppkg.IPV6_VERSION


def l4_pos(frame: bytes) -> int:
    return len(frame) - len(Ether(frame)[TCP])


def pseudo_addrs(frame: bytes, l3_pos: int) -> bytes:
    if is_ipv6(frame, l3_pos):
        off, size = ppkg.IPV6_ADDR_OFF, ppkg.IPV6_ADDR_LEN
    else:
        off, size = ppkg.IPV4_ADDR_OFF, ppkg.IPV4_ADDR_LEN
    return frame[l3_pos + off : l3_pos + off + 2 * size]


def tso_meta(frame: bytes, l3_pos: int, mss: int) -> TsoMeta:
    l4 = l4_pos(frame)
    hdr_len = l4 + ((frame[l4 + TCP_DOFF_OFF] >> 4) << 2)
    ipv6 = is_ipv6(frame, l3_pos)
    ip = bytearray(frame[l3_pos:l4])
    for off in (IP_TOT_LEN_OFF, IP_ID_OFF, IP_CHECK_OFF):
        put(ip, off, 2, 0)
    return TsoMeta(
        tx=TxMeta(True, l4, TCP_CHECK_OFF, len(frame)),
        mss=mss,
        hdr_len=hdr_len,
        l3_pos=l3_pos,
        ip_id=0 if ipv6 else be(frame, l3_pos + IP_ID_OFF, 2),
        ip_csum_base=0 if ipv6 else ones_sum(bytes(ip)),
        tcp_seq=be(frame, l4 + TCP_SEQ_OFF, 4),
        tcp_flags=frame[l4 + TCP_FLAGS_OFF],
        tcp_csum_seed=ones_sum(pseudo_addrs(frame, l3_pos) + bytes([0, ppkg.IP_PROTO_TCP])),
        ipv6=ipv6,
    )


def tso_segments(frame: bytes, meta: TsoMeta) -> list[bytes]:
    payload = frame[meta.hdr_len :]
    chunks = [payload[i : i + meta.mss] for i in range(0, len(payload), meta.mss)]
    l3, l4 = meta.l3_pos, meta.tx.csum_start
    out = []
    for k, chunk in enumerate(chunks):
        hdr = bytearray(frame[: meta.hdr_len])
        tot_len = meta.hdr_len - l3 + len(chunk)
        ip_id = (meta.ip_id + k) & ID_MASK
        if meta.ipv6:
            put(hdr, l3 + IP6_PAYLOAD_LEN_OFF, 2, tot_len - ppkg.IPV6_HDR_BYTES)
        else:
            put(hdr, l3 + IP_TOT_LEN_OFF, 2, tot_len)
            put(hdr, l3 + IP_ID_OFF, 2, ip_id)
            put(hdr, l3 + IP_CHECK_OFF, 2, ~ones_sum_fold(meta.ip_csum_base + tot_len + ip_id) & CSUM_MASK)
        put(hdr, l4 + TCP_SEQ_OFF, 4, (meta.tcp_seq + k * meta.mss) & SEQ_MASK)
        flags = meta.tcp_flags
        if k != len(chunks) - 1:
            flags &= ~(TCP_FIN | TCP_PSH)
        if k:
            flags &= ~TCP_CWR
        hdr[l4 + TCP_FLAGS_OFF] = flags
        put(hdr, l4 + TCP_CHECK_OFF, 2, ones_sum_fold(meta.tcp_csum_seed + meta.hdr_len - l4 + len(chunk)))
        out.append(bytes(hdr) + chunk)
    return out


def segment_meta(meta: TsoMeta, seg: bytes) -> bytes:
    out = bytearray(meta.pack())
    out[pkg.TX_META_FLAGS_OFF] &= ~(1 << pkg.TX_META_TSO_BIT)
    out[pkg.TX_META_LEN_OFF : pkg.TX_META_LEN_OFF + 2] = len(seg).to_bytes(2, "little")
    return bytes(out)


def expected_tso_output(frame: bytes, meta: TsoMeta) -> list[bytes]:
    return [segment_meta(meta, seg) + seg for seg in tso_segments(frame, meta)]


def expected_wire_frames(frame: bytes, meta: TsoMeta) -> list[bytes]:
    return [expected_offload(seg, replace(meta.tx, frame_len=len(seg))) for seg in tso_segments(frame, meta)]


class TsoModel(GenericModel):
    def process(self, data: bytes) -> None:
        meta = TsoMeta.unpack(data)
        if meta is None:
            self.items.append(data)
        else:
            self.items.extend(expected_tso_output(data[pkg.TX_META_BYTES :], meta))


def valid_segment(seg: bytes, l3_pos: int) -> bool:
    l4 = l4_pos(seg)
    pseudo = pseudo_addrs(seg, l3_pos) + bytes([0, ppkg.IP_PROTO_TCP]) + (len(seg) - l4).to_bytes(2, "big")
    parsed = Ether(seg)
    if is_ipv6(seg, l3_pos):
        ip_ok = parsed[IPv6].plen == len(seg) - l3_pos - ppkg.IPV6_HDR_BYTES
    else:
        ip_ok = ones_sum(seg[l3_pos:l4]) == CSUM_MASK and parsed[IP].len == len(seg) - l3_pos
    return ip_ok and ones_sum(pseudo + seg[l4:]) == CSUM_MASK
