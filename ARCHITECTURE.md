# Architecture

LWM is a pure domain model (`State`) inside an X11 shell (`WindowManager`). The shell
does two things: it **observes** X and IPC input as plain values, and it **applies
effects** (X requests, process launches, grabs, pointer warps, IPC replies). Every
decision about windows, placement, focus, visibility and configuration belongs to
`State`. One completion step per operation projects the model onto the X server.
The event loop is single-threaded; only log delivery runs on a worker.

Configuration syntax belongs in [config.toml.example](config.toml.example).
[X11.md](X11.md) and [IPC.md](IPC.md) own externally observable protocol behavior;
[TESTING.md](TESTING.md) covers validation and the integration harness.

## Code map

Paths are relative to `src/`.

| Area | Owner |
| --- | --- |
| Startup, options, exec/recovery | `app/main.cpp`, `app/cli.*` |
| Command-line IPC client | `app/lwmctl.cpp` |
| Strict TOML input and resolved configuration | `lwm/config/` |
| Domain values: clients, fixtures, monitors, observations, requests | `lwm/core/types.hpp` |
| The model's interface | `lwm/core/state.hpp` |
| Registry, focus, client state, workspaces, configuration, topology | `lwm/core/state.cpp` |
| Roles, admission, initial placement, rules, metadata, restoration | `lwm/core/admission.cpp` |
| Decoded application and pager requests | `lwm/core/requests.cpp` |
| Layout projection and floating geometry | `lwm/core/geometry.cpp`, `floating.*`, `lwm/layout/` |
| Pointer interactions | `lwm/core/drag.cpp` |
| Named scratchpads and the pool | `lwm/core/scratchpad.cpp` |
| Pure derivations used by the model | `classification.*`, `stacking.*`, `workarea.*` |
| Command grammar and actions | `action.hpp`, `command.*` |
| X connection, atoms and their conversions, property reads | `xconnection.hpp`, `connection.*`, `xproperty.hpp` |
| Logging, snapshot codec, invariants | `log.*`, `restart.*`, `invariants.hpp` |
| Event loop, setup, startup scan, topology discovery, reload, processes, release | `lwm/wm.cpp` |
| Window observation (pipelined X reads) | `lwm/wm_observe.cpp` |
| X event translation, per-role X resources of admitted windows | `lwm/wm_events.cpp` |
| Action execution: dispatch, effects, replies | `lwm/wm_actions.cpp` |
| Completion and publication | `lwm/wm_transition.cpp` |
| IPC requests over X and state views, exec handoff | `lwm/wm_ipc.cpp`, `wm_restart.cpp` |

## The boundary

The shell never decides; it translates. Each X input becomes a call that carries
everything the model needs:

- Admission passes a `WindowObservation`: type, transient parent, class, title,
  desktop hint, `_NET_WM_STATE`, `WM_HINTS`, size hints, dock reservation
  and the server rectangle of a viewable transient parent. State uses that
  rectangle only if the parent is unmanaged after adoption.
- Protocol requests arrive decoded: `_NET_WM_STATE` as a `StateChange` and a set of
  `WindowState` values, ConfigureRequest and `_NET_MOVERESIZE_WINDOW` as a
  `GeometryRequest`, activation as its source and timestamp with the active client's
  `_NET_WM_USER_TIME`, which `State` uses only when an application request competes.
- A client's application properties are one value, `WindowProperties`, shared by the
  observation and the `Client`. A change arrives as the whole new value; `describe()`
  compares it with the old one and derives every consequence. Size hints, the urgency
  hint and dock reservations, which the client does not retain, arrive on their own.
- Topology arrives as a `Topology`: RandR monitor names and rectangles in server
  order, and the screen extent. `State` numbers monitors left to right and keeps the
  server order as the head indices of `_NET_WM_FULLSCREEN_MONITORS`.
- Button presses arrive as the window, position, button, modifiers and time; releases
  as position and button, and `State` decides which release ends a drag.
- Bindings and IPC commands share one `Action` type. `execute()` maps each action to
  a named model operation and performs only the effects the model asks for: closing
  a window, launching a process (including a scratchpad launch the model requested),
  warping the pointer, restarting, or reloading the file.

