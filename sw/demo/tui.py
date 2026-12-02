from __future__ import annotations

import re
import shutil
import sys

ESC = "\x1b["
RESET = ESC + "0m"
BOLD = ESC + "1m"
DIM = ESC + "2m"


def fg(n: int) -> str:
    return f"{ESC}38;5;{n}m"


GREEN = fg(78)
RED = fg(203)
YELLOW = fg(221)
CYAN = fg(81)
MAGENTA = fg(177)
BLUE = fg(75)
ORANGE = fg(208)
GREY = fg(244)
WHITE = fg(255)

QUEUE_COLORS = [CYAN, MAGENTA, YELLOW, GREEN]
PHASE_COLORS = [RED, GREEN, CYAN, YELLOW, MAGENTA, BLUE]

EIGHTHS = " ▏▎▍▌▋▊▉"
SPARK = "▁▂▃▄▅▆▇█"
ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


def vlen(s: str) -> int:
    return len(ANSI_RE.sub("", s))


def pad(s: str, width: int) -> str:
    return s + " " * max(0, width - vlen(s))


def rpad(s: str, width: int) -> str:
    return " " * max(0, width - vlen(s)) + s


def clip(s: str, width: int) -> str:
    out = []
    seen = 0
    pos = 0
    while pos < len(s) and seen < width:
        m = ANSI_RE.match(s, pos)
        if m:
            out.append(m.group(0))
            pos = m.end()
            continue
        out.append(s[pos])
        seen += 1
        pos += 1
    return "".join(out) + RESET


def bar(frac: float, width: int, color: str = CYAN, track: bool = True) -> str:
    frac = max(0.0, min(1.0, frac))
    cells = frac * width
    full = int(cells)
    part = int((cells - full) * 8)
    body = "█" * full
    if full < width and part:
        body += EIGHTHS[part]
    rest = width - len(body)
    tail = (GREY + "·" * rest) if track else " " * rest
    return color + body + tail + RESET


def spark(values, width: int, vmax: float | None = None, color: str = GREY) -> str:
    vals = list(values)[-width:]
    if not vals:
        return " " * width
    top = vmax if vmax else max(vals)
    top = top or 1.0
    chars = []
    for v in vals:
        if v <= 0:
            chars.append(GREY + "▁")
        else:
            chars.append(color + SPARK[min(7, int(v / top * 7.999))])
    return " " * (width - len(vals)) + "".join(chars) + RESET


def si(v: float, unit: str = "", digits: int = 1) -> str:
    a = abs(v)
    for scale, prefix in ((1e9, "G"), (1e6, "M"), (1e3, "k")):
        if a >= scale:
            return f"{v / scale:.{digits}f} {prefix}{unit}".rstrip()
    if a >= 100 or v == int(v):
        return f"{v:.0f} {unit}".rstrip()
    return f"{v:.{digits}f} {unit}".rstrip()


def count(v: float) -> str:
    return f"{int(round(v)):,}"


def rule(width: int, char: str = "─", color: str = GREY) -> str:
    return color + char * width + RESET


def term_size() -> tuple[int, int]:
    size = shutil.get_terminal_size((120, 40))
    return size.columns, size.lines


class Screen:
    def __init__(self) -> None:
        self.active = False

    def enter(self) -> None:
        if not self.active:
            sys.stdout.write(ESC + "?1049h" + ESC + "?25l")
            sys.stdout.flush()
            self.active = True

    def leave(self) -> None:
        if self.active:
            sys.stdout.write(ESC + "?25h" + ESC + "?1049l")
            sys.stdout.flush()
            self.active = False

    def draw(self, lines: list[str]) -> None:
        cols, rows = term_size()
        out = [ESC + "H"]
        for line in lines[: rows - 1]:
            out.append(clip(line, cols - 1) + ESC + "K\n")
        out.append(ESC + "J")
        sys.stdout.write("".join(out))
        sys.stdout.flush()

    def prompt(self, lines: list[str], msg: str) -> None:
        self.draw(lines + ["", BOLD + YELLOW + "▶ " + msg + RESET])
        sys.stdout.write(ESC + "?25h")
        sys.stdout.flush()
        try:
            input()
        finally:
            sys.stdout.write(ESC + "?25l")
            sys.stdout.flush()
