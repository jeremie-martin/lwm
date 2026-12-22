# IPC

This is the contract for scripts and panels that drive LWM. For interactive use,
`lwmctl --help` and command-specific help list commands without connecting.
[README.md](README.md) covers installation and startup.

```sh
lwmctl window fullscreen                         # actions are silent on success
lwmctl state | jq .windows.focused               # queries print one value
lwmctl watch | jq --unbuffered -r '.windows.focused'   # the state now and on change
```

## Transport

IPC runs over X screen 0 of the display named by `DISPLAY`; nonzero screen selectors
are rejected by both LWM and `lwmctl`. There is no separate socket. Anything
that can open the display can command LWM, which matches what such a client can
already do through EWMH and XTEST.

The running LWM owns the ICCCM `WM_S0` selection with a window whose `_NET_WM_NAME` is
`lwm`, set before it claims the screen. A command is UTF-8 text in the
`_LWM_COMMAND` property of a window the caller owns, announced to the selection owner
window by a `_LWM_COMMAND` ClientMessage (format 32, `data.l[0]` = that window, sent
with an empty event mask). LWM reads the property, deleting it when it has the
expected `UTF8_STRING` type and size, executes the command,
completes the operation, and then writes one UTF-8 reply into `_LWM_REPLY` on the same
window:

- `ok`
- `ok VALUE`
- `error MESSAGE`

The reply follows the operation's effects on LWM's own connection, so the X server has
applied them before the caller can observe the reply. Commands execute in the order
LWM receives their messages, interleaved with other X events. Requests must be shorter
than 4096 bytes; anything else gets `error request too large` or `error request must be
UTF-8 text`. A reply or state too large for one X request is refused (`error response
too large`) or left unpublished, with a warning in the log.

`lwmctl` performs this exchange from a private window. Actions reply `ok` and print
nothing; queries reply `ok VALUE` and print `VALUE`. Errors print to stderr with exit
status 1: `lwm is not running` when no WM, or a WM other than LWM, owns the screen, `lwm exited before replying`
when the owner window disappears while waiting, and a timeout after `--timeout MS`
(1–600000, default 2000). The timeout bounds waiting for LWM; like any X client,
`lwmctl` also waits while another client grabs the server. A timeout or exit leaves the outcome unknown, because LWM
may have executed the command; do not retry toggles blindly.

`lwmctl --help` and command-specific help (for example `lwmctl workspace --help`) print
to stdout without connecting; an unknown help group returns status 1. Usage errors
print to stderr and return 1 without connecting. Use `--` before arguments that
resemble options. lwmctl joins its arguments with spaces, so `lwmctl window fullscreen`
and `lwmctl 'window fullscreen'` are the same command; whitespace runs inside a name
or path are kept only when quoted.

## Commands