Observation is pipelined. `observe()` checks attributes, subscribes every manageable
window before reading identity, then lets `State::role()` choose the remaining reads.
Each stage costs a fixed number of round trips
per batch. One decoder per property serves admission and notifications. No X-reading callback enters
the model, and the shell does not retain a role alongside the observation.
A restart installs the predecessor's snapshot with `State::restore()` before the
scan, so the registry itself answers which windows already have a role.

The pointer grab is an effect derived from the model: the shell acquires it before a
drag starts and completion releases it once the model no longer has a drag, whether
the drag ended by release, cancellation, invalidation, reload or topology change.

## Model and ownership

`State` owns the installed `Config`. `configure()` installs an already validated
configuration, rebinds workspaces when their count changed, reconciles scratchpad
slots and reapplies every matching rule. Stored split ratios obey the current
configuration bounds: State bounds writes and reconciles every workspace during reload
and restart topology rebinding, including the unchanged-topology path.

Each monitor has an output name, geometry, and the
configured number of workspaces; a reload that changes the count rebinds like a
topology change. One workspace is current; the previous index supports toggling.
`focused_monitor` selects the target for commands and is distinct from X input focus.

The registry has two kinds of managed window:

- `Client`: a normal window with a valid monitor/workspace placement and a `ClientMode`
  variant. `TiledMode` holds an optional remembered floating rectangle; `FloatingMode`
  holds its normal rectangle, its maximized axes and an optional tile-return slot.
- `Fixture`: a dock or desktop with no placement, layout participation, or focus. A
  dock carries its observed reservation; every monitor's workarea is computed on demand
  from the current docks and the screen extent. Popup-only
  types are mapped by the shell and never registered.

Authoritative state:

| Record | Meaning |
| --- | --- |
| Client placement, mode, hiding, requested flags, preferences | User, application and rule intent; effective classification is derived |
| `Workspace::windows` | Tiled membership and layout order; each tiled client occurs exactly once |
| `Client::order` / `Fixture::order` | Registration order across both registries |
| `Client::mru_order` | Rank of the last focus, or of a later arrival by mapping or moving; zero for a window that asked for no focus |
| `user_time_` | When the user last chose a window |
| `Client::fullscreen_claim` | Fullscreen claim rank, newest highest; zero means not fullscreen |
| `active_window` | Final selected managed window, or none |
| `scratchpads_` and the pool | The only scratchpad membership records |
| `Client::summoned` | Rank among fullscreen claims of the last summoning; zero when dismissed |
| `drag_` | The current pointer interaction, if any |

Use `find()` where a window may be unmanaged; use `require()` once ownership is
established. Mutations maintain membership and claims; workareas are derived. A
revision counter advances when intent changes or an explicit effect is requested.
User-time bookkeeping is not published and does not advance it.

Visibility, fullscreen ownership, effective layer/skip values, published
`_NET_WM_STATE` values and tiled rectangles are derived. Each window's `Output`
holds its submitted property bytes and request sequences alongside geometry,
mapping, border and urgency. The root and supporting window use the same property
writer. Refused writes leave the record untouched. Withdrawal removes the entire
record and uses its final sequences to distinguish client rewrites. Caches never
drive domain decisions. LWM owns `_NET_WM_STATE`, so publishing it requires no read.

## Operations and completion

An operation is one dispatched X event (including an IPC request),
a topology pass, or the startup scan. Handlers call `State` and retain only
obligations the model cannot express: ConfigureRequest replies, property answers
owed to state requests, forwarded restacks, withdrawal of one window, and
outputs forgotten after an external write. A request can require both a property
answer and a geometry notification for its window.

`complete_transition()` orders completion:

1. Return if neither the revision nor any obligation changed.
2. `State::settle()` ends a drag whose context changed and resolves final focus,
   recency, user time and urgency. It returns whether focus was requested.
   Release the pointer if no drag remains.
3. Freeze `State`. Project each client in registration order, including a tiled
   drag preview.
4. Hide, configure and map clients; acknowledge ConfigureRequests; commit explicit
   focus; publish client and fixture properties, root properties when the revision
   changed, and stacking; withdraw removed windows, releasing LWM's grab and event
   selection.
