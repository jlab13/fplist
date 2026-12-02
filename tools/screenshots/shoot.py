#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["pyte>=0.8"]
# ///
"""Screenshots of fpl for the README, as SVG, in English and Ukrainian:

    tools/screenshots/shoot.py [BUILD_DIR]      (default: build; uv runs it with pyte)

fakevehicle serves the parameters of copter.params (an ArduCopter 4.7.3) over TCP; fpl runs in
a pty whose output goes into a pyte screen, the terminal that answers the queries of notcurses.
Each scene starts fpl, waits for the table, presses its keys and renders the screen into
docs/screenshots/<scene>.<lang>.svg. The metadata is downloaded once, into a temporary cache.
"""

import fcntl
import html
import os
import pty
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

import pyte

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
OUT = os.path.join(ROOT, "docs", "screenshots")
COLS, ROWS = 132, 36
PORT = 25760

ENTER, ESC = b"\r", b"\x1b"

# (name, keys): a key is bytes, or a float to wait that many seconds
SCENES = [
    ("table", [b"/", b"ATC_RAT_", 0.3, ENTER, b"\x1b[B", b"\x1b[B", b"\x1b[B"]),
    ("table-wrap", [b"/", b"ATC_RAT_", 0.3, ENTER, b"\x1b[B", b"\x1b[B", b"\x1b[B", b"v"]),
    ("pick", [b"/", b"FRAME_TYPE", 0.3, ENTER, ENTER]),
    ("bits", [b"/", b"LOG_BITMASK", 0.3, ENTER, ENTER, b"\x1b[B", b"\x1b[B"]),
    ("groups", [b"g", b"\x1b[B", b"\x1b[B", b"\x1b[B", b"\x1b[B", b"\x1b[B"]),
]
LANGS = {"en": "C.UTF-8", "uk": "uk_UA.UTF-8"}

# the 16 colours: those of the Tango palette, on a dark background
THEME = {
    "bg": "#1c1f26", "fg": "#d0d0d0",
    "black": "#2e3436", "red": "#cc0000", "green": "#4e9a06", "brown": "#c4a000",
    "blue": "#3465a4", "magenta": "#75507b", "cyan": "#06989a", "white": "#d3d7cf",
    "brightblack": "#555753", "brightred": "#ef2929", "brightgreen": "#8ae234",
    "brightbrown": "#fce94f", "brightblue": "#729fcf", "brightmagenta": "#ad7fa8",
    "brightcyan": "#34e2e2", "brightwhite": "#eeeeec",
}


class Term(pyte.Screen):
    """A pyte screen that sends its replies (DA1, cursor position) back to the program."""

    def __init__(self, cols, rows, fd):
        super().__init__(cols, rows)
        self.fd = fd

    def write_process_input(self, data):
        os.write(self.fd, data.encode())


def colour(c, default):
    if c == "default":
        return default
    if c in THEME:
        return THEME[c]
    if len(c) == 6 and all(ch in "0123456789abcdefABCDEF" for ch in c):
        return "#" + c.lower()
    return default


