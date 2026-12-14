#!/usr/bin/env python3
# A stand-in for an agent's input box, for the agent mail tests
# (tests/daemon_tests.cpp, "agent mail"). It reports its state as hooks do
# (OSC 666: done at its prompt, busy once a prompt is submitted), turns on
# bracketed paste, and keeps an input box in raw mode: text and pastes go
# into the box, Enter submits it. Everything lands in <out>:
#
#   raw        every byte it read, as it read it
#   submitted  each submitted prompt, one per line (newlines as \n)
#   box        what's in its box now
#
# <out>/mode changes how it behaves, read at each key:
#   ignore-enter  Enter is taken as a newline: nothing is submitted
#   slow-echo N   the box is drawn only N s after a key (a delayed paste)
#   busy          it reports busy and stays busy (a long turn)
#
#   fake-agent.py <out>
import os
import select
import sys
import termios
import time
import tty

out = sys.argv[1]


def path(name):
    return os.path.join(out, name)


def mode():
    try:
        with open(path("mode")) as f:
            return f.read().strip()
    except OSError:
        return ""


def state(token):
    sys.stdout.write("\033]666;vte.ext.cortland.agent=%s\033\\" % token)
    sys.stdout.flush()


def draw(box):
    with open(path("box"), "w") as f:
        f.write(box)
    sys.stdout.write("\r\033[K> " + box.replace("\n", "⏎"))
    sys.stdout.flush()


fd = sys.stdin.fileno()
old = termios.tcgetattr(fd)
tty.setraw(fd)
try:
    sys.stdout.write("\033[?2004h")
    state("done")
    draw("")
    box = ""
    pasting = False
    pending = b""
    redraw_at = None
    while True:
        timeout = None if redraw_at is None else max(0.0, redraw_at - time.time())
        ready, _, _ = select.select([fd], [], [], timeout)
        if not ready:
            draw(box)
            redraw_at = None
            continue
        data = os.read(fd, 4096)
        if not data:
            break
        with open(path("raw"), "ab") as f:
            f.write(data)
        pending += data
        while pending:
            if pending.startswith(b"\033[200~"):
                pasting, pending = True, pending[6:]
                continue
            if pending.startswith(b"\033[201~"):
                pasting, pending = False, pending[6:]
                continue
            if pending.startswith(b"\033") and len(pending) < 6:
                break  # the rest of an escape sequence comes next
            ch, pending = pending[:1], pending[1:]
            if ch == b"\r" and not pasting and mode() != "ignore-enter":
                with open(path("submitted"), "a") as f:
                    f.write(box.replace("\n", "\\n") + "\n")
                box = ""
                state("busy")
                if mode() != "busy":
                    time.sleep(0.2)
                    state("done")
            elif ch in (b"\r", b"\n"):
                box += "\n"
            elif ch == b"\x03":
                box = ""
            elif ch == b"\x7f":
                box = box[:-1]
            elif ch != b"\033":
                box += ch.decode("utf-8", "replace")
        if mode().startswith("slow-echo"):
            if redraw_at is None:
                redraw_at = time.time() + float(mode().split()[1])
        else:
            draw(box)
finally:
    termios.tcsetattr(fd, termios.TCSADRAIN, old)