Queries read current state. Mutating commands are also accepted verbatim in a
key binding, for example `"super+f" = "window fullscreen"`; both use one parser and
executor. Queries cannot be bound. `lwmctl watch` is not a command sent to LWM; it
reads the published state directly (see [Watching state](#watching-state)). Bindings
launch processes from argv lists; IPC callers can launch processes themselves. Command
text may not contain line breaks or NUL, even at its ends. Commands requiring an active window return
`error no active window` when none is selected. Relative monitor/workspace commands
target the focused monitor; indices are zero-based.
Switching to the current workspace and moving a window to its current placement
succeed without changing focus or workspace history. Invalid destinations return
an error without changing state.

Commands name their object first: `window`, `workspace`, `monitor`, `layout`,
`ratio`, `scratchpad`, `config`. `next` and `prev` step through monitors, workspaces,
tiles and recently used windows alike. Window IDs are decimal or `0x` hexadecimal.

Consecutive `window focus next` / `window focus prev` commands retain their starting recent-use
order, including sticky windows, and skip ineligible clients. Activation or a changed
monitor/workspace or active window starts a fresh traversal; windows mapped meanwhile
join the next one.
Cycling fails when no window is eligible.

| Command | Result |
| --- | --- |
| `state` | consistent combined state snapshot as JSON |
| `version` | LWM version; also tells scripts that LWM is running |
| `config reload` | reload the configured file |
| `restart` | exec-restart the current binary |
| `exec PATH` | restart with another binary |
| `layout set master-stack` | set the current workspace layout |
| `layout set monocle` | set the current workspace layout |
| `ratio set VALUE` | set the current workspace's root split ratio |
| `ratio reset` | clear all split ratios on the current workspace |
| `ratio adjust DELTA` | adjust the current workspace's root split ratio |
| `workspace switch N` | switch to zero-based workspace `N` |
| `workspace next` / `workspace prev` | switch with wraparound |
| `workspace toggle` | switch back to the previous workspace |
| `workspace list` | workspace state as JSON |
| `monitor focus next` / `monitor focus prev` | focus the adjacent monitor |
| `window focus ID` | focus a window, switching workspace if needed |
| `window focus next` / `window focus prev` | cycle eligible windows in recent-use order |
| `window attention ID` | mark a managed window urgent unless it is active |
| `window list` | tiled and floating client state as JSON |
| `window close` | ask the active window to close; closing it again while it is still open kills its client |
| `window fullscreen` / `window float` | toggle fullscreen or floating on the active window |
| `window swap next` / `window swap prev` | swap the selected workspace tile with its neighbor; in monocle, focus the neighbor instead; no-op if unavailable |
| `window to-workspace N` | move the active window to workspace `N` of its monitor |
| `window to-monitor next` / `window to-monitor prev` | move the active window to the adjacent monitor |
| `scratchpad stash` | dismiss the active window; one without a scratchpad name goes on top of the generic pool |
| `scratchpad cycle` | cycle the generic pool |
| `scratchpad toggle NAME` | summon, dismiss, or launch a named scratchpad |
| `scratchpad list` | named and generic scratchpad state as JSON |

A restart requested while LWM is already stopping fails with `lwm is stopping`;
losing the screen to another window manager turns a pending restart into an exit.
Restart keeps LWM's X connection open across exec and names it in `LWM_RESTART_FD`;
a binary run by `exec PATH` that ignores the variable keeps that idle connection
until it exits.
Reload and restart clamp stored ratios on every workspace to the current bounds.
Ratio values must be finite numbers with no trailing characters. `ratio set` rejects
values outside `[min_ratio, 1 - min_ratio]` from the active configuration; `ratio
adjust` clamps to that range.

Toggling a name without a window takes the most recently used open window that matches it,
and launches its command only when there is none. A definite exec failure is logged and
can be retried at once. Successful exec does not guarantee a matching window: toggles
within 5 seconds of a launch keep waiting, so a held key launches once, and later ones
launch again. A late matching window is still summoned. Unknown names are rejected.
Declared names must survive command parsing unchanged: no leading/trailing whitespace, line breaks or NUL, and
the longest name-bearing command must remain shorter than 4096 bytes.

Summoning relocates a window, with its dialogs, to the focused monitor's current workspace;
named clients float at their configured size and pooled clients keep their mode and offset.
It shows over a window that is already fullscreen, until something becomes fullscreen
later. Dismissing hides a window and its dialogs. Cycling summons an invisible or remote
pool target and focuses an inactive local one; an active local target is dismissed and
rotated to the front before the next is summoned, so a one-window pool toggles.

## JSON results

Public JSON always contains valid text: Unicode is escaped, and invalid bytes in
X metadata (including legacy STRING titles or a truncated UTF-8 sequence) become
U+FFFD. This display conversion does not alter the model or private restart data.

`workspace list` returns:

```json
{
  "focused_monitor": 0,
  "monitors": [{
    "index": 0,
    "name": "HDMI-0",
    "current_workspace": 0,
    "workspaces": [{
      "index": 0,
      "name": "1",
      "current": true,
      "layout": "master-stack",
      "ratio": 0.5
    }]
  }]
}
```

`window list` excludes docks and desktops and returns:

```json
{
  "focused": 123456,
  "windows": [{
    "id": 123456,
    "monitor": 0,
    "workspace": 0,
    "kind": "tiled",
    "class": "XTerm",
    "instance": "xterm",
    "title": "shell",
    "focused": true,
    "fullscreen": false,
    "urgent": false,
    "sticky": false,
    "iconic": false
  }]
}
```

`ratio` is the workspace's root split ratio; `window list` gives each workspace's
windows.

`scratchpad list` returns:

```json
{
  "named": [{"name": "terminal", "window": 123456, "pending": false}],
  "pool": [234567]
}
```

A named entry uses `window: 0` when it has not claimed a window. The pool array is
ordered by recall rotation, with its current target last.

All window values are X11 window IDs. Monitor and workspace indices are zero-based
runtime indices; none of these identifiers are persistent.

## Watching state

`state` returns one snapshot containing `workspaces`, `windows`, and `scratchpads`, with
exactly the shapes of the corresponding list commands above.

`lwmctl watch` prints the same snapshot as one JSON line, then a new line whenever it
changes, and runs until interrupted. It is the interface for panels and scripts:

```sh
lwmctl watch | jq --unbuffered -r '.windows.focused'
```

LWM publishes the snapshot as the UTF-8 `_LWM_STATE` property of its `WM_S0` owner
window after each operation completes. `watch` selects property changes before reading,
so it cannot miss a change, and it prints only a value that differs from the previous
line. Changes within one operation appear as one state; consecutive changes may
coalesce into the latest state, so a watcher sees current state, not a history.
Read-only commands and no-op actions print nothing. The state covers only the fields
above, not window geometry. Publication pauses while a pointer drag is active, so
`watch` shows the drag's outcome and any change made meanwhile when it ends; `state`
always answers with the current state.

The property dies with the WM's X connection. `watch` follows exec restart and failed-exec
recovery to the successor, which announces itself with the ICCCM `MANAGER` message, and
checks the owner's LWM identity on every attachment, and waits while no LWM owns
the screen, including while a foreign WM runs. It fails only if no LWM runs when it starts or the X
connection closes. A closed stdout pipe ends it normally.
