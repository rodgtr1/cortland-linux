#include "shellintegration.h"

#include "agenthooks.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include <cstdio>
#include <unistd.h>

namespace shellintegration {
namespace {

// The approval-mode helper and claude/codex/agy/grok wrappers, shared by both
// shells. claude and codex are identical to the Mac app's, so an agent behaves
// the same on both; agy and grok are Linux-only for now.
// Says why agy can't resume a conversation that is kept in a sandbox's folder
// (agysandbox.h) and has no link outside now: agy itself only says it isn't
// found. In a sandbox there is nothing to find, so this says nothing there.
const char* kAgyElsewhere = R"SH(
__cortland_agy_elsewhere() {
    local arg prev="" id="" states db root
    for arg in "$@"; do
        case "$prev" in --conversation|--resume|-r) id="$arg" ;; esac
        case "$arg" in --conversation=*|--resume=*) id="${arg#*=}" ;; esac
        prev="$arg"
    done
    case "$id" in ""|*[!0-9a-f-]*) return 1 ;; esac
    [ -e "$HOME/.gemini/antigravity-cli/conversations/$id.db" ] && return 1
    states="$HOME/.local/state/cortland/sandbox-agents"
    db="$(command find "$states" -mindepth 7 -maxdepth 7 -type f -path "*/agy/*/conversations/$id.db" 2>/dev/null | command head -n 1)"
    [ -n "$db" ] || return 1
    root="$(command sed -n 's/^ *"root": "\(.*\)",\{0,1\}$/\1/p' "${db%/agy/*}/workspace.json" 2>/dev/null)"
    printf '%s\n' "This agy conversation belongs to the sandboxed panes of ${root:-another workspace}. If one is still open, close them all and try again in a moment. Or resume it in a sandboxed pane there." >&2
}
)SH";

// The same for a Grok conversation, which never has a link outside
// (groksandbox.h).
const char* kGrokElsewhere = R"SH(
__cortland_grok_elsewhere() {
    local arg prev="" id="" states log root
    for arg in "$@"; do
        case "$prev" in --resume|-r) id="$arg" ;; esac
        case "$arg" in --resume=*) id="${arg#*=}" ;; esac
        prev="$arg"
    done
    case "$id" in ""|*[!0-9a-f-]*) return 1 ;; esac
    states="$HOME/.local/state/cortland/sandbox-agents"
    log="$(command find "$states" -mindepth 7 -maxdepth 7 -type f -path "*/grok/.grok/sessions/*/$id/updates.jsonl" 2>/dev/null | command head -n 1)"
    [ -n "$log" ] || return 1
    [ -z "$(command find "$HOME/.grok/sessions" -mindepth 2 -maxdepth 2 -name "$id" 2>/dev/null)" ] || return 1
    root="$(command sed -n 's/^ *"root": "\(.*\)",\{0,1\}$/\1/p' "${log%/grok/.grok/*}/workspace.json" 2>/dev/null)"
    printf '%s\n' "This Grok conversation was begun in a sandboxed pane of ${root:-another workspace}, and can only be resumed in one. Open a sandboxed pane there and run this again." >&2
}
)SH";

// Whether Cortland's edit gate will ask in Grok's place (grokgate.h). The helper
// that Grok's hook names is the one that says so; one that's gone, or too old to
// know the question, doesn't.
const char* kGrokGate = R"SH(
__cortland_grok_gate() {
    local helper
    helper="$(command sed -n "s|.*\"command\": *\"'\{0,1\}\(/[^\"'\\\\]*/cortland-agent-status\)'\{0,1\} edit-gate grok\".*|\1|p" "$HOME/.grok/hooks/cortland.json" 2>/dev/null | command head -n 1)"
    [ -x "$helper" ] && "$helper" gate-installed grok </dev/null >/dev/null 2>&1
}
)SH";

const char* kWrappers = R"SH(
# Resolve the approval mode at agent launch, not pane launch. Preferences writes
# one data-only word atomically; the env value is a fallback if it is unreadable.
__cortland_approval_mode() {
    local mode="$CORTLAND_APPROVAL_MODE"
    if [[ -n "$CORTLAND_APPROVAL_MODE_FILE" && -r "$CORTLAND_APPROVAL_MODE_FILE" ]]; then
        IFS= read -r mode < "$CORTLAND_APPROVAL_MODE_FILE"
    fi
    printf '%s' "${mode:-ask}"
}

