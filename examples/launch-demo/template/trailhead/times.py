"""How long a trail takes to walk."""

METRES_PER_HOUR = 5_000


def walking_minutes(metres: int, climb: int) -> int:
    """Minutes to walk `metres`. The climb isn't counted yet."""
    return round(metres * 60 / METRES_PER_HOUR)


def as_text(minutes: int) -> str:
    """90 -> "1 h 30"."""
    return f"{minutes // 60} h {minutes % 60:02d}"
