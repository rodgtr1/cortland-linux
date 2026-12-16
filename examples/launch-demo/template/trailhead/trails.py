"""The trails on the board. All of them are made up."""

from dataclasses import dataclass


@dataclass(frozen=True)
class Trail:
    name: str
    metres: int
    climb: int
    status: str  # "open" or "closed"


TRAILS = [
    Trail("Lighthouse Loop", 5_000, 0, "open"),
    Trail("Fern Valley", 7_500, 150, "open"),
    Trail("Raven Ridge", 10_000, 900, "closed"),
    Trail("Saddle Pass", 12_500, 600, "open"),
]