# Apply Cortland's provider-neutral mode only inside Cortland. Explicit caller
# flags always win, so one-off agent launches remain possible.
# Claude Code's own default permission mode is now auto, so ask has to pass
# --permission-mode default explicitly.
claude() {
    local arg mode
    # Claude's background session commands go through as typed: with any flag
    # before it, `claude stop <id>` is a prompt that starts a new session. Only
    # the first argument counts. Keep the list the same in all three launchers:
    # here, kClaudeShim and kClaudeRemoteShim.
    case "${1-}" in
        attach|logs|stop|kill|rm|respawn) command claude "$@"; return ;;
    esac
    for arg in "$@"; do
        case "$arg" in
            --permission-mode|--permission-mode=*) command claude "$@"; return ;;
        esac
    done
    mode="$(__cortland_approval_mode)"
    case "$mode" in
        auto) command claude --permission-mode acceptEdits "$@" ;;
        review) command claude --permission-mode auto "$@" ;;
        bypass) command claude --permission-mode bypassPermissions "$@" ;;
        *) command claude --permission-mode default "$@" ;;
    esac
}

# The pane's proof folder, the one place outside the project Codex may write
# without asking. The variable alone isn't trusted: Cortland says which folder
# it gave the pane, and only while that's still a real folder, not a link.
# Empty when they differ, there's no answer, or it can't go in a TOML string.
__cortland_proof_dir() {
    local assigned
    [[ -n "$CORTLAND_PROOF_DIR" ]] || return 0
    assigned="$(command cortland-ctl proof-dir 2>/dev/null)" || return 0
    [[ "$assigned" == "$CORTLAND_PROOF_DIR" ]] || return 0
    case "$assigned" in
        *[\"\\[:cntrl:]]*) ;;
        /*) printf '%s' "$assigned" ;;
    esac
}

# In ask mode Codex's sandbox is read-only and takes no extra folders, so the
# proof folder comes from a permission profile: everything read-only but that.
# A Codex without profiles goes by sandbox_mode: read-only, as before.
codex() {
    local arg prev mode proof
    prev=""
    for arg in "$@"; do
        case "$arg" in
            --sandbox|--sandbox=*|-s|-s=*|--ask-for-approval|--ask-for-approval=*|-a|-a=*|--full-auto|--yolo|--dangerously-bypass-approvals-and-sandbox|-c=approvals_reviewer=*|--config=approvals_reviewer=*)
                command codex "$@"; return ;;
            # Bare `approvals_reviewer=...` is a caller's own reviewer only as the
            # value of a preceding -c/--config; anywhere else it is prose.
            approvals_reviewer=*)
                case "$prev" in
                    -c|--config) command codex "$@"; return ;;
                esac ;;
        esac
        prev="$arg"
    done
    mode="$(__cortland_approval_mode)"
    proof="$(__cortland_proof_dir)"
    if [[ -n "$proof" ]]; then
        case "$mode" in
            auto|review) set -- --add-dir "$proof" "$@" ;;
            bypass) ;;
            *) CORTLAND_ACTIVE_APPROVAL_REVIEWER=user command codex -c 'sandbox_mode="read-only"' -c 'default_permissions="cortland-ask"' -c "permissions.cortland-ask.filesystem={\":root\"=\"read\",\"$proof\"=\"write\"}" --ask-for-approval on-request -c approvals_reviewer=user "$@"
                return ;;
        esac
    fi
    # CORTLAND_ACTIVE_APPROVAL_REVIEWER names whoever answers this session's
    # approval requests, for the status hooks Codex spawns: the auto-reviewer
    # answers without the human typing, so its PermissionRequest is not a cue to
    # report "needs input".
    case "$mode" in
        auto) CORTLAND_ACTIVE_APPROVAL_REVIEWER=user command codex --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
        review) CORTLAND_ACTIVE_APPROVAL_REVIEWER=auto_review command codex --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=auto_review "$@" ;;
        bypass) CORTLAND_ACTIVE_APPROVAL_REVIEWER=user command codex --sandbox danger-full-access --ask-for-approval never "$@" ;;
        *) CORTLAND_ACTIVE_APPROVAL_REVIEWER=user command codex --sandbox read-only --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
    esac
}

# agy's out-of-the-box mode is its own Auto (an AI reviewer), so ask has to
# choose Default explicitly; it has no --mode value, only the setting.
agy() {
    local arg mode
    __cortland_agy_elsewhere "$@" && return 1
    for arg in "$@"; do
        case "$arg" in
            --mode|--mode=*|--dangerously-skip-permissions|--settings|--settings=*) command agy "$@"; return ;;
        esac
    done
    mode="$(__cortland_approval_mode)"
    case "$mode" in
        auto) command agy --mode accept-edits "$@" ;;
        review) command agy --mode auto "$@" ;;
        bypass) command agy --dangerously-skip-permissions "$@" ;;
        *) command agy --settings '{"agentMode":""}' "$@" ;;
    esac
}

# Grok asks before edits even in its acceptEdits mode, and after a hook allows
# one, so only `--allow Edit` stops it. In ask mode that leaves the asking to
# Cortland's gate, which the variable tells never to stay silent: without the
# gate, Grok asks by itself. The variable is emptied elsewhere, as this may run
# inside another Grok. Keep the list of subcommands the same in kGrokShim.
grok() {
    local arg mode
    __cortland_grok_elsewhere "$@" && return 1
    case "${1-}" in
        agent|clone|completions|dashboard|doctor|du|disk-usage|export|help|inspect|leader|login|logout|mcp|memory|models|plugin|sessions|setup|trace|update|usage|version|v|worker|worktree|wrap)
            command grok "$@"; return ;;
    esac
    for arg in "$@"; do
        case "$arg" in
            --permission-mode|--permission-mode=*|--always-approve|--yolo) command grok "$@"; return ;;
        esac
    done
    mode="$(__cortland_approval_mode)"
    case "$mode" in
        auto) CORTLAND_GROK_EDIT_GATE= command grok --permission-mode default --allow Edit "$@" ;;
        review) CORTLAND_GROK_EDIT_GATE= command grok --permission-mode auto "$@" ;;
        bypass) CORTLAND_GROK_EDIT_GATE= command grok --always-approve "$@" ;;
        *)
            if __cortland_grok_gate; then
                CORTLAND_GROK_EDIT_GATE=ask command grok --permission-mode default --allow Edit "$@"
            else
                CORTLAND_GROK_EDIT_GATE= command grok --permission-mode default "$@"
            fi ;;
    esac
}
)SH";

const char* kBash = R"SH(# Cortland shell integration (bash)
# Emits OSC 7 (working directory) and OSC 133 (prompt/command marks).
# Safe to source from any terminal; it only activates inside Cortland.

[[ "$TERM_PROGRAM" != "Cortland" ]] && return
[[ -n "$CORTLAND_SHELL_INTEGRATION_ACTIVE" ]] && return
CORTLAND_SHELL_INTEGRATION_ACTIVE=1

# OSC 7 carries a URL, so the path is percent-encoded: a space, '#', '?',
# '%' or a non-ASCII name would otherwise be read as something else. Byte by
# byte (LC_ALL=C), and only when the path needs it.
__cortland_urlencode() {
    local LC_ALL=C s="$1" out="" c i
    if [[ "$s" != *[!a-zA-Z0-9/._~-]* ]]; then
        printf '%s' "$s"
        return
    fi
    for (( i = 0; i < ${#s}; i++ )); do
        c="${s:i:1}"
        case "$c" in
            [a-zA-Z0-9/._~-]) out+="$c" ;;
            *) printf -v c '%%%02X' "'$c"; out+="$c" ;;
        esac
    done
    printf '%s' "$out"
}

__cortland_report_cwd() {
    printf '\e]7;file://%s%s\e\\' "${HOSTNAME:-localhost}" "$(__cortland_urlencode "$PWD")"
}

# Command start goes through PS0 (bash 4.4+), which bash expands after reading
# a command line and before running it. Unlike a DEBUG trap it can't clobber
# one a prompt framework such as Starship already installed. The arithmetic
# in the array subscript runs in the shell itself (only the $(...) part runs
# in a subshell), so it records that a command ran, whatever the history
# settings keep; it expands to nothing.
__cortland_ps0() {
    local line
    line="$(HISTTIMEFORMAT= builtin history 1)"
    line="${line#*[0-9]  }"
    printf '\e]133;C;%s\e\\' "$(printf '%s' "$line" | base64 | tr -d '\n')"
}

__cortland_precmd() {
    local exit_code=$?
    if [[ -n "$__cortland_ran" ]]; then
        unset __cortland_ran
        printf '\e]133;D;%s\e\\' "$exit_code"
    fi
    __cortland_report_cwd
    # Reset kitty keyboard-protocol flags at every prompt. A TUI that dies
    # without popping its flags (dropped SSH session, crashed agent CLI)
    # would otherwise leave the pane emitting CSI-u sequences bash can't read.
    printf '\e[=0;1u'
    printf '\e]133;A\e\\'
    return $exit_code
}

PS0="${PS0}\${__cortland_noop[__cortland_ran=1]}\$(__cortland_ps0)"
# Run first, so it sees the command's exit status, and keep whatever the
# prompt framework already registered, whether PROMPT_COMMAND is a string or
# (bash 5.1+) an array.
if [[ "$(declare -p PROMPT_COMMAND 2>/dev/null)" == "declare -a"* ]]; then
    PROMPT_COMMAND=(__cortland_precmd "${PROMPT_COMMAND[@]}")
else
    PROMPT_COMMAND="__cortland_precmd${PROMPT_COMMAND:+;$PROMPT_COMMAND}"
fi
)SH";

const char* kZsh = R"SH(# Cortland shell integration (zsh)
# Emits OSC 7 (working directory) and OSC 133 (prompt/command marks).
# Safe to source from any terminal; it only activates inside Cortland.

[[ "$TERM_PROGRAM" != "Cortland" ]] && return
[[ -n "$CORTLAND_SHELL_INTEGRATION_ACTIVE" ]] && return
typeset -g CORTLAND_SHELL_INTEGRATION_ACTIVE=1

# OSC 7 carries a URL, so the path is percent-encoded (see the bash note),
# byte by byte, and only when the path needs it.
__cortland_urlencode() {
    emulate -L zsh
    setopt no_multibyte
    local LC_ALL=C s="$1" out="" c hex
    local -i i
    if [[ "$s" != *[^a-zA-Z0-9/._~-]* ]]; then
        printf '%s' "$s"
        return
    fi
    for (( i = 1; i <= ${#s}; i++ )); do
        c="${s[i]}"
        case "$c" in
            [a-zA-Z0-9/._~-]) out+="$c" ;;
            *) printf -v hex '%%%02X' $(( #c & 255 )); out+="$hex" ;;
        esac
    done
    printf '%s' "$out"
}

__cortland_report_cwd() {
    printf '\e]7;file://%s%s\e\\' "${HOST:-localhost}" "$(__cortland_urlencode "$PWD")"
}

__cortland_preexec() {
    typeset -g __CORTLAND_COMMAND_RAN=1
    # Carry the command line, base64-encoded, in the C mark so Cortland can
    # report it in command records without re-scraping the prompt.
    printf '\e]133;C;%s\e\\' "$(printf '%s' "$1" | base64 | tr -d '\n')"
}

__cortland_precmd() {
    local exit_code=$?
    if [[ -n "$__CORTLAND_COMMAND_RAN" ]]; then
        unset __CORTLAND_COMMAND_RAN
        printf '\e]133;D;%s\e\\' "$exit_code"
    fi
    __cortland_report_cwd
    # Reset kitty keyboard-protocol flags at every prompt (see the bash note).
    printf '\e[=0;1u'
    printf '\e]133;A\e\\'
}

autoload -Uz add-zsh-hook
add-zsh-hook precmd __cortland_precmd
add-zsh-hook preexec __cortland_preexec
add-zsh-hook chpwd __cortland_report_cwd
)SH";

// bash --rcfile: the user's ~/.bashrc first, exactly as bash would load it,
// then the integration.
const char* kBashRc = R"SH(# Cortland: loads your ~/.bashrc, then Cortland's shell integration.
[ -f "$HOME/.bashrc" ] && . "$HOME/.bashrc"
. "$HOME/.config/cortland/shell-integration/cortland.bash"
)SH";

// zsh reads $ZDOTDIR/.zshenv first. This one puts the user's ZDOTDIR back, so
// zsh goes on to load their .zprofile/.zshrc as usual, and loads the
// integration for interactive shells.
const char* kZshEnv = R"SH(# Cortland: restores your ZDOTDIR, then loads your .zshenv.
if [[ -n "$CORTLAND_USER_ZDOTDIR" ]]; then
    ZDOTDIR="$CORTLAND_USER_ZDOTDIR"
else
    unset ZDOTDIR
fi
unset CORTLAND_USER_ZDOTDIR
[[ -f "${ZDOTDIR:-$HOME}/.zshenv" ]] && source "${ZDOTDIR:-$HOME}/.zshenv"
[[ -o interactive ]] && source "$HOME/.config/cortland/shell-integration/cortland.zsh"
)SH";

const char* kShimPreamble = R"SH(
shim_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
new_path=
old_ifs=$IFS
IFS=:
for dir in $PATH; do
    phys=$(CDPATH= cd -- "$dir" 2>/dev/null && pwd)
    [ "$phys" = "$shim_dir" ] && continue
    new_path="${new_path:+$new_path:}$dir"
done
IFS=$old_ifs
PATH=$new_path
export PATH

mode="$CORTLAND_APPROVAL_MODE"
if [ -n "$CORTLAND_APPROVAL_MODE_FILE" ] && [ -r "$CORTLAND_APPROVAL_MODE_FILE" ]; then
    IFS= read -r mode < "$CORTLAND_APPROVAL_MODE_FILE"
fi
)SH";

const char* kClaudeShim = R"SH(
# Claude's background session commands go through as typed: with any flag
# before it, `claude stop <id>` is a prompt that starts a new session. Only
# the first argument counts. Keep the list the same in all three launchers:
# here, the claude function in kWrappers and kClaudeRemoteShim.
case "${1-}" in
    attach|logs|stop|kill|rm|respawn) exec claude "$@" ;;
esac

for arg in "$@"; do
    case "$arg" in
        --permission-mode|--permission-mode=*) exec claude "$@" ;;
    esac
done

case "$mode" in
    auto) exec claude --permission-mode acceptEdits "$@" ;;
    review) exec claude --permission-mode auto "$@" ;;
    bypass) exec claude --permission-mode bypassPermissions "$@" ;;
    *) exec claude --permission-mode default "$@" ;;
esac
)SH";

const char* kCodexShim = R"SH(
prev=""
for arg in "$@"; do
    case "$arg" in
        --sandbox|--sandbox=*|-s|-s=*|--ask-for-approval|--ask-for-approval=*|-a|-a=*|--full-auto|--yolo|--dangerously-bypass-approvals-and-sandbox|-c=approvals_reviewer=*|--config=approvals_reviewer=*)
            exec codex "$@" ;;
        approvals_reviewer=*)
            case "$prev" in
                -c|--config) exec codex "$@" ;;
            esac ;;
    esac
    prev="$arg"
done
)SH";

// The same proof folder rules as the codex() wrapper's (kWrappers). Sets
// $proof.
const char* kCodexProof = R"SH(
proof=
if [ -n "$CORTLAND_PROOF_DIR" ]; then
    # A remote host's is beside this shim, which is off PATH by now.
    ctl=cortland-ctl
    [ -x "$shim_dir/cortland-ctl" ] && ctl=$shim_dir/cortland-ctl
    assigned=$("$ctl" proof-dir 2>/dev/null) || assigned=
    if [ "$assigned" = "$CORTLAND_PROOF_DIR" ]; then
        case "$assigned" in
            *[\"\\[:cntrl:]]*) ;;
            /*) proof=$assigned ;;
        esac
    fi
fi
)SH";

const char* kCodexShimRun = R"SH(
if [ -n "$proof" ]; then
    case "$mode" in
        auto|review) set -- --add-dir "$proof" "$@" ;;
        bypass) ;;
        *) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
            exec codex -c 'sandbox_mode="read-only"' -c 'default_permissions="cortland-ask"' \
                -c "permissions.cortland-ask.filesystem={\":root\"=\"read\",\"$proof\"=\"write\"}" \
                --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
    esac
fi

case "$mode" in
    auto) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
        exec codex --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
    review) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=auto_review
        exec codex --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=auto_review "$@" ;;
    bypass) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
        exec codex --sandbox danger-full-access --ask-for-approval never "$@" ;;
    *) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
        exec codex --sandbox read-only --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
esac
)SH";

const char* kAgyShim = R"SH(
__cortland_agy_elsewhere "$@" && exit 1
for arg in "$@"; do
    case "$arg" in
        --mode|--mode=*|--dangerously-skip-permissions|--settings|--settings=*) exec agy "$@" ;;
    esac
done

case "$mode" in
    auto) exec agy --mode accept-edits "$@" ;;
    review) exec agy --mode auto "$@" ;;
    bypass) exec agy --dangerously-skip-permissions "$@" ;;
    *) exec agy --settings '{"agentMode":""}' "$@" ;;
esac
)SH";

// The same rules as the grok() wrapper's (kWrappers).
const char* kGrokShim = R"SH(
__cortland_grok_elsewhere "$@" && exit 1
case "${1-}" in
    agent|clone|completions|dashboard|doctor|du|disk-usage|export|help|inspect|leader|login|logout|mcp|memory|models|plugin|sessions|setup|trace|update|usage|version|v|worker|worktree|wrap)
        exec grok "$@" ;;
esac
for arg in "$@"; do
    case "$arg" in
        --permission-mode|--permission-mode=*|--always-approve|--yolo) exec grok "$@" ;;
    esac
done

export CORTLAND_GROK_EDIT_GATE=
case "$mode" in
    auto) exec grok --permission-mode default --allow Edit "$@" ;;
    review) exec grok --permission-mode auto "$@" ;;
    bypass) exec grok --always-approve "$@" ;;
esac
if __cortland_grok_gate; then
    CORTLAND_GROK_EDIT_GATE=ask
    exec grok --permission-mode default --allow Edit "$@"
fi
exec grok --permission-mode default "$@"
)SH";

const char* kRemotePathPrepend = R"SH(
# Remote-managed panes put Cortland's shims first on PATH so interactive
# `claude`/`codex`/`agy`/`grok` invocations pick up per-launch hooks without touching
# host agent configs or shell rc files.
if [[ -n "$CORTLAND_SHIM_DIR" ]]; then
    case ":$PATH:" in
        ":$CORTLAND_SHIM_DIR:"*) ;;
        *) PATH="$CORTLAND_SHIM_DIR${PATH:+:$PATH}"; export PATH ;;
    esac
fi
)SH";

const char* kClaudeRemoteShim = R"SH(
# Claude's background session commands go through as typed: with any flag
# before it, `claude stop <id>` is a prompt that starts a new session. Only
# the first argument counts. Keep the list the same in all three launchers:
# here, the claude function in kWrappers and kClaudeShim.
case "${1-}" in
    attach|logs|stop|kill|rm|respawn) exec claude "$@" ;;
esac

has_perm=0
skip_hooks=0
for arg in "$@"; do
    case "$arg" in
        --permission-mode|--permission-mode=*) has_perm=1 ;;
        --settings|--settings=*|--bare|--safe-mode|-h|--help|-v|--version) skip_hooks=1 ;;
    esac
done

if [ "$skip_hooks" -eq 0 ]; then
    agents_dir="${CORTLAND_REMOTE_AGENTS_DIR:-$shim_dir/../agents}"
    if [ -r "$agents_dir/claude-settings.json" ] && ! grep -q 'cortland-agent-status' "$HOME/.claude/settings.json" 2>/dev/null; then
        set -- --settings "$agents_dir/claude-settings.json" "$@"
    fi
fi

if [ "$has_perm" -eq 0 ]; then
    case "$mode" in
        auto) set -- --permission-mode acceptEdits "$@" ;;
        review) set -- --permission-mode auto "$@" ;;
        bypass) set -- --permission-mode bypassPermissions "$@" ;;
        *) set -- --permission-mode default "$@" ;;
    esac
fi

exec claude "$@"
)SH";

const char* kCodexRemoteShim = R"SH(
has_approval=0
skip_hooks=0
prev=""
for arg in "$@"; do
    case "$arg" in
        --sandbox|--sandbox=*|-s|-s=*|--ask-for-approval|--ask-for-approval=*|-a|-a=*|--full-auto|--yolo|--dangerously-bypass-approvals-and-sandbox|-c=approvals_reviewer=*|--config=approvals_reviewer=*)
            has_approval=1 ;;
        approvals_reviewer=*)
            case "$prev" in
                -c|--config) has_approval=1 ;;
            esac ;;
        -h|--help|-V|--version)
            skip_hooks=1 ;;
    esac
    prev="$arg"
done

if [ "$skip_hooks" -eq 0 ]; then
    agents_dir="${CORTLAND_REMOTE_AGENTS_DIR:-$shim_dir/../agents}"
    if [ -r "$agents_dir/codex-hooks.sh" ] && ! grep -q 'cortland-agent-status' "$HOME/.codex/config.toml" 2>/dev/null; then
        . "$agents_dir/codex-hooks.sh"
    fi
fi

if [ "$has_approval" -eq 0 ]; then
    case "$mode" in
        auto|review) [ -z "$proof" ] || set -- --add-dir "$proof" "$@" ;;
    esac
    case "$mode" in
        auto) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
            set -- --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=user "$@" ;;
        review) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=auto_review
            set -- --sandbox workspace-write --ask-for-approval on-request -c approvals_reviewer=auto_review "$@" ;;
        bypass) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
            set -- --sandbox danger-full-access --ask-for-approval never "$@" ;;
        *) export CORTLAND_ACTIVE_APPROVAL_REVIEWER=user
            set -- --ask-for-approval on-request -c approvals_reviewer=user "$@"
            if [ -n "$proof" ]; then
                set -- -c 'sandbox_mode="read-only"' -c 'default_permissions="cortland-ask"' \
                    -c "permissions.cortland-ask.filesystem={\":root\"=\"read\",\"$proof\"=\"write\"}" "$@"
            else
                set -- --sandbox read-only "$@"
            fi ;;
    esac
fi

exec codex "$@"
)SH";

// Mounted over xdg-open in sandboxed panes, and their BROWSER (linkOpener()).
const char* kLinkOpener = R"SH(#!/bin/sh
# Cortland: written and refreshed at launch. A sandboxed pane has no browser and
# no desktop to ask for one, so Cortland opens its web links.
if [ $# -eq 1 ]; then
    case "$1" in
        [Hh][Tt][Tt][Pp]://*|[Hh][Tt][Tt][Pp][Ss]://*)
            # A remote host's is beside the worker shims.
            ctl=cortland-ctl
            [ -x "$CORTLAND_SHIM_DIR/cortland-ctl" ] && ctl=$CORTLAND_SHIM_DIR/cortland-ctl
            command -v "$ctl" >/dev/null || { echo "xdg-open: cortland-ctl: command not found" >&2; exit 127; }
            exec "$ctl" open-url "$1" ;;
    esac
fi
echo "xdg-open: a sandboxed pane can open only web links (http and https). Open anything else from an ordinary pane." >&2
exit 1
)SH";

bool writeFile(const QString& path, const QString& contents, bool executable = false) {
    QFile existing(path);
    if (existing.open(QIODevice::ReadOnly) && existing.readAll() == contents.toUtf8()) return true;
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write(contents.toUtf8());
    if (!f.commit()) return false;
    if (executable)
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner | QFile::ReadGroup |
                                        QFile::ExeGroup | QFile::ReadOther | QFile::ExeOther);
    return true;
}

QString shim(const char* name, const QByteArray& body) {
    return QStringLiteral("#!/bin/sh\n# Cortland worker shim (%1): written and refreshed by Cortland at launch.\n"
                          "# Worker panes prepend this directory to PATH so `%1` picks up the pane's\n"
                          "# approval mode even when a wrapper (e.g. `sh -c 'exec %1 ...'`) hides it\n"
                          "# from Cortland's argv injection.\n")
               .arg(QString::fromLatin1(name)) +
           QString::fromUtf8(kShimPreamble) + QString::fromUtf8(body);
}

void ensureSymlink(const QString& linkPath, const QString& targetPath) {
    const QFileInfo info(linkPath);
    if (info.isSymLink() && info.symLinkTarget() == targetPath) return;
    const QString tmp = linkPath + QStringLiteral(".tmp.") + QString::number(::getpid());
    QFile::remove(tmp);
    if (::symlink(QFile::encodeName(targetPath).constData(), QFile::encodeName(tmp).constData()) == 0) {
        if (::rename(QFile::encodeName(tmp).constData(), QFile::encodeName(linkPath).constData()) != 0) {
            QFile::remove(tmp);
        }
    }
}

QString g_baseDirectoryOverride;
bool g_remoteManagedMode = false;
QString g_remoteHelperDir;

QString shellSingleQuote(const QString& s) {
    QString out = s;
    out.replace(QLatin1Char('\''), QStringLiteral("'\\''"));
    return QLatin1Char('\'') + out + QLatin1Char('\'');
}

QString bashRcScript(const QString& dir) {
    if (g_baseDirectoryOverride.isEmpty()) return QString::fromUtf8(kBashRc);
    return QStringLiteral("# Cortland: loads your ~/.bashrc, then Cortland's shell integration.\n"
                          "[ -f \"$HOME/.bashrc\" ] && . \"$HOME/.bashrc\"\n"
                          ". %1\n")
        .arg(shellSingleQuote(dir + QStringLiteral("/cortland.bash")));
}

QString zshEnvScript(const QString& dir) {
    if (g_baseDirectoryOverride.isEmpty()) return QString::fromUtf8(kZshEnv);
    return QStringLiteral("# Cortland: restores your ZDOTDIR, then loads your .zshenv.\n"
                          "if [[ -n \"$CORTLAND_USER_ZDOTDIR\" ]]; then\n"
                          "    ZDOTDIR=\"$CORTLAND_USER_ZDOTDIR\"\n"
                          "else\n"
                          "    unset ZDOTDIR\n"
                          "fi\n"
                          "unset CORTLAND_USER_ZDOTDIR\n"
                          "[[ -f \"${ZDOTDIR:-$HOME}/.zshenv\" ]] && source \"${ZDOTDIR:-$HOME}/.zshenv\"\n"
                          "[[ -o interactive ]] && source %1\n")
        .arg(shellSingleQuote(dir + QStringLiteral("/cortland.zsh")));
}

} // namespace

QString baseDirectory() {
    if (!g_baseDirectoryOverride.isEmpty()) return g_baseDirectoryOverride;
    return QDir::homePath() + QStringLiteral("/.config/cortland");
}

void setBaseDirectory(const QString& dir) {
    g_baseDirectoryOverride = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
}

bool remoteManagedMode() { return g_remoteManagedMode; }

void setRemoteManagedMode(bool on, const QString& helperDir) {
    g_remoteManagedMode = on;
    g_remoteHelperDir = (on && !helperDir.isEmpty()) ? QDir::cleanPath(helperDir) : QString();
}

QString directory() { return baseDirectory() + QStringLiteral("/shell-integration"); }
QString shimDirectory() { return baseDirectory() + QStringLiteral("/shims"); }
QString agentsDirectory() { return baseDirectory() + QStringLiteral("/agents"); }

QString linkOpener() { return directory() + QStringLiteral("/xdg-open"); }

QString bashScript() {
    QString out = QString::fromUtf8(kBash) + QString::fromUtf8(kAgyElsewhere) + QString::fromUtf8(kGrokElsewhere) +
                  QString::fromUtf8(kGrokGate) + QString::fromUtf8(kWrappers);
    if (g_remoteManagedMode) out += QString::fromUtf8(kRemotePathPrepend);
    return out;
}

QString zshScript() {
    QString out = QString::fromUtf8(kZsh) + QString::fromUtf8(kAgyElsewhere) + QString::fromUtf8(kGrokElsewhere) +
                  QString::fromUtf8(kGrokGate) + QString::fromUtf8(kWrappers);
    if (g_remoteManagedMode) out += QString::fromUtf8(kRemotePathPrepend);
    return out;
}

void install() {
    const QString dir = directory();
    QDir().mkpath(dir + "/zsh");
    writeFile(dir + "/cortland.bash", bashScript());
    writeFile(dir + "/cortland.zsh", zshScript());
    writeFile(dir + "/bashrc", bashRcScript(dir));
    writeFile(dir + "/zsh/.zshenv", zshEnvScript(dir));
    writeFile(linkOpener(), QString::fromUtf8(kLinkOpener), true);
    QDir().mkpath(shimDirectory());
    writeFile(shimDirectory() + "/claude", shim("claude", g_remoteManagedMode ? kClaudeRemoteShim : kClaudeShim), true);
    writeFile(shimDirectory() + "/codex", shim("codex", g_remoteManagedMode ? QByteArray(kCodexProof) + kCodexRemoteShim
                                                               : QByteArray(kCodexShim) + kCodexProof + kCodexShimRun), true);
    writeFile(shimDirectory() + "/agy", shim("agy", QByteArray(kAgyElsewhere) + kAgyShim), true);
    writeFile(shimDirectory() + "/grok", shim("grok", QByteArray(kGrokElsewhere) + kGrokGate + kGrokShim), true);
    if (g_remoteManagedMode && !g_remoteHelperDir.isEmpty()) {
        QDir().mkpath(agentsDirectory());
        writeFile(agentsDirectory() + QStringLiteral("/claude-settings.json"),
                  QString::fromUtf8(agenthooks::claudeSettingsJson(g_remoteHelperDir)));
        writeFile(agentsDirectory() + QStringLiteral("/codex-hooks.sh"),
                  agenthooks::codexHooksShellSnippet(g_remoteHelperDir));
        const QString ctl = QStringLiteral("cortland-ctl");
        const QString target = g_remoteHelperDir + QLatin1Char('/') + ctl;
        if (QFileInfo::exists(target)) {
            ensureSymlink(shimDirectory() + QLatin1Char('/') + ctl, target);
        }
    }
}

void prepare(const QString& program, QStringList& args, QStringList& environment) {
    if (!args.isEmpty()) return;  // the person chose their own arguments
    const QString name = QFileInfo(program).fileName();
    if (name == "bash") {
        args << "--rcfile" << directory() + "/bashrc";
    } else if (name == "zsh") {
        environment << "CORTLAND_USER_ZDOTDIR=" + qEnvironmentVariable("ZDOTDIR");
        environment << "ZDOTDIR=" + directory() + "/zsh";
    }
}

} // namespace shellintegration
