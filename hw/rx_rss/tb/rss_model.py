import ipaddress
import struct
from dataclasses import dataclass
from enum import IntEnum

from hw.common.pkg import parser_pkg, rss_pkg
from hw.common.pkg.rss_pkg import rss_meta_t
from hw.rx_parser.tb.rx_parser_model import ParseResult, parse
from hw.tb_utils.generic_model import GenericModel
from hw.tb_utils.rx_eth_stream import frames

DEFAULT_KEY = bytes.fromhex(
    "6d5a56da255b0ec24167253d43a38fb0d0ca2bcbae7b30b477cb2da38030f20c6a42b73bbeac01fa"
)

MS_VECTORS = [
    ("66.9.149.187", 2794, "161.142.100.80", 1766, 0x323E8FC2, 0x51CCC178),
    ("199.92.111.2", 14230, "65.69.140.83", 4739, 0xD718262A, 0xC626B0EA),
    ("24.19.198.95", 12898, "12.22.207.184", 38024, 0xD2D0A5DE, 0x5C2B394A),
    ("38.27.205.30", 48228, "209.142.163.6", 2217, 0x82989176, 0xAFC7327F),
    ("153.39.163.191", 44251, "202.188.127.2", 1303, 0x5D1809C5, 0x10E828A2),
    ("3ffe:2501:200:1fff::7", 2794, "3ffe:2501:200:3::1", 1766, 0x2CC18CD5, 0x40207D3D),
    ("3ffe:501:8::260:97ff:fe40:efab", 14230, "ff02::1", 4739, 0x0F0C461C, 0xDDE51BBF),
    (
        "3ffe:1900:4545:3:200:f8ff:fe21:67cf",
        44251,
        "fe80::200:f8ff:fe21:67cf",
        38024,
        0x4B61E985,
        0x02D1FEEF,
    ),
]


class HashType(IntEnum):
    NONE = 0
    L3 = 1
    L4 = 2


@dataclass(frozen=True)
class RssResult:
    hash_type: HashType
    hash: int
    rx_queue: int


def toeplitz(data: bytes, key: bytes) -> int:
    key_int = int.from_bytes(key, "big")
    key_w = 8 * len(key)
    result = 0
    for i in range(8 * len(data)):
        if (data[i // 8] >> (7 - i % 8)) & 1:
            window = key_int >> (key_w - rss_pkg.RSS_HASH_W - i)
            result ^= window & ((1 << rss_pkg.RSS_HASH_W) - 1)
    return result


def vector_input(
    src: str, dst: str, sport: int | None = None, dport: int | None = None
) -> bytes:
    data = ipaddress.ip_address(src).packed + ipaddress.ip_address(dst).packed
    if sport is not None and dport is not None:
        data += struct.pack(">HH", sport, dport)
    return data


def hash_input(result: ParseResult, udp_ports_en: bool) -> tuple[HashType, bytes]:
    if not (result.ip_v4 or result.ip_v6):
        return HashType.NONE, b""
    use_ports = result.ports is not None and (
        result.l4_proto == parser_pkg.IP_PROTO_TCP
        or (result.l4_proto == parser_pkg.IP_PROTO_UDP and udp_ports_en)
    )
    data = result.src_addr + result.dst_addr
    if use_ports and result.ports is not None:
        data += struct.pack(">HH", *result.ports)
        return HashType.L4, data
    return HashType.L3, data


def expected_rss(
    result: ParseResult, key: bytes, udp_ports_en: bool, reta: list[int]
) -> RssResult:
    hash_type, data = hash_input(result, udp_ports_en)
    if hash_type is HashType.NONE:
        return RssResult(HashType.NONE, 0, 0)
    value = toeplitz(data, key)
    return RssResult(hash_type, value, reta[value % rss_pkg.RETA_SIZE])


def from_rss_meta(meta: rss_meta_t) -> RssResult:
    return RssResult(HashType(meta.hash_type), meta.hash, meta.rx_queue)


@dataclass(frozen=True)
class RetaTable:
    queues: tuple[int, ...]


def pack_reta(reta: list[int]) -> int:
    return sum(queue << (rss_pkg.RSS_QUEUE_W * i) for i, queue in enumerate(reta))


@dataclass(frozen=True)
class FlowKey:
    ip_v6: int
    l4_proto: int
    addr_ports: bytes


@dataclass(frozen=True)
class FlowCmd:
    idx: int
    key: FlowKey
    chan: int
    valid: bool = True
    flush: bool = False


def flow_key(result: ParseResult) -> FlowKey:
    data = result.src_addr + result.dst_addr
    if result.ports is not None:
        data += struct.pack(">HH", *result.ports)
    return FlowKey(int(result.ip_v6), result.l4_proto or 0, data.ljust(rss_pkg.RSS_TUPLE_BYTES, b"\0"))


def flow_idx(key: FlowKey) -> int:
    idx = key.l4_proto
    for byte in key.addr_ports:
        idx ^= byte
    return idx & (rss_pkg.FLOW_ENTRIES - 1)


def pack_fields(widths: tuple[tuple[str, int], ...], **fields: int) -> int:
    value = 0
    for name, width in widths:
        value = (value << width) | (fields[name] & ((1 << width) - 1))
    return value


def pack_flow_cmd(cmd: FlowCmd) -> int:
    key = pack_fields(
        rss_pkg.flow_key_t.WIDTHS,
        ip_v6=cmd.key.ip_v6,
        l4_proto=cmd.key.l4_proto,
        addr_ports=int.from_bytes(cmd.key.addr_ports, "big"),
    )
    entry = pack_fields(rss_pkg.flow_entry_t.WIDTHS, key=key, chan=cmd.chan)
    return pack_fields(
        rss_pkg.flow_cmd_t.WIDTHS, flush=int(cmd.flush), valid=int(cmd.valid), idx=cmd.idx, entry=entry
    )


def steer(rss: RssResult, result: ParseResult, flows: dict[int, FlowCmd]) -> RssResult:
    if rss.hash_type is HashType.NONE:
        return rss
    key = flow_key(result)
    entry = flows.get(flow_idx(key))
    if entry is None or entry.key != key:
        return rss
    return RssResult(rss.hash_type, rss.hash, entry.chan)


class RxRssModel(GenericModel):
    def __init__(self) -> None:
        super().__init__()
        self.key = DEFAULT_KEY
        self.udp_ports_en = False

    def expected(self) -> list[tuple]:
        reta = [0] * rss_pkg.RETA_SIZE
        flows: dict[int, FlowCmd] = {}
        events: list[tuple] = []
        for item in frames(self.items):
            if isinstance(item, RetaTable):
                reta = list(item.queues)
                continue
            if isinstance(item, FlowCmd):
                if item.flush:
                    flows.clear()
                elif item.valid:
                    flows[item.idx] = item
                else:
                    flows.pop(item.idx, None)
                continue
            result = parse(item)
            rss = steer(expected_rss(result, self.key, self.udp_ports_en, reta), result, flows)
            events.append((item, rss))
        return events
