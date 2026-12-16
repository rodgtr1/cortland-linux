# Make closed trails obvious

Change only `templates/trail.html` and `static/board.css`.

- Each trail's status is a coloured badge: green for open, red for closed
- A closed trail's card is dimmed, and its badge stays easy to read

Give the badge the class `badge` and the attribute `data-status="$status"`
(the template already gets `$status`, which is `open` or `closed`). Keep the
words "Open" and "Closed" as the badge's only text.

Don't commit. When it's done, show me it works: send proof with
`cortland-ctl proof`, with `"want": "card"`, one part for each line of the list
above. Make both `screenshot` parts: `open` `/`, `expect`
`.badge[data-status=closed]` with the text `Closed`, then a `shot`.
