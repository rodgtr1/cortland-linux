# Recording walkthrough

About five minutes of video, on Omarchy, with a Cortland built from current
`main` (record the version in **Preferences → About**). The steps use Claude
Code. They start two real agent sessions, which use your plan or API credit.

## Before recording

1. In **Preferences** (`Ctrl+,`):
   - **Agents**: Claude Code says **Hooks installed**, and finished turns
     **Show the changes beside the agent**.
   - **Approvals**: **Ask before changes**. The waiting edit is what lights up
     the bar.
   - **Integrations**: the Omarchy bar widget is added (**Add to Bar**).
2. Check that Chromium is installed (the proof's screenshots use it) and that
   nothing is on port 8765: `ss -ltn | grep 8765` prints nothing.
3. Quit other agents, so the bar counts only these two.
4. Run `examples/launch-demo/new-demo`, open a Cortland tab and `cd` to the path
   it prints. Run `python3 app.py`, film the board in a browser for the "before"
   shot (closed Raven Ridge looks like the rest, and says 2 h 00), then stop it
   with `Ctrl+C`.

Agents vary, so do one full rehearsal, then make a new copy for the take.

## 1. Two tasks at once

1. Open the Changes panel (`Ctrl+Shift+G`) and press **+** (**New worktree**).
   Type `badges`, pick **claude**, leave **Start sandboxed** off, and press
   **Create**.
2. Go back to the first tab and do the same for `climb`.
3. If Claude asks whether to trust the folder, say yes in both.
4. In the `badges` pane: `Do the task in prompts/1-status-badges.md`
5. In the `climb` pane: `Do turn 1 of prompts/2-count-the-climb.md`
6. Show both rows in the Agents panel (`Ctrl+Shift+A`).

*Say: two agents, two branches, two folders. Neither sees the other's files.*

## 2. The bar, and closing the window

1. Switch to another workspace. When an agent has an edit ready, Cortland's icon
   in the bar changes colour and counts what needs you. Hover to see what it is.
2. Click the icon: Cortland comes forward.
3. Without answering, close the window and choose **Quit and keep sessions**.
   The bar still shows the count. (Clicking it does nothing now: there's no
   window to bring forward.)
4. Open Cortland from the launcher. Both agents are back with their output, and
   the edit is still waiting.

*Say: the window closed; the work didn't.*

## 3. A failure, and the repair

1. Under **Pending approvals** in the Agents panel, read the `climb` agent's new
   test and press **Accept**.
2. The turn ends and the checks run by themselves. Beside the agent, **times**
   fails and **page** passes. Click **times**: `'2 h 00' != '3 h 30'`.
3. Press **Send failures to agent**.
4. Read the one-function fix to `trailhead/times.py` and accept it. This time
   the checks read **All 2 checks passed**.

*Say: Cortland ran the test, not the agent. The agent got the real output back.*

## 4. Proof

1. Accept the `badges` agent's edits as they come. Claude may also ask in its
   pane before it runs `cortland-ctl proof`; allow it.
2. In the Agents panel, click **Proof ready** on the `badges` row. Flip through
   the screenshots, which Cortland took itself, and point at what each part was
   judged.
3. Press **Try it** to open that branch's board in your browser. Close the card
   when you're done, which also stops the site.
4. Open the `climb` card: the command Cortland ran, with Raven Ridge at 3 h 30.

The verdict may say **Works as far as shown.** or **Needs a look.** Read out
whichever it is. These are two ordinary sessions, not a Cortland task, so there's
no checklist to compare with, and a person still has to decide.

## 5. You decide

1. Read the `badges` diff in the changes pane: `j`/`k` to move, `v` to mark a
   file viewed. To show a correction, press `c` on a line and send the comment;
   the old proof goes out of date until the agent sends a new one.
2. On its proof card press **Merge it**. The agents didn't commit, so the dialog
   asks for a message and the button says **Stage all, commit, merge**. Press it.
3. Do the same for `climb`. They changed different files, so nothing conflicts.
4. In the first tab run `python3 app.py` and film the "after" shot: a red
   **Closed** badge, Raven Ridge at 3 h 30.

*Say: nothing was merged until I said so, and nothing has left this machine.*

## Another take

Run `new-demo` again and start from its path. The last take stays where it was.

## If something goes off script

| What happened | Do |
|---|---|
| The `climb` agent fixed the code in turn 1 | Start a new take; the prompt says to stop, but agents don't always |
| No edit waits for you | Approvals isn't on **Ask before changes**, or the pane is sandboxed. Change it, then start a new agent session |
| Screenshots are missing from the card | Something else is on port 8765, or Chromium isn't installed. The card says which |
| You want to practise without using tokens | Create the worktrees with **a shell** instead of **claude**. Add the test from the prompt, press **Run checks** in the Changes panel, then `git apply` the patch from `solutions/` and run them again. Scenes 2 and 4 need an agent |
