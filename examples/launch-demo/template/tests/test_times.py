import unittest

from trailhead.times import as_text, walking_minutes


class Times(unittest.TestCase):
    def test_flat_trail(self):
        self.assertEqual(as_text(walking_minutes(5_000, 0)), "1 h 00")

    def test_longer_flat_trail(self):
        self.assertEqual(as_text(walking_minutes(12_500, 0)), "2 h 30")
