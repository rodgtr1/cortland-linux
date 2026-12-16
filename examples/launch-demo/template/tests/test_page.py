import unittest

from trailhead import page
from trailhead.trails import TRAILS


class Page(unittest.TestCase):
    def test_every_trail_is_on_the_board(self):
        html = page.html()
        for trail in TRAILS:
            self.assertIn(trail.name, html)

    def test_every_status_is_written_out(self):
        html = page.html()
        for status in ("Open", "Closed"):
            count = sum(t.status == status.lower() for t in TRAILS)
            self.assertEqual(html.count(f">{status}<"), count)

    def test_nothing_comes_from_the_network(self):
        self.assertNotIn("://", page.html())
