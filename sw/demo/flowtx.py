import argparse
import selectors
import socket
import time


def main() -> None:
    ap = argparse.ArgumentParser(description="Paced TCP flows from fixed source ports")
    ap.add_argument("--src", required=True)
    ap.add_argument("--dst", required=True)
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--sports", required=True)
    ap.add_argument("--rate", type=float, default=25e6, help="bytes/s per flow")
    args = ap.parse_args()

    sel = selectors.DefaultSelector()
    socks = []
    for sport in (int(x) for x in args.sports.split(",")):
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind((args.src, sport))
        s.connect((args.dst, args.port))
        s.setblocking(False)
        socks.append(s)

    buf = memoryview(bytes(256 * 1024))
    start = time.monotonic()
    sent = [0] * len(socks)
    for i, s in enumerate(socks):
        sel.register(s, selectors.EVENT_WRITE, i)

    while True:
        elapsed = time.monotonic() - start
        budget = args.rate * elapsed
        idle = True
        for key, _ in sel.select(timeout=0.005):
            i = key.data
            allowed = int(budget - sent[i])
            if allowed <= 0:
                continue
            idle = False
            try:
                sent[i] += socks[i].send(buf[: min(allowed, len(buf))])
            except BlockingIOError:
                pass
        if idle:
            time.sleep(0.002)


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, BrokenPipeError, ConnectionResetError):
        pass