def svg(screen):
    cw, ch, fs = 8.4, 17.0, 14
    w, h = COLS * cw, ROWS * ch
    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w:.0f}" height="{h:.0f}" '
        f'viewBox="0 0 {w:.1f} {h:.1f}" font-family="ui-monospace, SFMono-Regular, Menlo, '
        f'Consolas, \'DejaVu Sans Mono\', monospace" font-size="{fs}">',
        f'<rect width="100%" height="100%" rx="6" fill="{THEME["bg"]}"/>',
    ]
    for y in range(ROWS):
        line = screen.buffer[y]
        x = 0
        while x < COLS:
            c = line[x]
            fg, bg = colour(c.fg, THEME["fg"]), colour(c.bg, THEME["bg"])
            if c.reverse:
                fg, bg = bg, fg
            key = (fg, bg, c.bold, c.italics, c.underscore)
            run = [c.data or " "]
            x0 = x
            x += 1
            while x < COLS:
                d = line[x]
                dfg, dbg = colour(d.fg, THEME["fg"]), colour(d.bg, THEME["bg"])
                if d.reverse:
                    dfg, dbg = dbg, dfg
                if (dfg, dbg, d.bold, d.italics, d.underscore) != key:
                    break
                run.append(d.data or " ")
                x += 1
            px, py = x0 * cw, y * ch
            if bg != THEME["bg"]:
                out.append(f'<rect x="{px:.1f}" y="{py:.1f}" width="{len(run) * cw + 0.3:.1f}" '
                           f'height="{ch + 0.3:.1f}" fill="{bg}"/>')
            text = "".join(run)
            if text.strip():
                lead = len(text) - len(text.lstrip(" "))
                body = text.strip(" ")
                attrs = f' fill="{fg}"'
                if c.bold:
                    attrs += ' font-weight="bold"'
                if c.italics:
                    attrs += ' font-style="italic"'
                if c.underscore:
                    attrs += ' text-decoration="underline"'
                out.append(f'<text x="{px + lead * cw:.1f}" y="{py + ch * 0.78:.1f}" '
                           f'textLength="{len(body) * cw:.1f}" lengthAdjust="spacingAndGlyphs"'
                           f'{attrs} xml:space="preserve">{html.escape(body)}</text>')
    out.append("</svg>")
    return "\n".join(out) + "\n"


def run_scene(fpl, keys, lang, env):
    pid, fd = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ.update(env, LANG=lang, LC_ALL=lang)
        os.execv(fpl, [fpl, f"tcp:127.0.0.1:{PORT}"])
    screen = Term(COLS, ROWS, fd)
    stream = pyte.ByteStream(screen)

    def pump(seconds):
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([fd], [], [], 0.05)
            if r:
                try:
                    stream.feed(os.read(fd, 1 << 16))
                except OSError:
                    return

    def shown(text):
        return any(text in "".join(screen.buffer[y][x].data for x in range(COLS)) for y in range(ROWS))

    # the table is there once the first parameters show, the metadata a moment later
    deadline = time.time() + 60
    while not shown("ACRO_") and time.time() < deadline:
        pump(0.2)
    if not shown("ACRO_"):
        os.kill(pid, signal.SIGKILL)
        sys.exit("shoot.py: fpl showed no parameters")
    pump(2.0)
    for k in keys:
        if isinstance(k, float):
            pump(k)
        else:
            os.write(fd, k)
            pump(0.25)
    pump(1.0)
    image = svg(screen)
    os.kill(pid, signal.SIGKILL)
    os.waitpid(pid, 0)
    os.close(fd)
    return image


def main():
    build = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build"))
    fpl, fake = os.path.join(build, "fpl"), os.path.join(build, "fakevehicle")
    for f in (fpl, fake):
        if not os.access(f, os.X_OK):
            sys.exit(f"shoot.py: no {f}: build first")
    os.makedirs(OUT, exist_ok=True)
    tmp = tempfile.mkdtemp(prefix="fpl-shoot-")
    env = {
        "TERM": "xterm-256color", "COLORTERM": "truecolor",
        "XDG_CACHE_HOME": os.path.join(tmp, "cache"), "XDG_CONFIG_HOME": os.path.join(tmp, "config"),
    }
    vehicle = subprocess.Popen([fake, "--tcp", str(PORT), "--params", os.path.join(HERE, "copter.params")],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(0.3)
        # once without a picture: the metadata is downloaded then, every scene says "cached"
        for locale in LANGS.values():
            run_scene(fpl, [], locale, env)
        for name, keys in SCENES:
            for lang, locale in LANGS.items():
                path = os.path.join(OUT, f"{name}.{lang}.svg")
                with open(path, "w") as f:
                    f.write(run_scene(fpl, keys, locale, env))
                print(os.path.relpath(path, ROOT))
    finally:
        vehicle.kill()
        vehicle.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
