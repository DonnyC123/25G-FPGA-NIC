import argparse
import json
import selectors
import socket
import sys
import time

SO_INCOMING_CPU = getattr(socket, "SO_INCOMING_CPU", 49)


def main() -> None:
    ap = argparse.ArgumentParser(description="TCP sink that reports which CPU received each flow")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--interval", type=float, default=0.25)
    args = ap.parse_args()

    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("0.0.0.0", args.port))
    ls.listen(256)
    ls.setblocking(False)

    sel = selectors.DefaultSelector()
    sel.register(ls, selectors.EVENT_READ, None)
    flows: dict[int, list[int]] = {}
    buf = bytearray(1 << 20)
    next_report = time.monotonic() + args.interval

    while True:
        timeout = max(0.0, next_report - time.monotonic())
        for key, _ in sel.select(timeout=timeout):
            if key.data is None:
                try:
                    c, addr = ls.accept()
                except BlockingIOError:
                    continue
                c.setblocking(False)
                flows.setdefault(addr[1], [0, -1])
                sel.register(c, selectors.EVENT_READ, (c, addr[1]))
                continue
            sock, sport = key.data
            try:
                n = sock.recv_into(buf)
            except (BlockingIOError, ConnectionResetError):
                n = -1
            if n == 0:
                sel.unregister(sock)
                sock.close()
                continue
            if n > 0:
                flow = flows[sport]
                flow[0] += n
                try:
                    flow[1] = sock.getsockopt(socket.SOL_SOCKET, SO_INCOMING_CPU)
                except OSError:
                    flow[1] = -1

        now = time.monotonic()
        if now >= next_report:
            next_report = now + args.interval
            msg = {"t": now, "flows": {str(p): {"bytes": f[0], "cpu": f[1]} for p, f in flows.items()}}
            sys.stdout.write(json.dumps(msg) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    try:
        main()
    except (KeyboardInterrupt, BrokenPipeError):
        pass
