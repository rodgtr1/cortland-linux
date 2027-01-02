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
#   busy          it reports busy and stays busy (a long turn); Ctrl-C there
#                 stops the turn and leaves the box, as Claude Code does
#   drop-box      it empties its box by itself, with no key pressed
#   menu          it shows a permission prompt over the box and reports ready:
#                 keys go to the prompt until a digit or Enter answers it
#   grok-prompt   the same with Grok's permission prompt, and
#   grok-narrow   as Grok draws it in a narrow pane
#
# <out>/run is a command it runs once, as an agent's shell tool does: in a
# session of its own (so with no terminal), its output in <out>/ran, there only
# when the command is done.
#
# Once <out>/shell exists it leaves a background shell running, as Claude's
# Bash tool does (its command line names a shell snapshot); <out>/shell-pid
# then holds its pid.
#
# Once <out>/hook exists, holding the path of cortland-agent-status, it reports
# through that instead of OSC 666, as Claude Code's hooks do: with no terminal,
# and a payload that names the event. With the shell above, its turns then end
# with a command still running.
#
# Ctrl-C also comes as the kitty keyboard protocol sends it (CSI 99;5u), and
# the terminal's own replies and reports (OSC, DCS, CSI) are never text.
#
#   fake-agent.py <out>
import json
import os
import re
import select
import subprocess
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


EVENTS = {"busy": "UserPromptSubmit", "done": "Stop", "ready": "PermissionRequest"}


def state(token):
    try:
        with open(path("hook")) as f:
            hook = f.read().strip()
    except OSError:
        hook = ""
    if hook:
        payload = {"hook_event_name": EVENTS[token], "transcript_path": "/none"}
        subprocess.run([hook, token], input=json.dumps(payload).encode(), stdout=subprocess.DEVNULL,
                       start_new_session=True)
        return
    sys.stdout.write("\033]666;vte.ext.cortland.agent=%s\033\\" % token)
    sys.stdout.flush()


def run_tool():
    try:
        os.rename(path("run"), path("running"))
    except OSError:
        return
    command = '(. "$1") >"$2/out" 2>&1; mv "$2/out" "$2/ran"'
    subprocess.Popen(["bash", "-c", command, "tool", path("running"), out], stdin=subprocess.DEVNULL,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)


def run_shell():
    try:
        os.remove(path("shell"))
    except OSError:
        return
    shell = subprocess.Popen(["bash", "-c", "sleep 60; :", "/x/shell-snapshots/snapshot-bash-1.sh"],
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    with open(path("shell-pid"), "w") as f:
        f.write(str(shell.pid))


def draw(box):
    with open(path("box"), "w") as f:
        f.write(box)
    sys.stdout.write("\r\033[K> " + box.replace("\n", "⏎"))
    sys.stdout.flush()


# A whole escape sequence: a string reply, an X10 mouse report, CSI, SS3, Alt+key.
ESCAPE = re.compile(rb"\033(?:[\]P_^X].*?(?:\007|\033\\)|\[M...|\[[0-?]*[ -/]*[@-LN-~]|\[[0-?]+M|O.|[^\[\]OP_^X])", re.S)


MENUS = {
    "menu": "\r\n\033[2K Do you want to proceed?\n 1. Yes\n 2. No\n",
    "grok-prompt": """\033[2J\033[H  ┃  ›  Write random number to proof.txt and print it
  ┃  │ echo $RANDOM > proof.txt; cat proof.txt
  ┃
  ┃  2 (●) Yes, proceed
  ┃  3 (○) No, reject (type to add feedback)
  ┃    (○) Yes, and don't ask again for anything (always-approve mode)
  ┃
  2/3:select  │  Tab:next option  │  Ctrl+c:cancel  │  Esc:scrollback""",
    "grok-narrow": """\033[2J\033[H  ┃  2 (●) Yes,
  ┃        procee
  ┃        d
  ┃  3 (○) No, re
  ┃  4 (○) Never
  ┃        allow:
  ┃    (○) Yes,
  ┃        and
  2/4:select""",
}


def menu(name):
    sys.stdout.write(re.sub("\r?\n", "\r\n", MENUS[name]))
    state("ready")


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
    asking = False
    while True:
        timeout = 0.1 if redraw_at is None else max(0.0, redraw_at - time.time())
        ready, _, _ = select.select([fd], [], [], timeout)
        run_shell()
        run_tool()
        if not ready:
            if redraw_at is not None:
                draw(box)
                redraw_at = None
            elif mode() == "drop-box" and box:
                box = ""
                draw(box)
            elif not asking and mode() in MENUS:
                asking = True
                menu(mode())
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
            if pending.startswith(b"\033"):
                seq = ESCAPE.match(pending)
                if not seq:
                    break  # the rest of an escape sequence comes next
                pending = pending[seq.end():]
                if seq.group() != b"\033[99;5u":
                    continue
                pending = b"\003" + pending
            ch, pending = pending[:1], pending[1:]
            if asking:  # the prompt's, not the box's
                if ch in b"\r123":
                    asking = False
                    with open(path("mode"), "w") as f:
                        f.write("busy")
                    sys.stdout.write("\033[2J\033[H")
                    state("busy")
                continue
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
                if mode() == "busy":
                    state("done")
                else:
                    box = ""
            elif ch == b"\x7f":
                box = box[:-1]
            else:
                box += ch.decode("utf-8", "replace")
        if mode().startswith("slow-echo"):
            if redraw_at is None:
                redraw_at = time.time() + float(mode().split()[1])
        elif not asking:  # a prompt covers the box
            draw(box)
finally:
    termios.tcsetattr(fd, termios.TCSADRAIN, old)
