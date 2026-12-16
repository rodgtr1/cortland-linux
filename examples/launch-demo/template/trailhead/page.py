"""Turns the trails into the board: HTML for the browser, text for --list."""

from html import escape
from pathlib import Path
from string import Template

from trailhead.times import as_text, walking_minutes
from trailhead.trails import TRAILS

TEMPLATES = Path(__file__).resolve().parent.parent / "templates"


def _fields(trail) -> dict[str, str]:
    return {
        "name": trail.name,
        "distance": f"{trail.metres / 1000:.1f} km",
        "climb": f"{trail.climb} m",
        "time": as_text(walking_minutes(trail.metres, trail.climb)),
        "status": trail.status,
        "status_label": trail.status.capitalize(),
    }


def html() -> str:
    row = Template((TEMPLATES / "trail.html").read_text())
    board = Template((TEMPLATES / "board.html").read_text())
    rows = (row.substitute({k: escape(v) for k, v in _fields(t).items()}) for t in TRAILS)
    return board.substitute(trails="".join(rows))


def text() -> str:
    return "\n".join("{name}: {distance}, {climb} climb, {time}".format(**_fields(t)) for t in TRAILS)