5. One round trip, when either needs it, serves withdrawal and crossings: LWM keeps a
   withdrawn window's EWMH state or desktop if a notification shows the client
   rewrote it, and otherwise deletes them. Outside drags, it drains stale crossing
   events after visible movement or a pointer release, and those generated since a
   restack, which the pointer did not cause; flush X, thaw, and check Debug invariants.

This orders effects; it is not an atomic X transaction. Publication must not mutate
the frozen model. A ConfigureNotify mismatch forgets cached geometry without forcing
completion; a conflicting urgency hint forces reconciliation. Explicit focus reasserts
X focus, focused state and stacking even when the selected window is unchanged.
Request timestamps only arbitrate in State; X focus uses `CurrentTime`. For clients
supporting `WM_TAKE_FOCUS`, the message and direct X focus share a fresh server time,
observed by rewriting the supporting window's name; `WM_DELETE_WINDOW` close requests
and `WM_S0` acquisition use the same observation. LWM selects that window's property
events only around the rewrite, so its own publication does not echo back into the
event loop. The observation costs one round trip and defers other queued events
without dispatching them; passive clients need no timestamp observation.

The event loop waits through XCB whenever its deferred queue is empty. Each event completes its
operation; batches stop after 64 events or 2 ms so topology refreshes and connection
checks still run under load. Already-read pointer motion is coalesced up to the next
non-motion event. Crossing drains only consume events already queued and defer
unrelated ones; handlers never re-enter.
Once the loop stops, events already queued are still dispatched, with the server
grabbed until X is released, so the next manager sees every pending map and
withdrawal. Losing the screen then still turns a restart into an exit; a restart
never overrides another stop.

## Admission and topology

Roles follow identity first: a predecessor's saved fixtures keep their role and saved
clients stay clients; only newcomers choose a role from their window type.
`restore()` installs a predecessor's private intent whole: clients, fixtures, the
workspace graph, focus and scratchpad records. `adopt()` then reconciles it with the
scene: survivors take the application's current properties, fixtures their
reservations, and each newcomer reserves a registration rank. Only then is the graph
rebound to the outputs, and windows that vanished leave through the same `erase()`
as a destroyed window. `install()` builds each newcomer in place on the selected
desktop. Initial state atoms use the same add operation as subsequent requests. A
surviving client's observed fullscreen state uses idempotent assignment to preserve
claim priority.

- `admit()` handles a live map: register, place, focus when on the focused monitor
  and eligible, then claim a matching named scratchpad. An unrequested scratchpad
  match starts hidden and floating, so it neither tiles nor takes focus first.
- `adopt()` handles startup: register the whole scene (so every dock reservation
  shapes the workareas), rebind a restored graph, resolve newcomer
  placement and rule effects in parent order, then resolve floating frames against
  the completed tiled scene. Both passes visit each newcomer at most once, even with malformed
  cycles. It is the sole startup entry point, with or without a restored graph.
  The application's state decides which survivors are fullscreen; surviving claims
  keep their saved ranks, and claims made during adoption rank after them in
  observation order. It selects the pointer's monitor on a cold start, chooses focus, and
  lets pending launches claim windows that mapped during a handoff.

Placement shares one implementation for initial placement and later size-hint
updates. A transient with a managed parent joins the parent's workspace in either
mode, as a later `WM_TRANSIENT_FOR` change would. Floating initial placement centers
on the parent or workarea unless an accepted position hint places it; later size-only
updates keep the chosen origin. Rules override hint placement. `place()` reports
whether neither a hint nor a rule chose a position; batch adoption centers those frames
only once every client's placement and rule effects are established.

Metadata changes resolve classification defaults, parent placement, changed rule
actions and pending scratchpad claims. Each client retains its matched actions for
comparison with the new match; pending claims take precedence. Reload reapplies
matching actions without claiming pending launches.

