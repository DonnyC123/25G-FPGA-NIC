import argparse
import socket
import time


def mac_bytes(mac: str) -> bytes:
    return bytes(int(x, 16) for x in mac.split(":"))


def main() -> None:
    ap = argparse.ArgumentParser(description="Send raw Ethernet frames to a chosen destination MAC")
    ap.add_argument("--ifname", required=True)
    ap.add_argument("--dst", required=True)
    ap.add_argument("--pps", type=int, default=100000)
    ap.add_argument("--size", type=int, default=128)
    args = ap.parse_args()

    with open(f"/sys/class/net/{args.ifname}/address") as f:
        src = mac_bytes(f.read().strip())
    frame = mac_bytes(args.dst) + src + b"\x88\xb5" + b"NICDEMO".ljust(max(46, args.size - 14), b"\x00")

    s = socket.socket(getattr(socket, "AF_PACKET", 17), socket.SOCK_RAW)
    s.bind((args.ifname, 0))
    tick = 0.005
    batch = max(1, int(args.pps * tick))
    start = time.monotonic()
    sent = 0
    while True:
        target = int((time.monotonic() - start) * args.pps)
        if sent >= target:
            time.sleep(tick / 2)
            continue
        for _ in range(min(batch, target - sent)):
            try:
                s.send(frame)
                sent += 1
            except OSError:
                time.sleep(0.0005)
                break


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
