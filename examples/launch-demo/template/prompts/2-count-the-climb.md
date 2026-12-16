# Count the climb in walking times

Raven Ridge climbs 900 m and the board says 2 hours. Every 600 m of climb
should add an hour, so it should say 3 h 30.

Do this in two turns, and change only the file each turn names.

**Turn 1: the test.** Create `tests/test_times_climb.py` with exactly this, then
stop and end your turn. Don't run it, don't fix anything and don't send proof.
I want to see it fail first.

```python
import unittest

from trailhead.times import as_text, walking_minutes


class Climb(unittest.TestCase):
    def test_climb_adds_an_hour_per_600_m(self):
        self.assertEqual(as_text(walking_minutes(10_000, 900)), "3 h 30")
```

**Turn 2: the repair.** When the failed check comes back to you, fix
`walking_minutes` in `trailhead/times.py`. Leave the tests alone. Don't commit.
Then show me it works: send proof with `cortland-ctl proof`, with
`"want": "card"` and one `command` part that runs `python3 app.py --list` and
expects it to contain `Raven Ridge: 10.0 km, 900 m climb, 3 h 30`.