State keeps the observed RandR topology in server order. The shell reads it
after coalescing RandR and root reconfiguration notifications. An identical
output list skips rebinding. Topology changes, reload and restart all derive
the left-to-right workspace graph from that observation. Outputs match by
name. Surviving outputs retain their workspaces. Clients from removed outputs
move to output 0 after surviving tiles. Returning outputs start fresh.
A topology change clamps surviving floating windows to their workareas,
centers displaced ones and clears index-based fullscreen-monitor hints. Identical outputs and workspace counts preserve
revision, drags and focus traversal. Rebinding moves each surviving workspace
vector intact and resizes it only as needed. A change to the root extent alone
recomputes dock workareas. Settlement cancels only interactions whose captured
context became invalid. Restart
rebinding uses the same code, including workspace-count folding. Focus is repaired only
if it became ineligible.

## Placement and geometry

`insert()`, `erase()`, `withdraw()`, `relocate()` and `floating()` own membership and focus
consequences. Relocating the active client follows a shown destination or chooses
replacement focus on the source monitor. Dialogs beside a relocated window go with it. A floating rectangle may be preserved, centered or translated when the
monitor changes. Application and user floating geometry joins the monitor under its
center.

`navigate_monitor()` selects the adjacent output, optionally moves a client and
returns a pointer destination when the configuration calls for a warp.
Workspace operations validate destinations in State and return their results to the
shell. A workspace switch distinguishes a successful no-op from a changed selection;
both succeed for commands. Withdrawal discards only the departing client's drag
preview, derives its restoration rectangle while membership still exists, and erases
ownership in one model operation. The shell applies the returned rectangle.

Tile-to-float conversion restores a remembered floating rectangle or derives the tile
slot; wholly off-workarea rectangles are centered. Float-to-tile conversion restores
the tile slot only on its original output name and workspace; losing either
invalidates the slot permanently.

Every rectangle in the model is a frame: the window plus the border drawn inside it.
Application and rule geometry gains the client's border on entry; `presentation()`
removes it again. Border width fits the frame while retaining at least one pixel of
window, so the X window and border reconstruct the allocated frame exactly. Size
hints and geometry requests share normal-frame resizing: unchanged sizes and
position-only requests preserve the frame; changed sizes preserve omitted inner
extents and use the configured border within X11's maximum frame size.
The model decides the border width and color, so layout, maximize,
fullscreen and placement never account for borders separately. `project()` returns
every client in registration order with an optional presentation: absent means hidden.
`normal_geometry()` derives a tiled client's slot even when hidden, off-workspace or
fullscreen. Fullscreen, maximize and drag previews affect presentation, never the saved
normal rectangle.

Layout arrangement, split hit-testing and drop targeting share one subdivision of the
workarea into frames separated by padding.
Master-stack is a sequence of cuts: split 0 divides master from stack, later splits
divide stack slots from the remainder. Monocle has no resize boundaries. Participants
are eligible tiles of the current workspace, then sticky tiles of others; fullscreen
clients take no slot.

`write_geometry()` owns submitted server rectangles and skips unchanged geometry.
Completion sends synthetic ConfigureNotify for every submitted change, hiding included,
and acknowledges every outstanding ConfigureRequest, always with the model rectangle.

## Visibility, focus and stacking

A client is in view when it is not iconic and is sticky or on its monitor's current
workspace. The newest fullscreen claim in view owns its monitor and suppresses other normal
clients except its managed transient descendants and scratchpads summoned since. Each monitor view resolves its owner once
and lives only for that read of State. Descent is a walk up the managed parents, through
hidden or off-monitor ones too. `acyclic()` drops a parent link that would close a cycle
when the property arrives, so every such walk ends and no reader handles cycles.

`iconic` is an explicit hide owned by a named scratchpad or the generic pool;
visibility is derived. Completion keeps every client mapped and moves a hidden one's
last submitted rectangle to x 32767, right of the root, without resizing it.
The output cache records submitted mapping and geometry; State owns visibility and
normal geometry. Fixtures and popups keep their own geometry and map as soon as they
are observed. Any UnmapNotify releases ownership. A synthetic withdrawal can
follow LWM mapping a client or popup that already unmapped itself, so the shell
unmaps it again and consumes that acknowledgement at once. Withdrawal writes the model
rectangle back only while the window is still a child of the root: a client
reparented away reports the reparenting with its unmap. LWM's event selection lives
exactly as long as a window is tracked as a client or fixture; a popup keeps none.

