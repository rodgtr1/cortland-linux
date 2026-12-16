# Trailhead

A one-page board of hiking trails, with the walking time for each. The trails
are made up. It needs Python 3.11 or newer, and nothing else: no packages, no
network.

```sh
python3 app.py          # the board, on http://127.0.0.1:8765
python3 app.py --list   # the same trails as text
python3 -m unittest discover -s tests
```

| Where | What |
|---|---|
| `trailhead/trails.py` | the trails |
| `trailhead/times.py` | the walking time |
| `trailhead/page.py` | fills in the templates |
| `templates/`, `static/` | how the board looks |
| `prompts/` | two tasks that don't touch the same files |