`fullscreen()` is idempotent and used by rules; `request_fullscreen()` renews the
claim rank and is used by interactions and restoration. Entering fullscreen clears
maximize. Focus eligibility requires visibility and an input hint or `WM_TAKE_FOCUS`.

`focus()` deiconifies and selects the placement, then falls back if the target is
suppressed. `activate()`, used by activation requests and scratchpad recall, shows a
client that refuses focus the same way and leaves focus with an eligible window on its
monitor. `fallback()` is the most recently used or arrived window that can hold focus on
a monitor, of any kind. `focus_recent()` applies it whenever the user goes to a monitor or
workspace, by command, pager or pointer. `settle()` is the one repair: a selection that
lost its client or eligibility, or an empty one, takes the same fallback, so focus is
empty only when nothing on the monitor can hold it. Settling records only the final
choice, and does not count its own repair as the user's. `hover()` implements
focus-follows-pointer, including after the keyboard moved focus away from a resting
pointer. Cycling keeps one recency order across consecutive steps and rechecks
eligibility at each step.

`stacking::compute_order()` derives one bottom-to-top order for clients and fixtures
using visibility from the projected presentations: one sort by rank, in which a floating
window that ranks below its visible parent waits and goes directly above it. [X11.md](X11.md#desktops-and-root-properties)
specifies the tiers and transient constraints. Completion reconciles a changed order,
a forwarded restack or an explicit focus against a fresh QueryTree, moving the fewest
siblings.

## Pointer interactions and scratchpads

`press()` interprets a button press: mouse bindings, click-to-focus, and gap clicks
that resize a split or, on a double or Ctrl click, reset it. Double-click identity
includes the output name, workspace and split address. It reports whether the
client still receives the click and returns the drag to begin; `moveresize()` does the
same for `_NET_WM_MOVERESIZE`. `begin_drag()` focuses a held window once the shell holds
the grab; nothing else changes until the pointer moves. A drag records only what the
pointer holds and where: a window, its edges and the frame displayed at the press, or a
split and the pointer's offset from it. `drag_to()` acts on the layout as it is then.
Floating drags change normal geometry; a tiled move is a preview until release, when
the drop slot is translated into a membership index without reordering hidden members
or sticky guests. A drag ends when its window can no longer be seen or becomes
fullscreen, when its split or workspace is gone, and on topology change and restart.

`scratchpads_` holds the names in use, each with its window or the time of a launch still
waiting for one; the pool is an ordered list whose last entry is the recall target. Both
hold ordinary clients and dismiss them with iconic state, which hides their dialogs too.
Removing members preserves the remaining order. A toggle takes an open matching window
before asking the shell to launch; waiting begins only after process creation succeeds.
`summon()` gives a window a rank from the fullscreen claim counter, so it shows over older
claims and yields to newer ones. Claims and waiting launches survive reload and restart
while their names survive.

## Configuration and IPC

A private reflect-cpp schema validates TOML over toml++; the loader resolves names,
bounds and compiled regexes into plain runtime values. The file is the whole
configuration: omitted settings take the `Config` member initializers, and omitted
bindings and rules are empty. The built-in configuration is `config.toml.example`,
embedded with `#embed` and parsed by the same loader; it binds keys and leaves settings
at their initializers. Binding command text and IPC requests share one
command parser. Bindings reject queries. Keyboard and mouse bindings use maps
keyed by modifiers and keysym or button number. Insertion checks duplicates after
normalization.
Actions succeed silently; their outcome is the published state. Execution copies a
binding's action because reload can replace the configuration that owns it. A
MappingNotify refreshes the key symbols and regrabs bindings. Startup options, not
`Config`, own logging policy.

IPC needs no transport of its own: a request is a `_LWM_COMMAND` ClientMessage naming
the caller's window, handled like any other X event. The handler reads and deletes
the request property, executes it, completes the operation and only then writes the
reply on the same connection, so the reply follows every effect. The WM keeps no
per-caller state.

IPC query results are typed view records serialized by reflect-cpp. Completion
publishes the same state view as `_LWM_STATE` on the `WM_S0` owner window through the
property cache, so watchers see one settled state per changed operation and re-read
it only when `_LWM_STATE` changes, not when a server-time observation rewrites the
window's name. Completion skips that derivation while a drag is active, whose motions
change only geometry the state omits; the completion that ends the drag publishes
everything that changed meanwhile. [IPC.md](IPC.md#watching-state) owns the
guarantees.

## Restart and process lifetime

Main lets the kernel reap children (`SA_NOCLDWAIT`, which exec clears for launched
programs) and owns logging across WM lifetimes; a failed exec reconstructs the WM under
the same logger. Automatic child reaping ends before main returns, so exit-time
helpers can wait for their children. The X connection is the only event source.

Restart keeps the predecessor's X connection open through exec, so the server always
has a live client and cannot reset. Before exec it releases every grab and event
selection, on every window it tracks, including one it forgot since the last
completion, so nothing accumulates for a connection no one reads, and passes a
duplicate descriptor, which survives exec unlike XCB's own, in `LWM_RESTART_FD` with
its process ID. The successor closes that descriptor after claiming the screen; the
server then frees the predecessor's resources. Exec keeps the process ID, so a
variable another process inherited is ignored. A binary that ignores the variable
keeps the idle connection until it exits. After a failed exec, main keeps the old
`WindowManager` until the recovery owns the screen and has closed the duplicate.

`State::snapshot()` stores private intent in `_LWM_RESTART`: placements, modes, hiding,
preferences, urgency, focus ranks, workspace graphs, scratchpad
claims, pending launches, pool order, fullscreen claims, close requests, per-client
flags (borderless, desktop pin, fullscreen monitors), fixture roles with
registration ranks, and the server order of output names that fullscreen monitor
indices refer to; a successor whose server order differs drops those indices.
Application properties are observed afresh; derived rectangles, dock reservations
and publication caches are not saved. The live value types are the snapshot schema,
encoded with reflect-cpp over yyjson as `UTF8_STRING` JSON whose `format` field names
the schema. The library reader rejects missing or extra fields and unknown variant
tags; the predecessor wrote the text from the same schema, so it is not hardened
against forgery. The persistent graph is then validated with the same validator
Debug builds use. Incoming registration, focus and fullscreen ranks must also leave
headroom for all adoption passes before they become live counters. Any malformed or
incompatible snapshot is rejected whole and windows are adopted afresh, as they are
when a snapshot too large for one X request is not saved. Only a start that continues
the handoff, which `LWM_RESTART_FD` names, reads the snapshot; every start deletes it,
so one left by an exec into another program never reaches a later LWM. Fresh
adoption ignores application `HIDDEN` atoms; only accepted private intent restores
LWM's hiding.
Schema changes bump `restart::format`; there is no migration.

Restoration installs the saved graph, overlays surviving observations on it, rebinds
it to discovered outputs through the live topology code (folding fewer workspaces
into the last), erases vanished clients, admits newcomers on the restored
current workspace unless a desktop hint places them, keeps surviving fullscreen claims
before new ones, and restores scratchpad state. The pointer selects the initial
monitor only when no predecessor handed over.

## Logging

`core/log` owns Quill's journal/stderr sinks, one worker and a bounded dropping queue.
Normal event handling submits without waiting for delivery; shutdown joins the worker.
Before exec, one owned asynchronous flush gets at most 100 ms, including any pending
flush from an earlier failed exec. Shutdown joins that flush before stopping Quill.
Invariant failures abort without draining.
INFO reports lifecycle, configuration and topology outcomes; DEBUG explains domain
decisions; TRACE records bindings and submitted geometry. Launch failures name the
executable and error, never arguments. Asynchronous X errors are rate limited;
teardown-related BadWindow/BadDrawable errors are DEBUG.

## Invariants

Types prevent mode/storage disagreement, fixture placement and simultaneous
Above/Below preferences. `invariants::validate()` checks the persistent graph (valid
placement, nonempty frames, exact tiled membership, unique identities and ranks,
consistent fullscreen claims, exclusive scratchpad ownership, a managed
active window), then live facts: registry bounds, fullscreen flags and focus eligibility. Debug
builds check on event-loop entry and after every completed operation, aborting on
violation. Model invariants do not establish X delivery or ordering; integration tests
cover those.
