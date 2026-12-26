# Snowboard Kids 2: Recompiled

[Snowboard Kids 2: Recompiled](https://github.com/cdlewis/snowboardkids2-recomp) is a project that uses [N64: Recompiled](https://github.com/Mr-Wiseguy/N64Recomp) to **statically recompile** Snowboard Kids 2 into a native port with many new features, enhancements, and extensive mod support. This project uses [RT64](https://github.com/rt64/rt64) as the rendering engine to provide some of these enhancements.

### [Download the latest release here](https://github.com/cdlewis/snowboardkids2-recomp/releases/latest).

You can read more about the Snowboard Kids 2 recompilation process [here](https://blog.chrislewis.au/snowboard-kids-2-is-recompiled/).

Join the [Snowboard Kids Community Discord](https://discord.gg/PJzG4F8SpF) to discuss this and other Snowboard Kids games/projects.

[![Discord Invitation](https://discordapp.com/api/guilds/729856662357278750/widget.png?style=banner2 "Snowboard Kids")](https://discord.gg/PJzG4F8SpF)

### **This repository and its releases do not contain game assets. The original game is required to build or run this project.**

## Table of Contents

- [System Requirements](#system-requirements)
- [Features](#features)
- [Planned Features](#planned-features)
- [FAQ](#faq)
- [Known Issues](#known-issues)
- [Building](#building)
- [Determinism diagnostics](#determinism-diagnostics)
- [Synchronization and rollback design](ROLLBACK.md)
- [Articles](#articles)
- [Libraries Used and Projects Referenced](#libraries-used-and-projects-referenced)
- [Credits](#credits)

## System Requirements

A GPU supporting Direct3D 12.0 (Shader Model 6), Vulkan 1.2, or Metal Argument Buffers Tier 2 support is required to run this project. The oldest GPUs that should be supported for each vendor are:

- GeForce GT 630
- Radeon HD 7750 (the one from 2012, not to be confused with the RX 7000 series) and newer
- Intel HD 510 (Skylake)
- A Mac with Apple Silicon or an Intel 7th Gen CPU with MacOS 13.0+

On x86-64 PCs, a CPU supporting the SSE4.1 instruction set is also required (Intel Core 2 Penryn series or AMD Bulldozer and newer). ARM64 builds will work on any ARM64 CPU.

Windows users should have the [Visual C++ Redistributable](https://learn.microsoft.com/en-us/cpp/windows/latest-supported-vc-redist?view=msvc-170) installed.

If you have issues with crashes on startup, make sure your graphics drivers are fully up to date.

## Features

#### Plug and Play

Simply provide your copy of the North American version of the game in the main menu and start playing! This project will automatically load assets from the provided copy, so there is no need to go through a separate extraction step or build the game yourself. Other versions of the game may be supported in the future.

#### Fully Intact N64 Effects

A lot of care was put into RT64 to make sure all graphical effects were rendered exactly as they did originally on the N64. No workarounds or "hacks" were made to replicate these effects, with the only modifications to them being made for enhancement purposes such as widescreen support.

#### Easy-to-Use Menus

Gameplay settings, graphics settings, input mappings, and audio settings can all be configured with the in-game config menu. The menus can all be used with mouse, controller, or keyboard for maximum convenience.

#### High Framerate Support

Play at any framerate you want thanks to functionality provided by RT64! Game objects and terrain, texture scrolling, screen effects, and most HUD elements are all rendered at high framerates. By default, this project is configured to run at your monitor's refresh rate. You can also play at the original framerate of the game if you prefer. **Changing framerate has no effect on gameplay.**

**Note**: External framerate limiters (such as the NVIDIA Control Panel) are known to potentially cause problems, so if you notice any stuttering then turn them off and use the manual framerate slider in the in-game graphics menu instead.

#### Widescreen and Ultrawide Support

Any aspect ratio is supported, with most effects modded to work correctly in widescreen. The HUD can also be positioned at 16:9 when using ultrawide aspect ratios if preferred.

**Note**: Some animation quirks can be seen at the edges of the screen in certain cutscenes when using very wide aspect ratios.

#### Mod Support

Install community made mods and texture packs! Mods can change any part of the game, including adding completely new features and content. You can install mods by simply dragging the mod files onto the game window before starting the game or by clicking the **Install Mods** button in the mod menu. Mods can be toggled in the mod menu, and some mods can be configured there as well.

If you're interested in making mods for this project, check out [the mod template](https://github.com/cdlewis/snowboardkids2-recomp-mod-template) and [the modding documentation](https://hackmd.io/fMDiGEJ9TBSjomuZZOgzNg). If you're interested in making texture packs, check out [the RT64 documentation](https://github.com/rt64/rt64/blob/main/TEXTURE-PACKS.md).

#### Additional Control Options

Customize your experience by setting your stick deadzone to your liking, as well as adjusting the Y axis inversion for aiming.

#### Low Input Lag

This project has been optimized to have as little input lag as possible, making the game feel more responsive than ever!

#### Instant Load Times

Saving and loading files, going from place to place, and pausing all happen in the blink of an eye thanks to the game running natively on modern hardware.

#### Linux and Steam Deck Support

A Linux binary as well as a Flatpak is available for playing on most up-to-date distros, including on the Steam Deck.

## Planned Features

- Split-screen multiplayer support
- Ray Tracing and Higher Quality Model Replacements (via RT64)

## FAQ

#### What is static recompilation?

Static recompilation is the process of automatically translating an application from one platform to another. For more details, check out the full description of how this project's recompilation works here: [N64: Recompiled](https://github.com/Mr-Wiseguy/N64Recomp).

#### How is this related to the decompilation project?

Unlike N64 ports in the past, this project is not based on the source code provided by a decompilation of the game. This is because static recompilation bypasses the need for decompiled source code when making a port, allowing ports to be made **without source code**. However, the reverse engineering work done by the decompilation team was invaluable for providing some of the enhancements featured in this project. For this reason, the project uses headers and some functions from the [Decompilation Project](https://github.com/cdlewis/snowboardkids2-decomp) in order to make modifications to the game. Many thanks to the [decompilation team](https://github.com/cdlewis/snowboardkids2-decomp/graphs/contributors) for all of the hard work they've done.

#### Where is the savefile stored?

- Windows: `%LOCALAPPDATA%\SnowboardKids2Recompiled\saves`
- Linux: `~/.config/SnowboardKids2Recompiled/saves`
- macOS: `~/Library/Application Support/SnowboardKids2Recompiled/saves`

#### How do I choose a different ROM?

**You don't.** This project is **only** a port of Snowboard Kids 2, and it will only accept one specific ROM: the US version of the N64 release of Snowboard Kids 2. ROMs in formats other than .z64 will be automatically converted, as long as it is the correct ROM. **It is not an emulator and it cannot run any arbitrary ROM.**

Instead, you can change the game by installing mods. See the [mod support](#mod-support) section for details.

#### Can you run this project as a portable application?

Yes, if you place a file named `portable.txt` in the same folder as the executable then this project will run in portable mode. In portable mode, the save files, config files, and mods are placed in the same folder as the executable.

## Known Issues

- Overlays such as MSI Afterburner and other software such as Wallpaper Engine can cause performance issues with this project that prevent the game from rendering correctly. Disabling such software is recommended.

## Building

Building is not required to play this project, as prebuilt binaries (which do not contain game assets) can be found in the [Releases](https://github.com/cdlewis/snowboardkids2-recomp/releases/latest) section. Instructions on how to build this project can be found in the [BUILDING.md](BUILDING.md) file.

## Determinism diagnostics

Developer builds can record selected simulation state without changing controller
inputs. Set `SK2_DETERMINISM_LOG` to a new output filename before launching:

```sh
SK2_DETERMINISM_LOG=run-a.ndjson ./SnowboardKids2Recompiled
python3 scripts/compare-determinism.py run-a.ndjson run-b.ndjson
```

PowerShell: `$env:SK2_DETERMINISM_LOG = "run-a.ndjson"` before starting the game.
Files are created exclusively; existing recordings are never overwritten.
Exit the game normally to drain the recorder and write its completion marker.
A crash, disk error, queue overflow or invalid capture makes a trace incomplete,
never an apparently matching recording with silently missing ticks.

Capture runs on the main game thread at `renderFrame` entry, after scheduled
gameplay work and before rendering or frame skipping. It does not observe RT64's
interpolated frames. Each race segment starts when a live race-character task is
found and ends when it disappears. Paused game ticks are included. The observed
controller and racer input fields are the game's applied values, not keyboard or
controller-driver events. Optional controller tapes (below) record and replay the
raw boundary inputs; otherwise compare runs with controlled, identical input histories.

Each tick contains exact 32-bit scalar words and separate FNV-1a-64 checksums for
configuration, inputs, RNG indices, physics (including the FPU rounding mode),
race progression, held items and recognized active projectile tasks. The shared
field list is `include/sk2_determinism_schema.h`. Signed values retain their
two's-complement bits. Projectile records follow scheduler execution order; kind
IDs 1–11 are slapstick, parachute, frying pan, snowman, star, homing panel,
falling star, guided star, random-effect, ghost and shrink projectiles. IDs
12/13, 14/15 and 16/17 distinguish movement/impact for dropped gold, panels and
item pickups; 18/19, 20/21 and 22/23 distinguish movement/bounce for boss
projectiles and their two variants. Uninitialized or unused variant fields are
normalized, not read. Asset-loading tasks and unrecognized/mod-added projectile
types are outside this schema. Cameras, graphics buffers, pointers and structure
padding are not hashed. Matching these selected fields is **not proof of full
simulation determinism** or of rollback correctness.

The header fingerprints the running executable, loaded ROM, enabled mod contents,
order and initial mod configuration. It records the build version, architecture,
compiler and initial rounding mode. Fingerprints are diagnostic FNV hashes, not
cryptographic authenticity checks. Keep mods and their configurations fixed for
the recording. Fingerprinting happens once, at the first observer initialization
when guest globals are bound at the first `renderFrame`. Later captures use bounded
queues without allocation or disk I/O on the game thread; formatting, checksums
and writes run on the recorder thread.

The comparator checks the entire recordings, their checksums and completion
markers, then reports the first differing race/tick, subsystem and named field,
with exact hex and signed/unsigned values. Absolute global tick numbers are
diagnostic context; races align by their recorded segment and local tick.
Different input or RNG fields are reported before physics differences in the
same tick; this is evidence, not a claim that the root cause is proven.
Exit codes: `0` selected state matches across complete nonempty recordings,
`1` divergence (including unequal lengths), `2` invalid, incomplete or
incompatible recordings. A matching prefix is never a matching recording.
Build/ROM/mod differences are refused unless
`--allow-identity-difference` explicitly enables a cross-build experiment.
Platform differences are displayed but allowed.

For cache/task diagnostic context, opt in before launch:

```sh
SK2_DETERMINISM_LOG=events.ndjson SK2_DETERMINISM_EVENTS=1 ./SnowboardKids2Recompiled
python3 scripts/inspect-determinism-events.py events.ndjson
python3 scripts/inspect-determinism-events.py events.ndjson --global-tick 410:422
python3 scripts/inspect-determinism-events.py events.ndjson --asset 0x003f6670
```

`0x003f6670` is the gold sprite's ROM cache key in this USA build.
The game's `global_tick` is a zero-extended 16-bit counter and can wrap; use file
order and neighboring tick records to disambiguate repeated counter values.

PowerShell: also set `$env:SK2_DETERMINISM_EVENTS = "1"`. This option requires
`SK2_DETERMINISM_LOG`. Without it, the original version-1 format is unchanged.
With events enabled, version 2 adds a declared event schema, contiguous event
sequence numbers and an event count in the completion footer. Cache hit/miss,
release/eviction, DMA unlock, task creation/state/callback/cleanup and dropped-gold
movement-initializer dispatch records provide context only. Recording starts at
the first `renderFrame`, with an initial cache snapshot; earlier activity is not
reconstructed. Native static instruction hooks are pinned to the USA ROM.
Mods replacing instrumented functions can bypass those hooks.

Events may occur outside races and before, between or after tick records.
Join their `global_tick` to tick context; they have no invented local race/tick.
Guest asset, buffer, task and callback IDs are raw addresses and may be recycled.
All 19 event fields are unsigned 32-bit words (signed values retain their bits).
Cache hits include the asset's current lock flag: a hit on a still-loading asset
is not a ready asset. Misses describe the allocator result before DMA queuing;
their sequence word is zero because it has not been initialized yet. Release
records follow the refcount/timestamp update; evictions and task state/callback
records precede the original mutation. DMA-unlock records precede the unlock
store, with `locked`/`old_state` showing the old lock and `new_state=0`; they are
not attributed to whichever main-thread task happens to be suspended. Task
creation's `old_state=0` denotes a new logical lifetime, not recycled RAM contents.
The inspector prints these fields in hexadecimal and decimal, including counters,
old/new state and callbacks. Its optional filters intersect: `--global-tick`
accepts inclusive `START:END`, and `--asset`/`--task` accept exact IDs; all accept
base-0 integers such as decimal or `0x` hexadecimal. Exit `0` means a valid complete
nonempty trace even with no filter hits; `2` means invalid, truncated, incompatible
or unreadable input. Inspection requires version 2.

Both tools validate the entire file, including events outside display filters or
after the earliest state divergence. Missing/reordered events, invalid words,
schema differences and incorrect footer counts invalidate the log. The comparator
accepts versions 1 and 2 together, but ignores events for canonical equality and
hashes: differing valid events alone do not make a state mismatch. They are
context, not equality evidence. Event buffering and instrumentation can change
timing; this is not proof of netplay readiness or full determinism.

### Deterministic frame stepping (opt-in)

Off by default and diagnostic. Set `SK2_FRAME_STEP=1`,
`SK2_FRAME_STEP_CONTROL=<command file>` and `SK2_FRAME_STEP_STATUS=<status file>`
(absolute, distinct paths in a fresh private directory per game process; the status
file and its `.tmp` must not exist, the command file may be absent) to start the
game parked at its first pre-input boundary (`admitted` 0, `completed` 0). UI,
presentation and physical/live input polling stay live. Time is canonical, not wall
clock: 46,875,000 Hz, +781250 ticks per virtual VI; timers, graphics (SP/DP complete
only after the real display-list read), audio queue feedback and VI are logical
ingress. The audio queue `osAiGetLength` reports drains with this clock and carries a shortfall: what it drained beyond what the
game had queued (at most one VI of audio) lowers the next length, so the game sizes its next buffer up and produces what the AI
plays (`ultramodern/logical_audio.hpp`, since `38-logical-ai-deficit`; it was clamped at zero before, and the game produced
4.2% too little audio). Every determinism, audio-trace and correction reference made by a build before `38-logical-ai-deficit`
therefore differs from later builds in frame-step mode (the game's audio buffers changed) and must be made again; play without
frame stepping is unchanged. Host VI only samples and presents. A step admits one whole main update, completed only
after `renderFrame` returns (instruction `0x8006DBF0`), not at the native input end.
`paused` is published only from an idle frontier: productive guests are blocked,
canonical work is retired, issued RDRAM readers have retired and staged completions
are drained. The host UI may read RDRAM through the presentation gate while paused;
those reads happen at the settled frontier and are fenced before the next productive
guest step, so the gate does not make a read a snapshot. Only `paused` certifies the
frontier; counters in other modes are observational. This is a pause/step frontier,
not a checkpoint by itself: the opt-in in-memory checkpoint/restore below builds on it; rollback and netplay are not provided.

A failed nonblocking guest receive yields a runtime-owned polling continuation
only while already issued native readers or staged canonical completions/retries
remain. Other runnable guests reach idle, issued readers retire and that sealed
ingress drains before pollers resume at their guest priorities. The original
receive still returns false; a retry observes the real reply. This handles the
save screen's EEPROM-probe loop while the controller service waits for SI without
draining arbitrary host-ready messages from a productive guest. An empty poll
with no issued work returns immediately. Polling alone never advances VI, timers,
admissions or completions, and pending poll continuations cannot certify `paused`.

Step mode accepts only a fixed virtual four-port, no-Pak controller profile; host
devices cannot change the canonical controller query traffic. Live and recorded
input values are sampled at logical SI time; replay services neutral reads while the
tape supplies the applied tuple. The four virtual ports are not independent humans.
Outside step mode, default behavior and tape behavior are unchanged.

Input tapes and the build identity they record are input history only: they do not
encode `SK2_FRAME_STEP` or its execution policy (`idle-frontier-v1`, the fixed
controller profile). A matching build and tape therefore does not mean a matching
execution policy. Keep the step status file (`policy`, mode and counters) with any
diagnostic logs from a stepped run, and do not compare a stepped run against a
default-mode run as a controlled pair. The tape and determinism formats (including
the legacy version 4) are intentionally unchanged by this feature.

```sh
d=$(mktemp -d)
SK2_FRAME_STEP=1 SK2_FRAME_STEP_CONTROL=$d/cmd.json SK2_FRAME_STEP_STATUS=$d/status.json ./SnowboardKids2Recompiled &
# Click Start game in the UI, then wait until the status reports mode "paused":
until python3 scripts/frame-step.py --control $d/cmd.json --status $d/status.json status 2>/dev/null | grep -q '"mode": "paused"'; do sleep 1; done
python3 scripts/frame-step.py --control $d/cmd.json --status $d/status.json step 1       # paused only, 1..1000000
python3 scripts/frame-step.py --control $d/cmd.json --status $d/status.json continue     # then `pause`; `status` only reads
python3 scripts/frame-step.py --control $d/cmd.json --status $d/status.json quit         # normal shutdown from any state (also in a session); exit 0 once the game reports stopped
```

Immediately after launch the status is `booting`, so a `step` issued then exits 1
without sending anything.

A command is one JSON object of at most 4096 bytes,
`{"sequence": N, "command": "step"|"pause"|"continue"|"status", "count": N}`,
atomically replacing the command file; the runtime never rewrites it. A valid
sequence above the last one is consumed exactly once even if rejected; equal or
lower sequences are ignored. `step` is accepted only once fully paused, `pause`
cancels unadmitted permits and finishes the admitted step, `continue` resumes
continuous logical admission, `status` changes nothing. Normal application quit
remains authoritative, including while paused.

Use a single controller. `scripts/frame-step.py` refuses to replace a command that
the status sequence shows is still unconsumed (replacing it would silently lose a
step), or any foreign/empty control file, and never resends after a timeout. It
waits (`--wait none|ack|done`, `--timeout`) separately for acknowledgement (status
sequence reached) and for the goal: `step N` needs mode `paused`, nothing pending
and `completed` advanced by exactly N (more is an error, exit 2, reported at once); `pause` needs `paused`.
Once the status shows `stopped`, nothing counts as success, even an acknowledged
command: `stopped` with a nonempty `error` is a runtime failure (tool exit 2, the
game exits nonzero) and a normal stop ends waits with exit 1; nothing is sent to an
already stopped game. In any other mode a nonempty `error` is only the reply to the
status's own `sequence`, so it rejects just that command and an older rejection is
ignored while waiting for a newer acknowledgement. `status` is read-only: it
prints whatever record exists, including a terminal one, with exit 0. The status file (`sk2-frame-step`, version 1, policy `idle-frontier-v1`)
has `sequence`, `accepted`, `mode` (`booting|paused|stepping|running|stopped`),
`admitted`, `completed`, `pending`, `logical_vis`, `logical_ticks` and `error`;
the tool validates these and tolerates extra fields. Exit 1 is a timeout, normal
stop or non-paused `step`; 2 is invalid, malformed, rejected, a runtime failure or unwritable. Tests:
`python3 -m unittest discover -s tests -p test_frame_step.py`.

Earlier verification (one bounded run, Linux, private Xvfb, boot/logo frames only, not a
race): from the first paused frontier (`admitted`/`completed` 0), `step 1`, `step 3`
and a later `step 1` each advanced `completed` by exactly N; `logical_ticks` equalled
`logical_vis * 781250` at every observation and the counters stayed identical over
0.5 s wall waits, including after a 0.2 s `continue` followed by `pause`. The
per-step VI delta was not constant (0, 6 over 3 steps, then 1): do not assume a fixed
VIs-per-step. While paused, Escape opened the config menu, the Graphics tab
switched and the Quit dialog opened with the counters unchanged; Quit exited 0 with
status `stopped`, a complete input tape (29 frames, all consumed, equal to `completed`)
and audit footers without overflow or clock errors. This is not a full-game
determinism, controlled-pair or netplay result.

Later verification reached an actual Story race through the normal UI (Sunny
Mountain, one human/non-CPU racer, lap 1/3). In that bounded Linux segment
(`SDL_AUDIODRIVER=dummy`),
`step 1`, `step 3` and `step 5` advanced `completed` exactly
2443 → 2444 → 2447 → 2452, with corresponding race-frame and position changes.
Host waits stayed paused; continue/pause resumed and settled, opposite steering
inputs reached the guest and returned to neutral, and the paused UI could Quit
normally. Exit 0 left `stopped`, 2491 completed/input frames and complete audit
footers without overflow or clock errors. `elapsed_ticks` stayed zero, so it was
not used as race-timer evidence. This proves a bounded active-race segment, not a
race finish, repeated-run determinism, pixel-perfect rendering or netplay.

A controlled follow-up reused that 2491-frame recording and replayed its tape
once in a fresh private Linux profile, on the unchanged same build. Both effective
boot EEPROM images were 512 zero bytes; both runs used `idle-frontier-v1`,
`virtual-four-no-pak-v1` and `SDL_AUDIODRIVER=dummy`. The record had the pauses,
small steps and continue/pause history above; replay used two chunks, 2043 + 448.
X11 key-state/focus logs show conflicting W/Shift held during replay; this is
host key-state evidence, not a claim about SDL sampling. Complete comparisons
matched all 2491 applied-input before/after pairs, 95745 logical delivery
observations and 815 selected race ticks (also byte-identical tick records),
including 549 active-human Story-race samples. Replay automatically quit with
native exit 0, `admitted=completed=2491`, no pending permits and no extra input
tick. Audit integrity hashes differed only because their exact serialized bytes
included run-local drain/correlation numbers; all input audit records, including
physical provenance, were byte-identical. This is one bounded same-build replay,
not full canonical-state determinism, a race finish, Gate D, rollback or cross-OS
certification. Real audio output remains untested; no audio change was needed.

#### Parked-site audit (opt-in diagnostic)

Before designing any checkpoint, this measures which park site each guest thread is
actually at when a stepped run pauses. Add `SK2_SITE_AUDIT_LOG=<path>` to a
`SK2_FRAME_STEP=1` launch (the path must not exist and must differ from the control and
status files; the log is created exclusively, and startup fails if frame stepping is not
enabled). Unset, behavior, allocation and the scheduler/determinism logs are unchanged:
the only additions are early-return stamps in blocking message calls. It never changes
scheduling, ingress, RNG or guest state.

At the settle point of the idle guest, immediately before `paused` can be published, one
JSON line is appended per **distinct** frontier (`admitted`, `completed`, `logical_vis`); a
re-settle of the same frontier, such as `pause` while paused, is only counted. No guest runs
at that point, so the sample cannot race. Each line has `type:"settle"`, a contiguous
`seq` from 0, the frontier counters, `logical_ticks`, `main_tick` (the original main
simulation tick, a u16 at `0x8009ADE0`), the native sanity booleans `run_queue_empty`,
`ingress_empty`, `polling_zero` and `tasks_pending_zero`, and `threads`: every registered
guest context, ordered by guest id, with `id`, `os_thread` (OSThread guest address), `kind`
(`running` for the idle coordinator, `recv`, `send`, `jam`, `admission_waiter` for main's
admission wait, or `unknown`), `queue` and `args` (`[r4, r5, r6]`; r6 is always
`OS_MESG_BLOCK`) for a blocked call, `site` (the call-site vram), `site_id` (the vram as
`%08X`, else `?<kind>:<queue>` or `?<kind>`), `deep` and `verified`. A header record
(`sk2-site-audit` version 1, or 2 when checkpoint markers were written; `policy`, `tick_vram`) comes first and an `end` footer
(`settles`, `records`, `error`) is written at normal quit; a file without it is
incomplete.

Each parking guest writes its own record (kind, queue, arguments) just before it blocks,
so nothing walks RDRAM from another thread. `verified` is independent corroboration:
whether the thread is really linked into that queue's RDRAM blocked chain, or is the native
admission waiter. `[[patches.hook]]` entries in `us.toml` ahead of every blocking
`osRecvMesg`/`osSendMesg` jal in the eight non-main thread-entry functions, the two main
sites (A: receive `mainMessageQueue`; B: the `processControllerInputs` call that parks in
the admission wait) and the conditional deep sites (the eleven controller result sends and
`submitAudioTask`, with `deep:true`) stamp their vram, matched to the very next call by the
thread's OS-call ordinal so a stamp never labels a later park. The hooks are a no-op unless
the audit is on and never modify `ctx` or RDRAM. Changing them means regenerating
`RecompiledFuncs` with `./N64Recomp us.toml`.

```sh
python3 scripts/inspect-site-audit.py site-audit.jsonl
python3 -m unittest discover -s tests -p test_inspect_site_audit.py
```

The inspector validates the whole file (exact schema, contiguous `seq`, UTF-8, bare-LF
lines, no data after the footer) before printing a histogram of guest thread id, site id
and frontier count, the distinct thread-set sizes, and every `unknown`, `deep`, unstamped,
off-rest (sites the source analysis called transient or conditional), contradicted and
false-sanity occurrence. Exit 0 is a clean capture, 1 is a valid file that is not clean
(no frontier, a runtime error in the footer, or a false sanity field), 2 is invalid.

This is diagnostic evidence only, not a checkpoint: it samples the frontiers one run paused
at, says nothing about states the run did not visit, and proves nothing about resuming a
thread. Sites without a hook appear as `unstamped` with their queue; a park the runtime
cannot attribute appears as `unknown`.

#### In-memory checkpoint/restore (opt-in, Gate G engineering)

Every thread entry function carries a function-start dispatch hook and the twelve at-rest park sites a resume label
(`us.toml`, "Checkpoint restore dispatch"; regenerate with `./N64Recomp us.toml` after changing them), so a restore
re-enters each rewound thread at the call site it was parked at. Verified once more on the build with the heap-extent bound and the version 6 determinism-log boundary records (one run, comparator MATCH), on one same-build Linux x86-64 Story-mode
Sunny Mountain race (the 2491-frame replay tape, dummy SDL audio, software Vulkan, fresh zero-save profile): at four
checkpoints (completed 0, 10, 2200, and a fresh slot at the same frontier 2200), `checkpoint`, `step`, `restore`,
`step` reproduced every compared field at every frontier for k = 2, 5, 5 and 30, plus 5 more after two restores in a row;
a restore after a thread-set change was refused with the game left paused, and the run continued to the end of the tape
(`consumed=2491`, `complete=true`, exit 0). Eleven of the twelve labelled sites were restored from; display D2 never
occurs at a frontier on this route and is covered only by the fixture (`tests/frame_step.cpp`, modes `--checkpoint*`).
That is one bounded segment: not full-state determinism, not netplay or rollback readiness, no saves or EEPROM writes
exercised, real audio untested. The run-local `request`/`os_call`/`race`/`tick` counters are rewound by a restore (see below) and compared by value: on the build with the rewind the same route reproduced the comparison (`compare-restore.py` without `--allow-counter-shift`, and `compare-determinism.py --segment 4 --right-segment 5` in default, `--audit messages` and `--audit inputs` modes). Logs of earlier builds, which did not rewind them, need `--allow-counter-shift` (a weaker check). `seq`, `correlation`, the `drain` ordinal and the footer totals are not rewound.

`SK2_CHECKPOINT=1` on an `SK2_FRAME_STEP=1` launch enables one in-memory slot (startup fails without frame
stepping; any other value fails). Unset, nothing changes: the commands are rejected and no hook allocates or branches
beyond a flag. `SK2_CHECKPOINT_TRACE=<fresh path>` (exclusive create) writes one line per distinct paused frontier
(counters, a hash of the captured RDRAM, 128 chunk hashes of its first 64 KiB blocks, one digest per state domain and a
park digest), `marker` lines at each checkpoint and restore, and an `end` footer. `SK2_CHECKPOINT_VERIFY_EXTENT=1`
additionally refuses a capture when any non-zero RDRAM page not wholly inside the captured extents lies in the 512 MiB
mapping (a diagnostic proof that the extents are sufficient; it reads the whole mapping once per capture, about 0.15 s).

Captured RAM: game RAM (8 MiB), the PI handles and the whole patch region up to `recomp::mod_rdram_start` (configure
checks that this equals `PATCH_RAM_END` in `patches/patches.ld`), and the mod region up to the recomp heap's
high-water mark rounded up to a page. The mark (`recomp::heap_high_water()`) is tracked by the allocator wrapper in
`librecomp/src/heap.cpp` from o1heap's exact write footprint and is part of the checkpoint (domain `heap`), so a restore
zero-fills heap growth made after the capture. Every extent must be page aligned and inside RDRAM, otherwise the
operation is refused. Checkpoint and restore are also refused, with no scan, when the heap's allocator invariants, peak
usage or the zero page above the mark contradict the mark (`heap high-water invariant not established: ...`), or while
any mod data API hashmap/hashset/slotmap exists (`mod data API state is not checkpointable`: those native maps hold heap
pointers and are not captured).

```sh
python3 scripts/frame-step.py ... checkpoint          # paused only; saves the slot
python3 scripts/frame-step.py ... restore             # rewinds to it; paused only
python3 scripts/frame-step.py ... restore --verify-only   # compares, changes nothing
python3 scripts/compare-restore.py --site-audit site-audit.jsonl --determinism determinism.jsonl trace.jsonl
```

The operation runs on the idle guest at the settled frontier with every other guest parked. A capture or restore is
**refused**, read-only and non-fatal (`checkpoint.last` is `refused`, the reason in `checkpoint.error`), unless: every
guest is parked at a whitelisted at-rest call site with its RDRAM chain confirming it; no ingress, polling, permit,
task or run-queue work is pending; no input session is recording (`SK2_INPUT_RECORD`), restore requires
`SK2_INPUT_REPLAY`, `SK2_SCHEDULER_LOG` is off, and a determinism log has `SK2_DETERMINISM_AUDITS=1`; and the EEPROM
image is unchanged since the capture (saves already written to disk cannot be undone: there is no disk journal). A
failure after a restore began mutating state is fatal (`Frame stepping failed: restore failed: ...`). The status
file gains an additive `checkpoint` object (`present`, `completed`, `logical_vis`, `rdram_hash`, `saves`,
`restores`, `last`, `last_sequence`, `error`, `diff`); `last_sequence` is the control sequence of the operation that
produced `last`.

Append-only diagnostic files are never rewound: the site-audit log gains `marker` records (header version 2, only
when a marker was written, accepted by `scripts/inspect-site-audit.py`). With `SK2_CHECKPOINT=1` and
`SK2_DETERMINISM_AUDITS=1` the determinism log is version 6 from its first byte and, besides its audit records,
carries three boundary records (exact keys in this order, no `seq`, not hashed, counted in no footer total):
`{"type":"frontier","completed":n,"logical_vis":v}` at every distinct paused frontier, `{"type":"checkpoint",...}` when
a checkpoint is saved (directly after the frontier record of its frontier) and `{"type":"restore",...}` when a restore
begins (directly followed by the frontier record of the restored frontier). Refused and verify-only operations write
nothing. Without `SK2_CHECKPOINT` a log is version 4 as before (library use only: one with a restore record is patched
to version 5 at close). A frontier record the recorder cannot queue is the recorder's usual
fail-closed error (recording incomplete). This is an engineering gate, not a save-state feature, and says
nothing about netplay or rollback readiness.

Run-local counters. A restore rewinds every counter that numbers a record by value, so a restored branch writes the
values a fresh run writes (`request`, `os_call`, `race`, `tick` are no longer shifted after a restore): in the
`message_queues` domain each guest's `request` and OS-call ordinals (a guest parked in a blocking call is saved with the
counts from before that call, because the restored thread re-executes it; they are written by the idle guest before any
rewound guest runs again), one `request` counter per native producer role (the SP-task and gfx threads create messages in
step mode; the VI and timer slots exist, but those threads create none there), the canonical VI/AI/timer `request` counters, the thread-generation registry (a thread
created in an abandoned branch gets the same generation when the restored branch creates it again) and the
queue-lifetime registry; in the `sk2_audit` domain the race/tick numbering of the `tick` records, which the recorder now
assigns when the sample is recorded instead of when it is written, next to the input pairing state. Output without a
restore is unchanged. A restored branch's `tick` records therefore repeat earlier `(race, tick)` values: the numbering is
no longer monotone across a `restore` record. **Not rewound**, because they are append-only or host-timing dependent by
design: `seq`, the footer totals, `audit_hash`, `correlation` (one global atomic that native threads race on, with or
without a restore), and the `drain` ordinal (it counts the idle guest's empty polls at paused frontiers). The
entrypoint thread's own counters are thread-local and outside the checkpoint (it makes no tracked call after boot).

Speculative input override (Gate H engineering; see the bounded real-run result after the timing paragraph). With
`SK2_FRAME_STEP=1`, `SK2_CHECKPOINT=1` and `SK2_INPUT_REPLAY`, a paused run accepts
`{"command":"input_override","first":F,"count":C,"neutral":true}` or `..."pads":[{"buttons":u16,"x":i8,"y":i8}|null, x4]` and
`{"command":"input_clear"}` (`scripts/frame-step.py override FIRST COUNT (--neutral | --pad INDEX BUTTONS X Y ...)` and
`override-clear`). For tape frames `[F, F+C)` the named pads' buttons and stick values replace what the guest receives; the
tape's `fresh`, present/connected masks and per-pad errno are kept, and the tape itself (hash, cursor, consumed count, EOF
semantics: an overridden frame still consumes its record) is untouched, so the determinism input audit shows the applied
values. Frame `F` is the tape record index, i.e. the checkpoint frontier's `completed` value is the first frame the next
step consumes. Rejected: not paused, `F` below the tape cursor (no rewriting of applied history without a restore), past the
tape end, overlapping an active range, more than 16 ranges, an empty request. Overrides are not part of a checkpoint and a
restore does not clear them: correction is `restore` (which seeks the tape cursor back with the `sk2_tape` domain; the
exchange is never called backwards), `input_clear`, then re-step. A `checkpoint` is refused while a range has already been
applied (`first < cursor`): a slot must not capture speculative history; a range at or after the cursor does not block it.
The status gains `input_override: {enabled, ranges, applied_frames}` (`applied_frames` is a diagnostic that a restore does
not rewind).

Timing (opt-in, measurement only). `SK2_CHECKPOINT_TIMING=<fresh path>` (needs `SK2_CHECKPOINT=1`) writes a JSONL file of
monotonic host nanoseconds: one line per checkpoint (validation, domain saves, extent check, extent scan, thread saves,
memory copy with its bytes, hashing, log writes), restore (validation, markers, copy and zero-fill with bytes, domain
restores, thread rewind in total and per thread, park/domain/hash verification, log) and verify-only restore, one `frame`
line per admitted frame (admission to `frame_complete`) and one `settle` line per frontier (admission to the idle frontier,
time inside the canonical renderer calls, observer and frontier-hook time). It never feeds back into the run and costs one
branch per instrumented site when unset. `scripts/summarize-checkpoint-timing.py FILE [--json]` validates it strictly and
prints count/median/p95/max per operation and phase, classing each phase as inherent, verification (kept in lean mode) or
diagnostic (hashing, scan, log writes). `SK2_CHECKPOINT_LEAN=1` (needs `SK2_CHECKPOINT=1`; incompatible with
`SK2_CHECKPOINT_TRACE`) measures the inherent path: a checkpoint takes no RDRAM or chunk hash and a restore skips the final
RDRAM hash comparison; validation, the park check and the post-restore park and domain-digest comparisons still run, and
`restore --verify-only` is refused. It is labelled in the status (`checkpoint.lean`), the timing header and every operation
line; the default stays fully verified. Absolute numbers depend on the machine: this build renders with RT64 on software
Vulkan (llvmpipe) under WSL2, so renderer time dominates a frame.

Gate H result, bounded. On one same-build Linux x86-64 Story-race window of the 2491-frame tape (dummy SDL audio, software
Vulkan, zero-save profile, `step 2430` then `step 1`), a mispredicted stick input was corrected by `checkpoint`, `override`,
k re-steps, `restore`, `input_clear`, k re-steps: with the misprediction "neutral" for tape frames 2462-2471 (checkpoint at
2455, k=20) and "opposite stick" (x=-82 on all pads, checkpoint at 2445, k=30) the abandoned pass demonstrably diverged from
the straight reference run (first state difference at completed 2463, applied input differing from frame 2462) and the
committed branch equalled the reference at all 62 compared frontiers and 61 determinism slices (`scripts/compare-correction.py`,
selected fields only); a control override with the tape's own values stayed identical to the reference. Not shown: live input or
a prediction policy, a real-time loop, output commitment of audio and presentation (the abandoned branch's audio samples and
RT64 history leak today, presentation only), EEPROM writes inside the window, other modes or tracks, real audio.
`compare-restore.py` on the correction runs reports the abandoned pass as differing from the corrected one, which is expected.

Hidden frames and the renderer in step mode (simulation unchanged, output dropped). RT64 defaults to "render to RAM": it reads
the GPU framebuffers back and writes them into guest RDRAM (`lib/rt64/src/hle/rt64_state.cpp:1481,1484`, on the gfx thread inside
`send_dl`). No guest read of those buffers was found (decompiled C, patches and recompiled functions: the colour buffers at
0x8038F800 +0x25800 steps and the Z buffer at 0x8016A000 are only compared and handed to `osViSwapBuffer`; a static search, to be
confirmed by comparing determinism records with render-to-RAM on and off), but whole-RDRAM hashes would then depend on the host GPU and on
which frames were drawn. With `SK2_FRAME_STEP=1` the renderer therefore never writes guest RAM: render-to-RAM is switched
off for the whole session (`lib/RecompFrontend/recompui/src/renderer/rt64_render_context.cpp`, before RT64's setup), for
visible and hidden frames alike; without frame stepping nothing changes. **Every RDRAM hash, chunk hash and checkpoint
trace recorded in step mode before this change contains those framebuffer bytes and is not comparable with one recorded
after it**; compare like with like (record a new reference). `SK2_RT64_RENDER_TO_RAM=1` restores RT64's default for
experiments (hidden frames then always draw: see below). The status object `renderer` reports `render_to_ram`
("disabled"/"default") and `guest_write_calls`/`guest_write_bytes`, a counter of every CPU write RT64 makes into guest memory
(`lib/rt64/src/common/rt64_guest_writes.h`, incremented at the readback and the extended-GBI version hook only); in step mode
a non-zero value ends the run with "renderer wrote guest memory although render-to-RAM is disabled in frame-step mode". A
visible reference run with the counter at 0 is the proof that nothing was skipped by hiding.

`frame-step.py step N --hidden M` (M = 0..N) hides the first M of the N frames of the batch: their display lists are not
given to RT64, their canonical screen updates are not presented and their audio buffers are not queued to the SDL device.
SP/DP completions, the order and serials of every message, the virtual VI/clock, `osAiGetLength`'s logical accounting
(only `queue_samples` is skipped) and the native RSP audio task (it writes RDRAM) are exactly those of a visible frame. A
display list built by frame n is submitted, and hidden or shown, in frame n+1's window (the virtual VI only ticks while a
permit or an unfinished frame exists), so a batch from frontier c hides the lists built by frames c..c+M-1 and the list of its
own last frame is drawn by the next batch; the mode travels with the queued task, so a task in flight across the batch end
keeps the mode it was submitted with. A renderer that can write guest memory never skips (`SK2_RT64_RENDER_TO_RAM=1`): such
lists are drawn anyway and counted (`hidden.display_lists_rendered_anyway`). `restore` and `continue` end any hidden request.
Presentation only, not simulation: RT64's interpolation/history and caches skip the hidden frames; the cached paused redraw keeps
showing the last drawn frame; the audio device resamples across a dropped span with an audible discontinuity. The additive
status object `hidden` counts `frames` (admitted hidden frames), `display_lists_skipped`, `display_lists_rendered_anyway`,
`screen_updates_skipped`, `audio_buffers_muted` and `pending`; the counters are not rewound by `restore`.

Timing, version 2 (`SK2_CHECKPOINT_TIMING`): `frame` lines carry `hidden` and `gap_before_ns`, `settle` lines `hidden_frames`,
`visible_frames`, `request_to_settle_ns`, `render_hidden_ns` and the skipped counts; `scripts/summarize-checkpoint-timing.py`
reports per-frame cost separately for all-hidden, all-visible and mixed batches. `admit_to_settle_ns` starts at the first
admission and so leaves out the pre-admission work of a batch's first frame (its VI ticks and the previous list's render, tens of
milliseconds on llvmpipe): for the cost of a step use `request_to_settle_ns`.

Hidden frames, what was shown (one route: the 2491-frame Story-race tape, one build, one Linux x86-64 host, RT64 on llvmpipe under Xvfb,
dummy SDL audio, zero-save profile). With render-to-RAM off a visible reference run made 0 renderer writes into guest RAM; with
`SK2_RT64_RENDER_TO_RAM=1` the same run made 7804 (1.14 GB), and its determinism log is identical to the render-to-RAM-off run in default,
`--audit messages` and `--audit inputs` modes, while its RDRAM hashes differ at 692 of 693 frontiers in exactly the framebuffer chunks
(0x16-0x18, 0x38-0x3F). A run that hid every frame 1800-2430 (631 hidden frames, 645 skipped display lists counting the checkpoint pass,
0 drawn anyway, 0 renderer writes) equalled the visible reference at all 693 frontiers (RDRAM hash, chunks, domain/park digests) and 692
determinism slices by value, with and without a checkpoint/restore inside the hidden window (`compare-correction.py --straight` and
`--allow-identical-abandoned`); a Gate H correction with a hidden corrected pass also matched. Hidden frames skip presentation only:
interpolation/texture history is stale after a hidden span (one frame after 100 hidden frames drew a placeholder square for the HUD coin and a
low-detail character, correct one frame later), the audio device has a gap and a click where it resumes, the paused redraw shows the last
drawn frame. Not shown: other routes/modes, real audio, hardware GPUs, EEPROM writes in a window, live play.
Timing (llvmpipe-bound for everything that draws; lean mode, restore + `step k`, median of n=10 per cell): with render-to-RAM off a visible frame costs
about 9-13 ms instead of ~32 ms, a hidden frame about 2 ms (guest frame 0.6 ms plus about 1.4 ms of coordinator gap: virtual VI ticks, skipped
screen updates, audio RSP tasks, task retire); restore is about 2.1 ms. See ROLLBACK.md for the table.

#### Local rollback session (opt-in engineering; multiplayer modes only; stages S0-S3, a paced run and the live input stage)

Rollback is for the 2P/4P multiplayer modes. A Story run has one human pad, never mispredicts and gains nothing from it. With
`SK2_FRAME_STEP=1`, `SK2_CHECKPOINT=1` and `SK2_ROLLBACK_SESSION=1` (and neither `SK2_INPUT_RECORD` nor `SK2_INPUT_REPLAY`) the game runs
a loopback netplay session in-process: the idle coordinator ticks the simulation itself, keeps a ring of W+1 in-memory checkpoints
(preallocated; a slot is reused in place), predicts the input of every REMOTE pad, and when the real input arrives and differs it
restores the slot of the oldest contradicted frame and re-simulates the frames with hidden output. Every pad has its own arrival delay
(`SK2_ROLLBACK_DELAY=N` for all four pads, or `d0,d1,d2,d3`, each 0..8): a pad with delay 0 is a LOCAL player (never predicted); a pad
with delay D > 0 is a remote player whose input for frame f arrives at tick f + D and is predicted until then as that pad's last confirmed
input. The fresh flag, the present/connected masks and the errno bytes are not player-owned: they are known locally and never
predicted. The input confirmed for ALL pads is written, in order, to `SK2_ROLLBACK_TAPE_OUT` as an ordinary input tape: a straight
`SK2_INPUT_REPLAY` of it must reproduce the committed branch, and is the reference run. At quit the unconfirmed truths are appended too.

| Variable | Meaning |
| --- | --- |
| `SK2_ROLLBACK_SESSION=1` | opt in (anything else is refused) |
| `SK2_ROLLBACK_SOURCE=tape:<path>` or `live` | the input: a standard tape (scripted), or `live`, this machine's own devices read once per tick (next section) |
| `SK2_ROLLBACK_TAPE_OUT=<fresh path>` | required; the committed tape (created exclusively) |
| `SK2_ROLLBACK_DELAY` | `N` or `d0,d1,d2,d3`, each 0..8 (default 2; with `live`: 2 on the human ports and 0 on the CPU ports) |
| `SK2_ROLLBACK_WINDOW` | W, the slots kept: at least the largest delay, at most 12 (default max(8, largest delay)) |
| `SK2_ROLLBACK_PERIOD_US` | tick period (default 33333; 0 = unpaced, as fast as it runs) |
| `SK2_ROLLBACK_PREDICT_FROM` | frames before this are delay-only, none predicted (default 16) |
| `SK2_ROLLBACK_MAX_CATCHUP` | extra hidden steps per tick while behind (default 2, 0..8) |
| `SK2_ROLLBACK_START_PAUSED=1` | start paused (needs a paced session) |
| `SK2_ROLLBACK_RING_MB` | refuse a ring above this size at boot |
| `SK2_ROLLBACK_POLICY=repeat-last` | the only prediction policy |
| `SK2_ROLLBACK_PLAYERS=H` | `live` only, 2..4: ports 0..H-1 are human, the others CPU racers (their delay must be 0; a single `SK2_ROLLBACK_DELAY=N` is refused for H < 4). Required in loopback; with `FEED=net` it follows from the port map and is optional |
| `SK2_ROLLBACK_ASSIGN=modal\|mirror` | `live` only (default `modal`): how devices are bound to ports. `modal`: the game's own "Assign Controllers" dialog opens once before tick 0 and the session starts when it is confirmed. `mirror`: nothing is asked and every port reads the same bundle of all devices (unattended tests; one keyboard) |
| `SK2_ROLLBACK_FEED=loopback\|net` | `loopback` (default; an explicit `loopback` is for `live` only): a delayed port's stream is a second local device through the delay line. `net`: 2 to 4 game processes share one session over UDP, see "Net session" below |
| `SK2_ROLLBACK_STICK=raw` | `live` only; the only value (`canonical` is refused: not implemented) |
| `SK2_ROLLBACK_LOG=<fresh path>` | the per-tick log (JSON lines; summarise it with `scripts/summarize-session-log.py`); any session |

Any violated precondition (including W below the largest delay, or any of these without the opt-in) is a startup refusal. At runtime: a
checkpoint refusal of a predicted frame stalls that tick (no advance without a restorable floor); a correction the checkpoint core
refuses, or no restorable slot within W, HALTS the session (status `session.state` halted, mode paused, the reason in `session.error`, exit 3
at quit); a guest-thread-set change while predicting ("door") is counted in `session.unsafe_steps` and clears `committed_ok`; a tick
that overruns its period is never skipped (it is counted; after more than 8 periods late the schedule is re-anchored). `frame-step.py`
`pause`/`continue` work (honoured at a tick boundary); `step`, `checkpoint`, `restore`, `override` are rejected while a session runs.
The status gains an additive `session` object: state, per-pad delays, tick/head/committed counters, rollbacks, per-pad
mispredictions, depth histogram, resimulated/hidden/visible frames, checkpoint and restore counters, stalls, door steps, ring
regrows/invalidations/gaps, deadline misses/resets and per-tick work time (median/p95/max). Default off: with none of this set nothing
changes (no hook is installed, no `session` object is reported).

Audio in a session. Every frame's audio reaches the device once, at its first simulation: a frame simulated again after a restore is
muted (`hidden.audio_buffers_muted`), a hidden catch-up frame is heard. The game produces audio at the rate the device plays it (22050 Hz:
368 frames per VI with a 352 about once in 32, measured 367.49 on average; before `38-logical-ai-deficit` it produced 352 per VI, 4.2% short,
and a paced session's device queue ran dry about every 1.4 s, each time heard as a gap of the reserve's target). A paced session (`SK2_ROLLBACK_PERIOD_US` above 0) keeps a
reserve in the device queue: a buffer that finds the queue empty is preceded by `SK2_ROLLBACK_AUDIO_TARGET_MS` of silence (default 60,
0..500); a buffer that finds more than the target plus `SK2_ROLLBACK_AUDIO_SLACK_MS` (default 100, 0..1000) queued is dropped. The status
reports it under `session.audio`: `reserve`, `target_ms`, `slack_ms`, `settings_valid`, `buffers`, `primes`, `underruns` (gaps that were
heard), `resumes` (empty after a pause), `drops`, `silence_ms` and `queued_ms` (`last`, `low`, `max`, `mean`: what arriving buffers found
queued). `SK2_AUDIO_TRACE=<fresh path>` (needs `SK2_FRAME_STEP=1`) writes one line per guest audio buffer, heard or muted;
`python3 scripts/compare-audio-trace.py REF RUN` compares a session's trace with the trace of a straight replay of its committed tape (the
buffers of the last simulation of every frame must be equal; `--straight` compares two straight runs; `--check FILE` validates one).
Fixtures: `sk2-audio-session-test` and `sk2-audio-reserve-test` (`ninja sk2-hardening-tests`); the script's own tests:
`python3 -m unittest discover -s tests -p test_compare_audio_trace.py`. Not heard on a real device yet.

`scripts/make-input-tape.py` authors the scripted input: per-frame, per-pad `buttons`/`x`/`y`/`error` (plus frame-level
`fresh`/`present`/`connected`) from JSON or CSV into the standard tape format, copying the run's identity from a recorded tape
(`--identity-from`); `dump` turns a tape back into JSON. The Story tape mirrors one bundle on all four pads; a multiplayer session needs
four distinct players, which this tool writes by hand.

What exists and is tested: the ring (`--checkpoint-ring`), the session against straight runs for mixed delays (`--rollback-session`), the
refusal/halt/stall/overrun cases (`--rollback-refusals`), the control path (`--rollback-control`) on synthetic fixtures (`ninja
sk2-frame-step-tests`), and, on the authored BATTLE tapes below (one build, one host, llvmpipe, zero save, an 800x600 window), unpaced sessions
from boot with the scripted source: for 2P `0,2,0,0` / `0,5,0,0` / `2,0,0,0`, 3P `0,2,2,0` / `0,5,3,0` / `2,0,2,0`, 4P `0,2,2,2` / `0,5,5,5` /
`0,3,1,8` / `0,0,4,4` / `2,0,0,0` / `3,3,3,0` (and, on worst-case "busy" tapes where every remote pad is mispredicted on most ticks, 0.83-0.99
rollbacks per race tick, `0,5,0,0` / `0,5,3,0` / `0,5,5,5` / `0,3,1,8`) the session finishes, its committed tape's records equal the source's, and
`compare-correction.py --determinism` matches a straight replay of the committed tape with every abandoned pass state-diverged; no save or restore
refusal, unsafe step, ring gap or halt; the same comparison reports the difference at the right frame when one pad of one frame is changed
(ROLLBACK.md has the numbers). A paced session (33.3 ms ticks, real clock, lean checkpointing) keeps the grid at a delay of about 100 ms (`0,3,3,3`) in
2P, 3P and 4P on this host's llvmpipe and does not at about 167 ms (`0,5,5,5`) under worst-case input (4P). The live source, the per-tick log and the
live session's frontend glue are described below, with what was and was not run. What does not exist yet: a network feed, EEPROM write deferral (a session whose
save image changes inside its window halts with `restore refused: domain eeprom refused ...` instead; no battle tape writes a save), delta saves, race
end/results/pause/rematch under a session, a hardware GPU and Windows runs. The Story-route evidence for checkpointing is not evidence for other modes: see
ROLLBACK.md.

Multiplayer (BATTLE, the only multi-human mode) in step-mode replay. Evidence from one build, one Linux x86-64 host, RT64 on llvmpipe under
Xvfb (an 800x600 window and the default `graphics.json`/`general.json`: aspect Expand, vertical 2P split; the tape and the determinism log do not record them, the pinned settings below make them irrelevant), a zero save, tapes authored with
`scripts/make-input-tape.py`; not the Windows build, not a hardware GPU, not live pads. The route (pad 0 unless listed, 3-frame presses, tape frame
numbers of the authored tapes for 2P / 3P / 4P; screens appear 20-60 frames after the press that opens them): title START@301, A@364 (submenu), D-down@407
(BATTLE), A@425; player count: D-right@528 (2P), @528/540 (3P) or @528/540/552 (4P), A (@546 / @558 / @570), A (@579 / @598 / @610); save slot: A (@642 /
@661 / @673) "Start game", A (@700 / @719 / @731) "Starting new game, OK?"; character select: A on every pad (@778 / @816 / @828), then A (@821 / @859 /
@871); course (Sunny Mountain is highlighted): A (@884 / @922 / @934), A (@907 / @945 / @957); board select: A on every pad (@970 / @1008 / @1020); race
tick 0 at tape frame 1017 / 1055 / 1067. During the race the pads must not press START (it pauses) or B, and the tape's present/connected masks stay 0x0F.
The only host change this needed: `recomp_set_game_player_count` does nothing when frame-step replays a tape or runs a session (the "Assign Controllers"
modal otherwise opens at the player-count screen and covers the picture; the call touches no guest memory or register). Shown: unattended 2P, 3P and 4P
races of about 760 race ticks with distinct per-pad input (a press on pad k moves racer k only, from the determinism log); two fresh straight runs of each
tape equal (`compare-correction.py --straight --determinism`); a checkpoint at every frontier of the whole route (menus, loads, race) saved with none
refused, ten guest threads from frame 3, no unknown/deep/off-rest park; the checkpoint -> step k -> restore -> step k round trip (k = 5, 30) equal
(`compare-restore.py`); Gate H corrections of every remote pad (pad 1 in 2P; pad 2 in 3P; pads 1, 2, 3 in 4P, and pads 1 and 3 over overlapping windows) equal
with a diverged abandoned pass; hidden versus visible frames over the race window equal; renderer guest writes 0. Not shown: other courses, 1P battle,
items/projectiles in the tapes (the attract demos have some), the pause menu, race end and results, a rematch (the live session section below has the live-device runs).

Pinned host settings (every run that belongs to an input tape: a recording, a replay or a rollback session, with or without frame stepping). Three
exports of `recomp_api.cpp` read host state that reaches guest memory outside the tape: the target aspect ratio, the HUD aspect ratio and the 2P split
direction. They are answered from `SK2_SESSION_ASPECT=original|W:H` (default original), `SK2_SESSION_HUD_ASPECT=original|clamp16x9|full` (default
original) and `SK2_SESSION_2P_SPLIT=vertical|horizontal` (default vertical), not from the window or the configuration, so a tape run no longer depends
on the window size. A recording prints `SK2 session pins: aspect=... hud_aspect=... two_player_split=...` on stdout and a replay or session must be
given the same three values; the frame-step status carries them as `session_pins`. A malformed value, or any of the variables outside a tape run, is
refused at startup. The default equals what the scripted battle proofs ran with (an 800x600 window, vertical split). Plain play is unchanged. The CMake
option `SK2_SIMULATION_STRICT_FLAGS` (default ON) compiles the generated code and the runtime libraries with `-ffp-contract=off -fno-fast-math` (and
`-fwrapv` on the generated code; clang-cl spellings `/fp:precise /clang:-ffp-contract=off /clang:-fwrapv`).

Own view (a LOCAL presentation setting; opt-in; `include/sk2_view.hpp`). `SK2_VIEW=own` in a tape run (a recording, a replay or a rollback session)
makes this machine show only one player's pane of a multiplayer race, full-window, instead of the split screen. The game is not told: it simulates and
draws the same N-pane frame on every machine, and RT64 shows a rectangle of the finished frame (`lib/rt64/src/common/rt64_own_view.h`). Nothing derived
from the setting or from the local port is written to guest memory or returned by an export, so it is not part of a session's identity and peers may
differ in it; the renderer's guest-write counter stays 0. The pane is found from what the race patches already put into the display list: the projection
matrix group ids `0x1000 + port` (camera) and `0x1005 + port` (root) of each player's 3D (`patches/transform_ids.h`,
`patches/render_frame_projection_tagging.c`). A frame that has such a projection for the local port is shown as that pane (the union of the scissors of
its draw calls); the other panes' 3D is then not drawn. What the game draws over the whole screen during a race is moved into the pane: RT64 records
where each viewport's drawing starts in the display list (the patched `renderFrame` emits one viewport alignment command and the viewport's scissor per
viewport), and the rectangles of a viewport that spans the whole frame (the race's shared layer: the pause menu, the progress strip) are scaled by the
pane's share of the frame's height and placed in the pane's centre; the progress strip, which sits on the split line, goes to the pane's right edge, and
the divider line is left out. While the display list still sets the local pane's projection but draws nothing with it, the last rectangle is kept, so a
blanked pane never shows the split picture. Any other frame (menus, loading, results) is shown as the frame's centre in the window's shape, never
narrower than the pinned HUD aspect, which is the whole frame when the pins match the window.
`SK2_VIEW_PORT=auto|0|1|2|3` (default auto) names the port: auto is the one port this machine plays in the session (a net session: the port this endpoint
owns; a loopback session: the one port without delay); with none or several, and in a replay without a number, the picture stays split.
`SK2_VIEW_FOV=auto|guest` (default auto): the left/right two-player split uses a 110 degree camera for its narrow panes; auto narrows the local pane's
camera to the single-player one (70 degrees vertically at 4:3, wider horizontally as in single-player widescreen) by scaling the tagged projections
only; it never shows more than the game culled for; guest shows the pane as the game draws it. `SK2_VIEW_RESOLUTION=auto|plain` (default auto): while a
pane with fewer rows than the frame is shown (quadrants, top/bottom halves) the frame is rendered with twice the rows; plain keeps the configured
resolution. With `SK2_VIEW=own` the frame is always rendered with the pinned aspect (`SK2_SESSION_ASPECT`, `SK2_SESSION_HUD_ASPECT`), whatever the
window's shape is, because that is what the game laid the panes out for. The pins decide the pane's shape, and all peers must use the same ones: a
16:9 pane needs `SK2_SESSION_ASPECT=32:9` for two players (left/right split; `SK2_SESSION_HUD_ASPECT=clamp16x9` keeps the HUD and the menus inside
16:9) and `SK2_SESSION_ASPECT=16:9` for three or four; with the default pins the pane is 2:3 (two players) or 4:3 (three, four). The other three settings
are refused without `SK2_VIEW=own`, and `SK2_VIEW=own` outside a tape run. The frame-step status has an additive object `view` (only with
`SK2_VIEW=own`): `mode`, `port`, `port_source` (`setting`/`session`/`none`), `fov`, `resolution`, `frames` (`view`, `whole`, `held`: rendered frames
shown as the pane, without one, and of the first those that kept the last rectangle), `rect` (the pane as fractions of the frame), `zoom`, `scale`,
`skipped_draws`, `moved_draws`. Not done: two local players on one machine keep the split picture; in the top/bottom two-player split the progress strip
is only scaled into the pane, not moved to its edge.

#### Live session: this machine's devices as the players (fake online on one machine; opt-in engineering)

`SK2_ROLLBACK_SOURCE=live` replaces the scripted tape by this machine's own devices. Once per tick the idle coordinator takes one sample of every local
device (`ultramodern::input::sample_pads`: the profile mapping and the int8 conversion that record mode uses). It does not read the devices itself: the
main loop, which pumps the window's events about once a millisecond, reads them and publishes the result (`sk2::rollback::pump_devices()`), and the tick
copies the newest publication without taking a lock. A tick that reads the devices itself waits for the device layer (SDL's joystick lock, the input
layer's and the UI's mutexes), and on a player's PC five such ticks stood for 0.3 to 1.5 s inside the device read, in an otherwise 4 ms tick, and the
other player's game waited with them (which lock it was is not known; Windows removed a device when the first one happened). Now the session keeps ticking: while nothing new is published the inputs
HOLD their last value, and once the newest publication is older than 250 ms the local ports read neutral until the main loop publishes again. Both are
recorded as the true input, and both are counted: `session.devices` in the status has `repeated_ticks`, `stale_ticks`, the age of the snapshot the last
tick used (`found`, `age_ms`, `age_max_ms`), the main loop's longest device read and how many took more than 5 ms (`read_max_ms`, `slow_reads`), its
longest pause between two publications (`gap_max_ms`), the tick's own sample step (`sample_max_ms`, `slow_samples`: more than 5 ms would be a defect),
and the controllers that arrived and left (`added`, `removed`; each is also printed on the console with the wall clock, `[devices] 21:11:55.579 ...`).
For the same reason the guest's own controller read does not poll the host's input layer while its inputs are served, and rumble is passed to the device
by the main loop, not by the simulated frame that asked for it. Ports 0..H-1 are human
(`SK2_ROLLBACK_PLAYERS=H`), the others CPU racers. A port with delay D > 0 is a REMOTE player in loopback: what its device does at frame f reaches the
game only at tick f+D and is predicted until then, so a keyboard on a delayed port next to a pad on a local one plays like an online opponent D frames
away; a local port is never predicted. The pacing is required (`SK2_ROLLBACK_PERIOD_US` > 0, default 33333): a device is read once per real-time tick.
Frame 0 reads neutral. The fresh flag, the masks (0x0F) and the errno bytes are fixed functions of the frame number. A CPU port, an unplugged
controller and any tick on which a menu or dialog captures input read neutral, and that is recorded as the true input. The committed tape holds every
port's input, so it is an ordinary tape: a straight `SK2_INPUT_REPLAY` of it is the reference run (the way `compare-correction.py` judges a session).

Which device is which player (`SK2_ROLLBACK_ASSIGN`). `modal` (default): before tick 0 the session asks the frontend once for H players, so the game's own
"Assign Controllers" dialog opens over the first frame (the frontend is otherwise never told the count in a session: the guest asks from simulated
frames, including predicted and re-simulated ones, which must not reopen the dialog). Press a key or a pad button once per player: the first device
pressed is player 1 = port 0. The session starts when the dialog is closed, no menu captures input and every keyboard player has bindings for A, B, Start and
the stick's left/right; until then the status says what it waits for (`session.state` `assigning`, `session.assign_wait`). Only the keyboard of player 1
has default bindings, so to put the keyboard on a later port bind it first in the Controls page. For "pad local, keyboard delayed" use
`SK2_ROLLBACK_DELAY=2,0,0,0` and press a key first (keyboard = port 0, delayed), then a pad button (pad = port 1, local): no binding step. `mirror`: nothing is
asked, the frontend stays in single-player mode and every port reads the same bundle of all devices (unattended tests with one keyboard). The keyboard
needs window focus. An unplugged controller reads neutral on its port only (`session.ports[].attached` and `detached_ticks`); plugging in a controller
with the same identity (vendor, product, version, crc16 and serial) gives its slot back to the lowest unplugged player without a dialog. The session
does not pause for either, and the host's Esc menu does not pause it (the local ports read neutral while it is open).

A live session needs no driver. Frame stepping is only the vehicle: the session ticks by itself from the first tick, the control file is read for `pause`,
`continue` and `quit` and need not exist, and `--game snowboardkids2` starts the game without a click on the launcher (the ROM must already be known to
the launcher: it is the same check as its Start button). `SK2_FRAME_STEP_CONTROL` and `SK2_FRAME_STEP_STATUS` are still required paths (the status file must
not exist yet; it is how a session is watched). The smallest in-process setup is therefore:

```bat
rem 2 players: the keyboard (the first device pressed) is port 0 and delayed by 2 frames, the pad is port 1 and local. Delete last run's files first.
set RUN=%~dp0live-run
if not exist "%RUN%" mkdir "%RUN%"
del /q "%RUN%\status.json" "%RUN%\status.json.tmp" "%RUN%\session.tape" "%RUN%\session.log" 2>nul
set SK2_FRAME_STEP=1
set SK2_FRAME_STEP_CONTROL=%RUN%\control.json
set SK2_FRAME_STEP_STATUS=%RUN%\status.json
set SK2_CHECKPOINT=1
set SK2_CHECKPOINT_LEAN=1
set SK2_ROLLBACK_SESSION=1
set SK2_ROLLBACK_SOURCE=live
set SK2_ROLLBACK_PLAYERS=2
set SK2_ROLLBACK_DELAY=2,0,0,0
set SK2_ROLLBACK_ASSIGN=modal
set SK2_ROLLBACK_PERIOD_US=33333
set SK2_ROLLBACK_TAPE_OUT=%RUN%\session.tape
set SK2_ROLLBACK_LOG=%RUN%\session.log
SnowboardKids2Recompiled.exe --game snowboardkids2
```

(The three `SK2_SESSION_*` pins keep their defaults; they matter only when two runs are compared.) Quit with Esc, then Quit, then Quit, with the window's
close button, with `python scripts/frame-step.py --control %RUN%\control.json --status %RUN%\status.json quit`, or (Linux, macOS) with SIGTERM/SIGINT: each
ends in `ultramodern::quit()`, the session writes its committed tape and the exit code is 0 (3 when the session halted or crossed a door). A quit asked for
from outside the guest threads is carried out by the idle coordinator at its next quiescent point, never while it is saving or restoring a checkpoint (a
save reads every parked guest's context: unwinding them under it crashed the game), and is forced after 5 seconds if the coordinator never gets there. A
killed or crashed process loses the tape, which is written at the end. Watch the run with `frame-step.py ... status` (`session.ports[]` says which port is
local, remote or CPU and which device it reads) and read `SK2_ROLLBACK_LOG` afterwards: one JSON line per tick (tick, head, lateness against the
deadline, sample step time, tick work time, rollback depth, hidden frames, stalled, deadline missed; where a stall went: `tail_ns`, the previous tick's
time after its work was measured (its log line, the status snapshot), `aqcall_ns`, the longest host audio-queue call, and `twr_ns`, the time spent
writing the `SK2_CHECKPOINT_TIMING` file; `wall_ms`, the wall clock of the line in milliseconds since 1970 UTC, to match a tick with the system's event
log or the other player's log; for a live source `snap`, how the tick found the published devices (0 fresh, 1 repeated: inputs held, 2 stale: inputs
neutral, 3 nothing published yet), and `snap_age_us`; `gfx_ns` and `present_ns`, the renderer's side of a frame: the longest display list drawn and
the longest picture presented since the previous line, so that a long visible frame can be told apart: a long `gfx_ns` or `present_ns` is the
renderer or the window system, a long `aqcall_ns` the audio device, neither of them the game's own frame or the scheduler of the PC; `slow`, present
only when there is something to say: every call into the host that took 20 ms or more since the previous line, as `{"n": name, "ms": duration,
"th": thread, "wall_ms": when it returned}`: `device_read`, `pad_read`, `sdl_events`, `notice_panel`, `netplay_screen` and `rumble_update` on the main
loop, `audio_queue` and `audio_remaining` where the game queues its sound, `display_list` and `present` on the renderer's thread, `net_poll`,
`net_submit`, `log_line` and `status_snapshot` on the tick thread. The log itself is written by a thread of its own: a slow disk does not cost a tick,
and a line that found no room in its queue is counted in the closing line as `log_dropped`) and a closing line with the session totals;
`python scripts/summarize-session-log.py session.log --status status.json` prints the distributions (median, p95, max), the rollback depth histogram and the
misses per minute, and checks the log against the closing line and the status.

What was run (Linux, one host, one build, llvmpipe under Xvfb with a private display per run, dummy audio, a zero save, an 800x600 window; keys injected
with `xdotool`; trace, determinism log and site audit on, so the ticks overran their period and only correctness is judged: no pacing number is claimed).
Fixtures (`ninja sk2-frame-step-tests`, `--rollback-live`, `--rollback-refusals`): one sample per tick and port against a fake device layer with per-tick log
sums, the committed branch against a straight replay of its tape for four delay vectors, pause/stall/overrun, a device detached and re-attached, the
startup refusals, two mutations (a wrong slot, two samples per tick) caught, and the assigning state. Real game, `ASSIGN=mirror`, started with `--game`
and no click, the BATTLE route of the scripted tapes pressed by the session's own head, about 430 race ticks, a quiet period, `frame-step.py quit`; every run
exits 0 with `committed_ok`, no save or restore refusal, no unsafe step and no halt, the committed tape has ports 0..H-1 non-neutral and the CPU ports
neutral, mispredictions only on the delayed ports, and `compare-correction.py --determinism` matches a straight replay of the committed tape
(`--straight` for `0,0,0,0`):

| Run | Ticks | Rollbacks (depth) | Mispredictions per port | Compared with the replay |
| --- | --- | --- | --- | --- |
| 2P `0,0,0,0` | 1447 | 0 | 0, 0, 0, 0 | 1448 frontiers, straight match |
| 2P `0,2,0,0` | 1473 | 259 (2) | 0, 259, 0, 0 | 1474 frontiers; 259 of 259 abandoned passes diverged |
| 2P `2,0,0,0` | 1473 | 265 (2) | 265, 0, 0, 0 | 1474; 265 of 265 |
| 3P `0,2,4,0` | 1513 | 427 (2: 88, 4: 339) | 0, 339, 339, 0 | 1514; 427 of 427 |
| 4P `0,2,2,2` | 1521 | 258 (2) | 0, 258, 258, 258 | 1522; 258 of 258 |

The modal path, 2P `0,2,0,0`, `ASSIGN=modal`, two keyboard players (player 1 with the default bindings, player 2 bound in `controls.json`): the dialog opened
before tick 0 (`session.state` `assigning`, tick 0), `space` and `plus` assigned the two keyboards, Confirm started the session with no further action (with
player 2 unbound it kept waiting and said "the keyboard of player 2 has no binding for A"); player 1's keys drove port 0 and player 2's port 1 only (different
streams, steering in opposite directions on the same frames); with A held on both players, the Esc menu made both ports read neutral for exactly the ticks it
was open (80 neutral records) and the inputs came back at once while the session kept ticking; the same comparison matched (1441 frontiers, 30 of 30 abandoned
passes diverged). Esc, Quit, Quit through the real UI, `frame-step.py quit` and SIGTERM each ended in exit 0 with the committed tape finalised and `stopped`.
Not shown: a real controller of any kind, unplugging and re-plugging one (the session side is fixture-tested with a fake device layer; the frontend side, the
identity and rebind code in `recompinput` and the `attached` hook, was compiled and exercised only with keyboards), the dialog driven by a pad, the Windows build, a hardware GPU, real-time pacing on any host, 3P/4P with more than one physical device, race end,
results and rematch under a live session.

#### Net session: 2 to 4 game processes in one rollback session over UDP (opt-in engineering)

`SK2_ROLLBACK_FEED=net` replaces the delay line by a network. Every process ("endpoint") owns one or more of the four ports: it samples those (its
own devices with `SK2_ROLLBACK_SOURCE=live`), sends them to every other endpoint and confirms them locally; the ports of the other endpoints arrive from
the transport (`include/sk2_net.hpp`: full mesh, plain UDP, redundancy and repair, start agreement, round trip and frame advantage, state hashes) whenever
the network delivers them and are predicted until then, exactly as a delayed port is predicted in loopback. There is no server, no NAT
traversal and no encryption. Every machine reaches every other machine's UDP port directly (a LAN, or a VPN such as Tailscale), except the
pairs that the session's routes hand to endpoint 0: two machines without a path to each other talk THROUGH THE HOST, which every machine
must reach in any case (`SK2_ROLLBACK_NET_ROUTES`, below; a lobby sets it by itself).

| Variable | Meaning |
| --- | --- |
| `SK2_ROLLBACK_NET_BIND=a.b.c.d:port` | this endpoint's UDP address (required; numeric, nothing is resolved) |
| `SK2_ROLLBACK_NET_PEERS=a0,a1[,a2[,a3]]` | the address of every endpoint in endpoint order, the same list on every machine (required; this endpoint's own entry is not used and may be `-`) |
| `SK2_ROLLBACK_NET_SELF=i` | this endpoint's place in that list (required) |
| `SK2_ROLLBACK_NET_PORTS=o0,o1,o2,o3` | the owner of each port, an endpoint index or `-` for nobody (a CPU racer); the same on every machine (required). Every endpoint owns at least one port, and the owned ports are the first ones. `SK2_ROLLBACK_PLAYERS` is optional here and must equal their number |
| `SK2_ROLLBACK_INPUT_DELAY=d` | 0..8 (default 1), the same on every machine: what is sampled at tick t is the input of frame t + d. A remote input that takes up to d frames to arrive needs no prediction; the price is d frames of local input lag. Choose it by the round trip (`session.net.peers[].rtt_us`): 1 up to 46 ms, 2 up to 113 ms, 3 up to 180 ms, 4 beyond (`sk2::net::auto_input_delay`: the smallest d with half the round trip plus 10 ms inside d ticks). With too small a delay the other player's input arrives just after the tick that needs it and almost every change of it is predicted wrongly and corrected: a real session at 63 ms with delay 1 rolled back in 23% of the ticks of one machine; delay 2 would have left about one late frame in ten thousand. The netplay lobby's host makes this choice by itself (`lobby_delay_auto`: from the largest round trip to a member in the last two seconds, and it is part of the start message); here it is a number |
| `SK2_ROLLBACK_COMMIT_HASH_EVERY=K` | 1..255 (default 30), the same on every machine: the state is hashed and compared at frontiers that are multiples of K |
| `SK2_ROLLBACK_NET_TIMEOUT_MS` | 1000..60000 (default 10000): a peer that stays silent this long is given up |
| `SK2_ROLLBACK_NET_IMPAIR=delay_ms,jitter_ms,loss_percent[,seed]` | tests: everything this endpoint sends is delayed by delay + [0, jitter] ms and lost with that probability |
| `SK2_ROLLBACK_NET_ROUTES=a-b[,c-d...]` | the pairs of endpoints (1..3, never 0) that talk through endpoint 0 instead of directly, e.g. `1-2` or, for a pure star, `1-2,1-3,2-3`; `-` or absent: none. The same on every endpoint (it is part of the identity: "the rollback window or the routes differ"). A lobby's START sets it |
| `SK2_ROLLBACK_NET_RELAY_SESSION=<1..4294967295>` | the number that marks the relayed datagrams of this session; written by a lobby into `session-env.txt` (its session nonce). Absent: derived from the routes |
| `SK2_NET_TEST_BLOCK=<endpoint>[,<endpoint>...]` | tests: this program sends nothing directly to those endpoints and drops what comes directly from them, in the lobby (its probes) and in the session, as if there were no network path. In netplay mode the numbers are places in the roster and the program's own place is ignored, so `1,2,3` on every joiner makes a star whatever the order of joining |

Refused at startup: any of these without `FEED=net`; a malformed address, list or port map; `SK2_ROLLBACK_DELAY` (a remote input has no fixed delay:
use the input delay); an unpaced session; `SK2_ROLLBACK_START_PAUSED`. `pause` is ignored while a net session runs (the reason is left in
`session.last_refusal`): the peers would stall and then give this machine up. With `live` and one local port no assignment dialog opens and every device
drives that port; with two or more local ports the dialog binds one device to each, in port order. `SK2_ROLLBACK_SOURCE=tape:<path>` works too and is
what the tests use: the local ports, the ports nobody owns and the frame-level fields are read from the tape, the other ports come from the network, and
the session ends by itself at the end of the tape.

Before tick 0 (`session.state`): `boot`, `assigning` (the dialog, when there is one), `connecting` (waiting for every peer; who is linked and ready is in
`session.net.peers`), `starting` (the start instant every endpoint agreed on is known), then `running`. In `connecting` the endpoints compare an identity
digest; a difference stops every machine that sees it with a message that names the peer and the item, for example
`net session: identity mismatch with endpoint 1: the initial save differs`. The items: the session and protocol version, the ROM, the initial save, the
mods, the executable (not compared when a lobby found that the players' builds differ, see "Different builds" below, or when
`SK2_INPUT_ALLOW_BUILD_DIFFERENCE=1` is set on every machine of a session without a lobby), the three session pins, the tick period with the
input delay and the source kind, the rollback window; and, compared by the transport itself, the endpoint count, the port map and the hash interval.
A machine that is waiting when another one refuses is told and stops too (`endpoint 0 refused the session before the start ...` when it could not see
the difference itself). A machine whose session has stopped (refused, halted or finished) still answers while its program is open: one that is started
after that is told within a second and stops too (`... refused the session before the start (it reported that its session is over)`, or the identity
message when it differs itself). Only when the other programs have been closed does a late machine wait in `connecting`; quit it by hand.

While running:

- **Lateness.** A remote input may arrive any number of frames late. A frame with a predicted input is advanced only while it is less than W
  (`SK2_ROLLBACK_WINDOW`) frames past the oldest frame with an unconfirmed input, so the ring slot to return to is always there and no rollback is deeper
  than W. When that stops the frames for more than a tick or two, the tick itself is repeated (`session.net.held_ticks`): nothing is sampled meanwhile and
  the game continues from where it stood when the inputs come.
- **Time sync.** Both machines produce frame f at the same tick, so how long after its own frame f a machine sees the peer's frame f is the one-way
  latency plus the offset of its tick clock; the peer measures the latency minus that offset, and reports it four times a second. Half the difference is
  how far a machine's tick clock is ahead of the peer's (`session.net.lead` in frames; `session.net.peers[].local_advantage_us` and
  `remote_advantage_us`; each side takes the smallest of its last 8 frames, so a delayed datagram does not count, and a peer whose frame is overdue
  counts as that late at once). A machine that is more than 0.1 frame (3.3 ms) ahead makes each tick longer by lead/32 of a period (at most 1/8); a
  machine that is behind does nothing. No tick is skipped and nothing committed changes. At zero offset both machines see each other's inputs equally
  early. (The first version counted frames, which cannot see less than a frame, and left alone what was below 0.75 frame: in a real session one PC
  stayed 0.3 frame ahead from start to end and took 2569 rollbacks, the other 200.)
- **Desync detection.** At every frontier that is a multiple of K the state is hashed: guest RAM over the checkpoint extents (the bytes of the trace's
  `rdram_hash`) and the digest of every checkpoint domain except `overlays` (it depends on the build) and `sk2_audit` (it depends on which diagnostics
  are on). The value is sent once every input below the frontier is confirmed and the rollback that their arrival caused has run. A difference stops
  every machine with `net session: desync at frame N: ...`.
- **The end.** A peer that leaves, falls silent for the timeout, or cannot keep up with acknowledgements ends the session for every machine, with its
  number in the message (`endpoint 1 left the session`, `endpoint 1 timed out (no datagram for 10004 ms)`). The committed tape of each machine holds
  exactly the frames that every port confirmed there; two machines' tapes are byte-equal in the records both committed. A halted session exits with 3.

The status has `session.feed` and `session.net`: `transport`, `self`, `endpoints`, `port_owner`, `input_delay`, `hash_every`, `lead`, `stretched_ticks`,
`stretch_total_us`, `held_ticks`, `hashes_taken`, `hashes_submitted`, `hashes_skipped`, `hash_submitted_frame`, `hash_ms`, `malformed`, `foreign`, and per
peer `linked`, `ready`, `started`, `silent`, `gone`, `rtt_us`, `rtt_min_us`, `local_advantage`, `remote_advantage`, `lag_last`, `lag_max` (the tick a
remote frame arrived in minus that frame), the datagram, byte, frame and repair counters, `hashes_compared`, `hash_verified` and `hash_verified_frame`. The
per-tick log has `hold`, `lead`, `stretch_us`, `rlag`, `rtt_us`, `nrep` and `hver` on every line; `scripts/summarize-session-log.py` summarises them.

Two machines, one player each (port 0 on machine A, port 1 on machine B; ports 2 and 3 are CPU racers). Put each machine's own address in `MY` and the
other's in `PEER`; the same build, ROM, save file, mods and `SK2_SESSION_*` pins on both; UDP port 47800 open in the firewall of both. Start both
programs in any order: each waits in `connecting` for the other.

The pins of a netplay session go by the number of players, so that with `SK2_VIEW=own` every machine shows its own player's pane as a full 16:9
picture (README "Own view"). They are part of the session's identity: every machine sets the same three, or the session is refused at the start.

| players | `SK2_SESSION_ASPECT` | `SK2_SESSION_HUD_ASPECT` | `SK2_SESSION_2P_SPLIT` | the panes |
|---|---|---|---|---|
| 2 | `32:9` | `clamp16x9` | `vertical` | left and right half, each 16:9 |
| 3, 4 | `16:9` | `clamp16x9` | `vertical` (not used) | quadrants, each 16:9 |

`SK2_VIEW=own` is local (not identity; each player may choose), and without it the window shows the whole split frame, which for two players is
32:9 wide. The netplay lobby sets the pins from the number of members and starts every machine in own view; here they are written out.

```bat
rem Machine A (endpoint 0, port 0).
set MY=192.168.1.20
set PEER=192.168.1.21
set RUN=%~dp0net-run
if not exist "%RUN%" mkdir "%RUN%"
del /q "%RUN%\status.json" "%RUN%\status.json.tmp" "%RUN%\session.tape" "%RUN%\session.log" 2>nul
set SK2_FRAME_STEP=1
set SK2_FRAME_STEP_CONTROL=%RUN%\control.json
set SK2_FRAME_STEP_STATUS=%RUN%\status.json
set SK2_CHECKPOINT=1
set SK2_CHECKPOINT_LEAN=1
set SK2_ROLLBACK_SESSION=1
set SK2_ROLLBACK_SOURCE=live
set SK2_ROLLBACK_FEED=net
set SK2_ROLLBACK_NET_BIND=%MY%:47800
set SK2_ROLLBACK_NET_PEERS=%MY%:47800,%PEER%:47800
set SK2_ROLLBACK_NET_SELF=0
set SK2_ROLLBACK_NET_PORTS=0,1,-,-
rem 1 on a LAN; over the internet by the round trip: 2 from 47 ms, 3 from 114 ms (the table above)
set SK2_ROLLBACK_INPUT_DELAY=1
set SK2_ROLLBACK_PERIOD_US=33333
set SK2_ROLLBACK_TAPE_OUT=%RUN%\session.tape
set SK2_ROLLBACK_LOG=%RUN%\session.log
set SK2_SESSION_ASPECT=32:9
set SK2_SESSION_HUD_ASPECT=clamp16x9
set SK2_SESSION_2P_SPLIT=vertical
set SK2_VIEW=own
SnowboardKids2Recompiled.exe --game snowboardkids2
```

```bat
rem Machine B (endpoint 1, port 1): the same block as machine A; only the two addresses, PEERS and SELF differ.
set MY=192.168.1.21
set PEER=192.168.1.20
rem ... the lines from "set RUN" to "set SK2_ROLLBACK_FEED=net" as on machine A ...
set SK2_ROLLBACK_NET_BIND=%MY%:47800
set SK2_ROLLBACK_NET_PEERS=%PEER%:47800,%MY%:47800
set SK2_ROLLBACK_NET_SELF=1
rem ... the lines from "set SK2_ROLLBACK_NET_PORTS" to the end as on machine A ...
```

`SK2_ROLLBACK_NET_PEERS` is the same list on both machines (endpoint 0's address first); only `BIND` and `SELF` differ. Watch `status.json`:
`session.state` goes from `connecting` to `running` on both at the same instant, `session.net.peers[0].rtt_us` is the round trip, and
`hash_verified_frame` grows by K every K frames. After the session, `python scripts/summarize-session-log.py net-run\session.log` on each machine, and the
two `session.tape` files replay to the same race on either machine (`SK2_INPUT_REPLAY`).

Shown (Linux, llvmpipe, every process on its own private display with a fresh profile, real UDP on 127.0.0.1, a tape source,
`SK2_ROLLBACK_NET_IMPAIR=25,30,2`: 40±15 ms one way and 2% loss): 2 processes on the 2P battle tape and on its busy variant, 3 on the 3P tape, 4 on the 4P
tape and on its busy variant, and 2 processes with 2 players each on the 4P tape. Every process ended `done` with exit 0, committed a tape whose records
equal the authored tape for all four ports, matched the straight replay of that tape with `compare-correction.py --determinism` (1777 to 1828 frontiers;
34 to 357 rollbacks per process, up to depth 7), and compared 60 or 61 state hashes equal with every peer (one digest took 1.1 to 1.6 ms on average
there). A rollback in the very last tick needs a reference that replays two records more, as in a loopback session. A different `SK2_SESSION_ASPECT`
on one side stopped both processes before tick 0 with "the session pins differ"; a tape whose frame-level fields were changed from frame 1400 on one
side stopped both with `desync at frame 1410`, each with a finalised tape. Fixtures (`sk2-net-session-test`, part of `sk2-hardening-tests`): five
topologies on a clean link and under delay, 2% and 20% loss, reordering, a 600 ms outage, input delays 0 to 8, clocks 2% apart, a machine that dies,
one that quits, eight identity differences, a state that goes wrong on one machine, and live devices through a fake device layer, with four controls that
must fail and do. Not shown: the Windows build, two real machines, a real network, real devices over the net, a hardware GPU, real-time pacing on any
host, and a session between two different builds. A session without a lobby starts one only with `SK2_INPUT_ALLOW_BUILD_DIFFERENCE=1` on every
machine; a lobby allows it by itself when the games report different builds ("Different builds" below).
One comparison across builds exists: the Windows clang-cl build replayed the scripted 4P tape and matched the Linux reference at every frontier with only
`overlays` excluded (both builds before `38-logical-ai-deficit`, whose references no longer compare with later builds). That is evidence for one
tape, not a licence: a cross-build session may still report a desync that is none.

What the player sees while a session is not running. While it waits (`assigning`, `connecting`, `starting`) or has stopped (`halted`), the
window shows a panel with the same text as the window title's headline, and the status file carries it as `session.notice` (`headline`,
`lines`, `stopped`): what the game waits for, its own address, every other player's address and whether it answers, is connected or is
ready, how long it has waited, and `Press Esc, then Quit, to cancel`; after a stop, the reason in plain words (`Player 2 left the session.`,
`Lost the connection to player 2.`, `The two games no longer agree (desync). Please send both run folders.`, ...) with the exact reason
below it and `Press Esc, then Quit, to close the game`. The game does not close by itself after a stop: the reason stays readable, the
tape is finalised by the normal quit and the exit code is 3 as before. The panel is presentation only (`include/sk2_session_notice.hpp`
is a pure function of the published status; `src/main/main.cpp` draws it on the main thread and it takes no input); the session never reads
it. `session.error_kind` names the class of a stop (`left`, `peer_error`, `peer_refused`, `timeout`, `desync`, `identity`, `version`,
`start`, `internal`). A live session that is refused before it begins (the address cannot be bound, ...) stays open, `halted` with
`error_kind` `start` and no tape, so that the reason can be read (exit code 1 after the quit, as for every refused start); a tape-source
session still ends at once with the reason on stderr. A bind failure says what is wrong and keeps the code: `cannot use address
A.B.C.D:P: it is not an address of this PC (bind failed, socket error 10049)`, `port P is already in use on this PC ...`, `not allowed to
open port P (firewall or permissions) ...`. While connecting, datagrams that come from a listed address but name another sender or
addressee are counted per endpoint (`net.peers[].misaddressed`, with the last header) and the panel says so: two games started with the
same player number each report `that game was started with the same player number as this one`; datagrams from an address that is in no
list are `net.strangers` with the last address in `net.stranger`. Fixtures: `sk2-session-notice-test`, group `same-index` of
`sk2-net-test`, the bind texts in `sk2-net-udp-test`, case 9b of `sk2-net-session-test`. Seen in the real game on Linux only.

#### Netplay: host or join from the launcher (experimental)

The launcher has a **Netplay** entry. One player hosts, one to three others join with the host's address, the host presses Start, and everybody
is in the Battle mode's character select: a net session (the section above) that nobody had to configure. One player per PC.

- **Netplay** restarts the program once into netplay mode (a session needs frame stepping and checkpoints from the first instruction of the
  program, so it cannot be switched on later). The window comes back where it was, a few seconds later, on the Netplay screen. `--netplay` on the
  command line, or `SK2_NETPLAY=1`, starts there directly. **Back** restarts into the normal launcher; in netplay mode the launcher has no plain
  "Start game" (its entries are Netplay and Single player, which is the same restart).
- **The ROM comes first.** Netplay needs your ROM stored like every other start (`snowboardkids2.n64.us.z64` in the app folder; a new
  folder with `portable.txt` has none yet). Started with `--netplay` and no ROM stored, or with a stored file that was damaged and has been
  removed at the start, the Netplay screen does not open: the launcher stays in front with **Select ROM** as its first entry, and the
  Netplay screen opens by itself the moment a ROM has been accepted. No lobby can be entered and no session started without a ROM (`Select
  your ROM first: ...`; the status file `netplay-status.json` carries the same sentence for an unattended start). If the stored file
  disappears while the program runs, the start of the game says `Error opening stored ROM! ...` and the program ends (exit status 1); the
  other players' games then stop waiting for that player after the connect timeout.
- **Another version.** A game whose lobby version differs is refused (its own screen says so). The host is told too, for a quarter of a
  minute: `A game of another version tried to join (lobby version N, this game has M): that player needs this version of the game.`
- **Host a game** opens UDP port 7000 (another port can be typed when it is taken) and shows ONE address to tell the other players, with its
  port (`100.64.0.5:7000`) and a **Copy address** button that puts it on the clipboard: the Tailscale address (100.64.0.0/10) when the PC has
  one, else the address of the adapter the PC reaches the internet by. The PC's other addresses are on a smaller line below it. Then the
  players appear as they join, with their round trip. **Join a game** asks for the host's address: type it or paste it (Ctrl+V), then click
  Connect or press Enter. Blanks around it do not matter and `:7000` may be left out; the last address is remembered. A fifth player is told
  that the lobby is full; one who comes after the start gets no answer (the screen then says that the game may have started already).
- **Different builds** (a Windows and a Linux player, or two builds of one system): every game tells the lobby which build it is, and nobody
  has to set anything. A player whose build is not the host's is marked in the roster (`Player 3: ..., Linux build`, or `different build`
  when it is the same system), and every lobby screen says once: `Mixed builds: less tested. If the games ever disagree, the game stops with
  a 'desync' message.` Start works as always; the host's start then tells every game not to compare the program files. Everything else is
  still compared (ROM, save, mods, pins, timing), and during play the games still exchange their state hashes: a disagreement stops the game
  with the desync message, which then also names the mixed builds as the likely reason. When all builds are equal nothing changes: the
  program files are compared as strictly as before, and a game that told the lobby a wrong build is refused when the session starts
  (`the executable differs`). This needs the lobby of this version on every PC (lobby version 3; 4 in a room of a relay server): an older
  game is told `different versions`. `SK2_INPUT_ALLOW_BUILD_DIFFERENCE=1` remains for developers; in a lobby one game with it is enough.
  Shown on fixtures only; what has been seen of a real Windows game against a real Linux game is in the builders' notes, not here.
- **Input delay**: `Auto` (default) takes it from the round trip of the slowest pair of players, by the table of
  `SK2_ROLLBACK_INPUT_DELAY` above (1 up to 46 ms, 2 up to 113 ms, 3 up to 180 ms, 4 beyond); the host can set 1 to 4 by hand. Every player sees
  the host's choice. A pair's round trip is the median of its last eight measurements (two seconds), not the largest: one late answer,
  from a game that stood still for a moment, does not set the delay of a whole session; a path that is slow for a second does.
- **View**: with TWO players every PC shows its own player's pane as a full picture (README "Own view"); there is no choice, because the
  2-player frame is two 16:9 panes side by side (32:9) and a window shows that squeezed. With three or four players a **View** button appears
  in the lobby: `my screen only` (default) or `split screen` (the whole frame as the game draws it). It is each player's own choice, nobody
  else is told, and the session's pins (the table above: two players 32:9, three and four 16:9) do not depend on it. `SK2_VIEW` on the
  command line overrides it in every case.
- **Start** (the host, with 2 to 4 players): every program runs the same scripted way from power-on to the Battle character select by itself
  (`SK2_ROLLBACK_PROLOGUE=battle+:N`: 814, 833 or 845 frames for 2, 3 or 4 players, a few seconds, not shown: a panel says "Starting the
  game"), then they connect on the lobby's sockets and compare their state there; from the character select on every player plays. The host
  is player 1, the others are players 2 to 4 in the order they joined; the remaining racers are CPU.
- **Everything is unlocked in a netplay game**: all 15 course slots of Battle, every board (Balance, Trick and Speed Board L1 to L3 and the
  nine Special Boards) and the three hidden characters. The scripted way enters the game's own unlock code on the title menu, as a player
  can on a console (Z, B, C-Up, D-Down, stick Left, stick Right, D-Up, R, Z, A): nothing of the game is changed and no save file is involved.
  The game keeps this in memory for the netplay game only; going back to the game's title screen brings the fresh state back (the host can
  enter the code there by hand).
  Every player needs this version when a game of this version hosts: an earlier version does not know this way to the Battle menu and stays
  on its Netplay screen with "Rollback session refused: SK2_ROLLBACK_PROLOGUE must be ...", and the others are told after 30 seconds that
  the player did not connect, with a line about versions. When the earlier version hosts, the game starts as before, without the unlocked
  content.
- The save file is not used and not written in netplay mode: every program starts from the empty save in memory (`SK2_SAVE_MEMORY=1`), which is
  what makes the players' games equal. The single-player progress is untouched.
- Sound: netplay mode keeps 120 ms of sound queued instead of the 60 ms of a local session (`SK2_ROLLBACK_AUDIO_TARGET_MS`, which still
  overrides it): over a network a gap of more than 100 ms between two frames is common, and each one ran the 60 ms queue dry in a real
  session. The price is 60 ms more between a frame and its sound. A session started by the environment keeps 60.
- Every run has a folder `netplay-runs/run-<date>-<time>/` in the app folder: `status.json`, `netplay-status.json` (the lobby), `session.tape`,
  `session.log`, and `session-env.txt` (the same session as `SK2_ROLLBACK_*` and `SK2_SESSION_*` variables, for the command line). When
  something goes wrong, these folders of all players are what to send. `netplay.json` in the app folder remembers the port, the host's address,
  the input delay choice and the view.
- A package can name its relay server: `netplay-defaults.json` beside `assets/`, `{"server_address": "relay.example.net"}` (a name or
  `a.b.c.d`, `:port` only when it is not 7480). "Through a server" then starts with that address, and an empty field uses it. The game never
  writes the file, and `netplay.json` keeps only a server the player typed himself, so a later package can name another one.
- A player who quits (Esc, Quit) ends the session for everybody, as in a net session; the others read why on the screen and quit the same way.
  There is no return to the lobby from a running game yet: start the program again and choose Netplay (the address is still there).
- **Who must reach whom.** Every player needs a network path to the HOST only. With three or four players the games check in the lobby
  whether they also reach each other (a small probe every quarter of a second; two seconds without an answer mean "no path"), and the roster
  says for every pair `directly (31 ms)`, `through the host (about 54 ms)` or `checking...`. A pair without a direct path is carried by the
  host's game: its datagrams go to the host in an envelope and the host passes them on at once, from a thread of its own, without looking
  inside. So with Tailscale it is enough that every friend can reach the host's machine; the friends need not share their machines with
  each other. A pair is direct only when both games found it so, and a pair that is still being checked when the host presses Start goes
  through the host (that always works; it costs the detour). The price of the detour is its latency: host-to-A plus host-to-B instead of
  A-to-B. The automatic input delay goes by the slowest pair of the whole lobby, relayed pairs included. A pair slower than input delay 4
  covers (about 246 ms there and back) is marked "slow: expect corrections", one slower than the rollback window can absorb (about 780 ms)
  "too slow"; the host can start all the same. If the host's game stops, the players who talked through it lose each other as well: the
  notice names the host.

For tests the same actions can be given without the screen: `SK2_LOBBY_AUTO=host:N` (start when N players are there and the lobby knows how
every pair of them talks: directly or through the host) or
`SK2_LOBBY_AUTO=join:<address>`, `SK2_LOBBY_PORT=<port>` for the host's port, `SK2_NETPLAY_RUN_FOLDER=<folder>` instead of a dated one, and
`SK2_LOBBY_TAPE=<tape>`: after the prologue the local player's inputs come from that tape instead of the devices (the tape must begin with the
prologue), and `SK2_LOBBY_PROLOGUE=battle` (the host): the way without the unlock code (`battle:N`: 764, 783 or 795 frames, a fresh save's
6 courses and 3 boards), which is what the authored `battle-Np` tapes begin with; the default is `battle+`. `SK2_ROLLBACK_SOURCE=lobby` is
what netplay mode sets for the session: nothing is installed
until the lobby has a start message. `SK2_ROLLBACK_NET_CONNECT_TIMEOUT_MS` (0..600000, default 0 = wait for ever; a lobby's session: 30000):
before the start a peer that has not been heard for this long ends the wait; one that answers but is not ready yet (a slower PC still in its
prologue) is waited for.

Seen in the real game on Linux only (two, three and four processes on one machine; three with one pair through the host). Not verified:
Windows (the restart there is `CreateProcessW` with `--wait-pid`), two or more real machines, a NAT between a player and the HOST (use
Tailscale or a LAN, or forward the host's UDP port; there is no hole punching and no encryption, and the relay is the host's game, not a
server).

#### Netplay through a relay server (experimental)

For players of whom nobody can be reached from outside (no Tailscale, no forwarded port at the host's): somebody runs a small **relay
server**, everybody connects to it, and one player hosts the lobby in a **room** on it. Only the server's owner forwards a port. The direct
**Host a game** / **Join a game** of the section above is unchanged and is the better way where it works (Tailscale, one LAN).

- **In the game:** Netplay, then **Through a server**. Type the server's address: numbers like `203.0.113.5`, or a name such as a
  dynamic-DNS name; `:7480` may be left out. It is remembered. Then **Host a game** or **Join a game**.
  - The host's screen shows a **room code** like `K7Q2-M9XD` with a **Copy code** button. The others type or paste the code; small letters,
    blanks and the dash do not matter. A code ends when the host leaves or the game starts.
  - Roster, input delay, Start, the way to the Battle character select and the view are as in a direct lobby.
- **The owner plays too:** on the PC the server runs on, type `127.0.0.1` as the server's address (many routers do not let a PC reach its
  own public address). The friends type the public address.
- **Who talks how.** In a room every pair of players is checked, the host's pairs too: the games send each other probes at the address the
  server sees each of them at, and where both sides get answers (most home routers allow that when both send at once) the pair talks
  **directly** for the whole game. A pair that gets no answer for two seconds, or that is still being checked when the host starts, talks
  **through the server**; the roster says which (`1 and 2 directly (31 ms)`, `1 and 3 through the server (about 80 ms)`). A pair through
  the server costs the detour: one player's way to the server plus the other's. The input delay goes by the slowest pair, as before.
  The owner on the server's PC always talks through the server (it is at his elbow). Two players behind the SAME router will usually go
  through the server as well, whatever the distance: use a direct lobby for those.
- **What the server does.** It keeps rooms (a code, up to four players, where each one's datagrams come from) and passes on what the games
  give it for each other, at once, without reading it. The lobby itself stays in the host's game. Paths are fixed at the start and are
  part of what the games must agree on; the server's address is not (the owner uses another one than his friends).
- **When something is wrong**, the screen says it: `The server at ... does not answer` after two seconds without an answer (the address,
  the server not running, its port not forwarded; the game goes on asking until you cancel), `There is no room with that code on that
  server`, `That room is full (4 players)`, `That game has started already` (these three leave the code on the screen, to correct it),
  `The server has no free room`, `The server at ... asks to wait a moment`, `This game and the server are different versions`,
  `The server no longer answers. The room is gone.`, `The host closed the room.` During a game, a player who came through the server and is
  not heard for ten seconds is reported as `Lost the connection to player N (it came through the server: the server may have stopped)`,
  and that ends the session for everybody, like every lost player. A game in which every pair is direct does not notice that the server
  stopped.

For tests: `SK2_LOBBY_AUTO=server-host:N@<server>` (a room for N players; starts when they are there and every pair is decided) and
`SK2_LOBBY_AUTO=server-join:<code>@<server>`; the code a host got is in `netplay-status.json` (`room.code`). In a room
`SK2_NET_TEST_BLOCK` may name place 0 (the host) too, so that every pair, the host's included, goes through the server. A session that
ran through a server cannot be repeated from `session-env.txt` (a seat in a room exists only while the room does); the file says so.
`SK2_LOBBY_TEST_PLATFORM=windows|linux|macos` (either kind of lobby) makes a game tell the lobby that it is another build of that system,
so that one program file can show a lobby of different builds; `netplay-status.json` has `lobby.roster[k].build` and `.platform` and
`lobby.mixed_builds`, and the session's `status.json` has `session.net.any_build: true` when the start said so.

##### Running a relay server

`sk2-relay-server` is a console program: no game, no ROM, no window, no file but an optional log. It is built from the network library
alone, on Windows and Linux alike:

```
cmake -G Ninja -S tests/net -B build-net -DCMAKE_BUILD_TYPE=Release      (Windows: add -DCMAKE_CXX_COMPILER=clang-cl)
ninja -C build-net sk2-relay-server
build-net/sk2-relay-server                 (options: --port N, default 7480; --max-rooms N, default 64; --log FILE; --help)
```

1. **Start it.** It prints the port, this PC's own addresses, and one line each time a room is opened or closed, a player joins or
   leaves and a game starts, with the time; once a minute, while something changes, a line with the rooms, the players and the datagrams
   it passed on.
2. **Forward the port.** On the router: UDP 7480 (or the port you chose) to this PC's address, the one the program prints. Allow the
   program in the firewall when Windows asks (private AND public networks).
3. **Tell your friends** the PUBLIC address of your router (the program cannot know it; a "what is my IP" site shows it) or your
   dynamic-DNS name, and the port if it is not 7480. You yourself type `127.0.0.1` in the game.
4. **Stop it** with Ctrl+C. Rooms and games that go through it end with it; nothing is kept.

**Is it working?**

- When you host a game through `127.0.0.1`, the server's window says `room XXXX-XXXX opened by 127.0.0.1:...`. If not, the game is not
  reaching the server: is it running, is the port in the game the one the server prints?
- Each friend who joins appears as a line `player N joined from <address>`. That address is the friend's router as the internet sees it.
  When the host presses Start: `the game started with N players`; while you play, `datagrams forwarded` in the summary line grows if
  any pair goes through the server (yours always does).
- A friend who sees `The server at ... does not answer`: (1) the port forward (UDP, the right port, to THIS PC's address: it changes when
  the router gives the PC another one); (2) the firewall of this PC; (3) the address: it must be your PUBLIC one, not `192.168...` or
  `10...`; (4) your internet provider may give you an address that is shared with other customers (the router's own "internet address" then
  differs from what a "what is my IP" site shows): a forward cannot work then, and the server has to run somewhere else.
- `refused` in the summary line counts datagrams that were not for the server or broke a rule. A few are normal on an open port.

**What an open port means.** Everything is plain and unauthenticated; do not treat it as a security boundary.

- The server never reads a file, starts nothing and keeps nothing but the log you ask for: it reads fixed-size fields and passes datagrams
  on between the members of one room. Whoever runs it (and anybody on the network path) can see the players' addresses and their inputs.
- A stranger who finds the port can ask for rooms, within limits (10 requests at once per address, then one a second; 64 rooms, 4 players
  each). He
  cannot enter a room without its code (8 characters of 30: with every room open and the limit of 50 wrong codes a second for all askers
  together, a guess hits some room after about six and a half years on average), cannot send into a room he is not in, and cannot use the
  server against others: it never answers with more than it was sent (one answer at most, and a smaller one, until the asker has shown
  that it really receives at its address), and it creates nothing before that.
- Players who do not send for 10 seconds in the lobby (30 once the game has started) are dropped; a room without traffic for 30 seconds
  ends.

Shown on fixtures and on this machine only: the room protocol and the server on a simulated network and over real UDP on 127.0.0.1 (every
refusal and limit, 40 one-line mutants of the checks all caught; the server adds well under a millisecond per datagram here), lobbies and
sessions through the server with every pair, some pairs and no pair relayed, under loss and a blackout, with the owner on the server's PC,
with a player whose router changes his port, and with the server stopping. Not verified: the program on Windows, a real router and port
forward, players in different networks, how often real routers let two players through to each other directly.

### Controller tapes (record/replay)

A controller tape records the raw controller results at the guest's input
boundary, once per main-thread tick including menus and loading: the fresh/stale
read flag, the present/connected masks and, for all four pads, the raw 16-bit
buttons, signed 8-bit stick axes and OS error byte. Replay supplies these values
before the game derives edges, repeats and stick pseudo-buttons, so those paths run
as originally recorded; replay is by main tick, never by host time or render
frame. Tapes are exclusive-create files (`include/sk2_input.hpp`,
`src/game/input.cpp`). The tape subsystem never writes the ROM or saves.

Set exactly one tape path before launching; recording also works without a
diagnostic log:

```sh
SK2_INPUT_RECORD=controls.bin SK2_DETERMINISM_LOG=record.ndjson ./SnowboardKids2Recompiled
SK2_INPUT_REPLAY=controls.bin SK2_DETERMINISM_LOG=replay.ndjson ./SnowboardKids2Recompiled
```

PowerShell uses `$env:SK2_INPUT_RECORD = "controls.bin"` or
`$env:SK2_INPUT_REPLAY = "controls.bin"` (remove the other variable first).
Start both runs from identical effective save images, preferably isolated
`APP_FOLDER_PATH` profiles seeded from the same pre-recording save. Recording
finalizes on normal quit; replay quits automatically before an extra input tick
at EOF. Errors and early replay quits exit unsuccessfully.

Only boot capture/replay is supported: arming occurs at `mainThreadEntrypoint`
entry and the first `processControllerInputs` entry must still have tick zero,
the initialized frame counters and zero processed input buffers. Mid-session
starts and quicksave restoration are unsupported. Physical polling, its command
ring and platform/UI controls remain live; only guest-consumed input is replaced.
To replay a different executable (including a Windows/Linux comparison), set
`SK2_INPUT_ALLOW_BUILD_DIFFERENCE=1`; it never overrides ROM, mods, save, tape
format or starting-tick compatibility. Pass `--allow-identity-difference` to the
diagnostic comparator for that cross-build experiment.

A tape is validated completely before the first replayed tick: magic, version,
whole records, footer, tick count, FNV-1a-64 integrity hash (a diagnostic, not
authenticity), nonzero length and well-formed masks. Truncated, trailing, malformed,
empty, incomplete or overflowing tapes are refused. At the end of the tape, on a
tick mismatch or on any error, replay stops the game; it never falls back to
neutral or physical input, and a replay that ends before consuming every tick is
recorded as incomplete. A whole tape (header, records and footer) is limited to
64 MiB, about 2.9 million ticks: recording fails with a sticky error before
exceeding it, and replay refuses larger files.

Replay does not restore state. The tape header records and replay enforces its
start assumptions: the starting 16-bit game tick, ROM and mod identity, and the
initial save identity (an FNV hash and size of the effective boot EEPROM bytes; a
missing save is the zero-filled image). Build version and executable hash must
also match unless the explicit build override is given, which covers only those two
fields. Operating system, architecture and compiler are provenance only, so the
same tape can be replayed natively on WSL Linux and Windows.

With a tape active, the determinism recording is format version 3. Its header
has an `input` object (`mode` is `record` or `replay`; a rollback session's committed tape is written as a recording, so its log says `record`; plus `tape_id`, `format`,
`start_tick`, `rom_hash`, `mods_hash`, `initial_save_hash`, `initial_save_size`,
the live and tape builds, and descriptive boot state), and its completion footer
has the tape result (`mode`, `tape_hash`, `frames`, `consumed`, `complete`,
`error`). Version 3 may also carry the events schema. The comparator requires
matching tape identity, `tape_hash`, `frames` and `consumed`, ignores `mode`, and
rejects partial or incomplete replays. A record run and a replay of its tape
therefore compare normally; a run with a tape and one without are refused unless
`--allow-identity-difference` is given. Matching input still proves nothing
about full determinism.

### Input and message-delivery audits (opt-in, format version 4)

Audits record what the guest actually received at two serialized observation
points, independently of whether a race exists: the applied controller words
around the original input derivation, and every external message-queue delivery
decision. They are context for locating the earliest divergence, not a proof
of determinism, and logging perturbs timing. Set both variables (audits require
a log; a tape is optional):

```sh
SK2_DETERMINISM_LOG=audit.ndjson SK2_DETERMINISM_AUDITS=1 ./SnowboardKids2Recompiled
SK2_INPUT_RECORD=controls.bin SK2_DETERMINISM_LOG=rec.ndjson SK2_DETERMINISM_AUDITS=1 ./SnowboardKids2Recompiled
SK2_INPUT_REPLAY=controls.bin SK2_DETERMINISM_LOG=rep.ndjson SK2_DETERMINISM_AUDITS=1 ./SnowboardKids2Recompiled
```

PowerShell: `$env:SK2_DETERMINISM_AUDITS = "1"`. Without it the version 1, 2
and 3 files are unchanged. A version 4 header adds `audits` (schema version,
clock, scope and field lists; capture starts at the first input prepare, so
earlier guest setup is not captured); `events` and `input` stay optional. The
absolute input-boundary clock starts at 0, counts every real input invocation
(menus and loading included), and each audit record carries `frame` (u64),
`guest_tick` (u16) and `phase` (`boot`, `pre_input`, `post_input`). Every
boundary has an `input_before` (after tape injection, before the original
derivation) and an `input_after` (original derived words), with all four pad
slots as `[buttons, x, y, error]` and `[stick_x, stick_y, held, previous,
pressed, repeated, repeat_count]`. Selected race ticks in version 4 also carry
`frame` and `phase`. A `delivery` records source, logical producer
role/thread/generation, per-stream `request`, retry `attempt`, queue address and
lifetime generations, message, outcome (`deliver`, `requeue`, `drop`) and the
consumer site (`context`). Delivered means inserted into a guest queue, not
consumed by its receiver. `seq` is a contiguous serialization number shared by
all audit records, not a deterministic enqueue order; `correlation` is a
run-local enqueue number and `drain` a run-local drain ordinal. `context` is
`wait`, `timed_wait`, a direct `send`/`jam`, or an external drain named by the
triggering API (`drain_send`, `drain_jam`, `drain_recv`; plain `drain` means a
helper with no known API); `os_call` counts message OS calls per logical guest
thread and is 0 for waits outside them. Because capture starts late, a first
observed `request` may exceed 1 and a first observed `attempt` may exceed 0;
only observed retries must increment by one with unchanged identity, and
completeness means every captured consumer observation, not every enqueue in
the process (messages still pending at quit have no delivery record).

Every consumer validates the whole file even when it shows or compares only a
part: exact keys and integer widths, contiguous `seq`, paired contiguous frames
from 0, a monotonic (frame, phase) clock, the `guest_tick` projection (a
`post_input` delivery may show `n` or `n+1`), retry and queue-lifetime
consistency, footer counts, overflow and
clock-error flags, and the footer FNV-1a-64 over the exact audit-line bytes
including each LF. That hash is file integrity only; it includes physical and
run-local fields and is never cross-run equality. A zero-race file is valid if
it has at least one paired boundary. Prepare sets `pre_input` before the receive
drain, so `pre_input` deliveries for frame `n` can precede that frame's
`input_before` and fill the gap between pairs; a `pre_input` delivery for the next
frame may follow the last pair. A message correlation cannot be reused after its
terminal (`deliver`/`drop`) outcome, and a retry must keep its origin
identity (source, producer, request, message, queue, enqueued generation, jam and
requeue policy); only `queue_generation` may advance. A race tick must sit at the
current `post_input` cut of its own boundary: after that frame's `input_after` and
before any later pair, `pre_input` delivery or prepare drain.

```sh
python3 scripts/inspect-determinism-events.py audit.ndjson              # validate only
python3 scripts/inspect-determinism-events.py audit.ndjson --audits --frame 100:120
python3 scripts/compare-determinism.py rec.ndjson rep.ndjson --audit inputs
python3 scripts/compare-determinism.py rec.ndjson rep.ndjson --audit messages
python3 scripts/compare-determinism.py rec.ndjson rep.ndjson --audit all
```

`--audit inputs` compares the applied pads, masks, `fresh` flag and derived
words aligned by absolute frame and phase, never by race-local tick, and names
the first differing slot such as `derived[2].held`. Physical provenance
(`physical.fresh/pending/index`, the raw polling result) is reported on stderr
when it differs but is not semantic. `--audit messages` compares deliveries in
observed order within each frame and phase on logical producer identity,
request/attempt, queue lifetime, message, outcome and consumer site; `seq`,
`correlation` and `drain` are excluded. Producers with unknown identity
(`producer_role` 0) are counted and annotated: equality for those covers only
the message, queue and consumer-side fields, and a different count of
deliveries or an ended stream is a divergence. Audit comparison does not
compare selected race state.

Without `--audit`, version 4 files are compared as selected state aligned by
absolute `frame`, so a race that begins at a different frame is a structural
divergence rather than silently realigned. A version 4 file cannot be state
compared with version 1-3 (no frames are invented). Two valid files with zero
race ticks print `NOT COMPARED` and exit 3, never `MATCH`; so do `--audit
messages` files that both contain zero deliveries, and `--audit all` reports a
kind with nothing to compare as `NOT COMPARED` without claiming a match for
it. Each audit kind is compared in its own bounded streaming pass, so a very long
stream of one kind does not buffer the other. Exit codes: 0 match,
1 divergence, 2 invalid or incompatible, 3 nothing comparable. Audit capture is
bounded; an overflow or clock error marks the recording incomplete, which
every consumer rejects.

**Observed evidence (one bounded same-build record/replay experiment).** A Linux native
run recorded a nonneutral tape (1179 input boundaries, 53 nonneutral) and a second
run replayed it with conflicting keys physically held. Both recordings were complete
and exited 0, with tape frames consumed exactly and no extra boundary after the
last frame. `--audit inputs` matched all 1179 boundaries; the default selected-state
comparison matched 945 diagnostic ticks (those ticks are selected fields only,
not a full race outcome). `--audit messages` diverged first at frame 0
`post_input`, `delivery[8].consumer_thread` (5 versus 2); the per-run delivery,
outcome and hash metrics are kept in the raw verification artifacts. That first
difference is an observation, not a proven root cause.
This is one same-build experiment: full simulation, cross-OS, independent
multi-human input, netplay and rollback remain unproven, and further controlled
experiments are still needed before any delivery or clock policy is chosen.

Memory: record buffers are streamed, but the consumers keep retry, queue-lifetime
and terminal-correlation bookkeeping that grows with the distinct IDs seen in a
file, so the tools are not constant-memory over arbitrarily long captures.

For the source-grounded plan and feasibility gates, see the
[synchronization and rollback design](ROLLBACK.md): fixed-membership lockstep
first, with separate human-multiplayer readiness and rollback gates. This is
a design, not an implemented netplay or rewind feature.


Focused checks, without a ROM or graphics runtime:

```sh
c++ -std=c++20 -O2 -pthread -Iinclude src/game/determinism.cpp \
    tests/determinism_recorder.cpp -o /tmp/sk2-determinism-recorder-test
/tmp/sk2-determinism-recorder-test
c++ -std=c++20 -O2 -pthread -Iinclude \
    -Ilib/N64ModernRuntime/N64Recomp/include src/game/determinism.cpp \
    src/game/determinism_hooks.cpp tests/determinism_hooks.cpp \
    -o /tmp/sk2-determinism-hooks-test
/tmp/sk2-determinism-hooks-test
SK2_DETERMINISM_RECORDER_TEST=/tmp/sk2-determinism-recorder-test \
    python3 -m unittest discover -s tests -p 'test_*determinism*.py'
c++ -std=c++20 -O2 -pthread -Iinclude src/game/input.cpp tests/input.cpp \
    -o /tmp/sk2-input-test
/tmp/sk2-input-test
c++ -std=c++20 -O2 -pthread -Iinclude \
    -Ilib/N64ModernRuntime/N64Recomp/include src/game/determinism.cpp \
    src/game/input.cpp src/game/input_bridge.cpp tests/input_bridge.cpp \
    -o /tmp/sk2-input-bridge-test
/tmp/sk2-input-bridge-test
```

With CMake, `-DSK2_BUILD_DIAGNOSTIC_TESTS=ON` adds the focused audit tests
(`sk2-determinism-audits-test`, `sk2-mesgqueue-audits-test`) under the
`sk2-audit-tests` target; build it and run both executables:

```sh
cmake --build build --target sk2-audit-tests
```

### Scheduler timeline sidecar (opt-in, independent `sk2-scheduler` version 1)

The frame-0 message audits show *which* queue deliveries a run logged, not when
native producers published them or which guest thread ran between them. A separate
bounded sidecar records that startup and early-frame scheduling context. It is
independent of the determinism log, input tapes and `SK2_DETERMINISM_AUDITS`; none
of their formats or tools change.

```sh
SK2_SCHEDULER_LOG=sched.jsonl ./SnowboardKids2Recompiled                    # frames 0..2
SK2_SCHEDULER_LOG=sched.jsonl SK2_SCHEDULER_LAST_FRAME=5 ./SnowboardKids2Recompiled
python3 scripts/inspect-scheduler.py sched.jsonl
python3 scripts/inspect-scheduler.py sched.jsonl --frame 0:1 --kind drain_begin,drain_end,queue_receive
python3 scripts/inspect-scheduler.py sched.jsonl --thread 10 --lane guest --limit 50
```

PowerShell: `$env:SK2_SCHEDULER_LOG = "sched.jsonl"`. The file is created
exclusively; an existing file, or `SK2_SCHEDULER_LAST_FRAME` without the log or with
a value outside `0..4611686018427387902`, is diagnosed and nothing is captured.
`SK2_SCHEDULER_LAST_FRAME` is an inclusive absolute input frame, default 2.

Capture is fixed and bounded: a preallocated append-only buffer of 65536 records,
installed before the runtime threads start, so the boot period before the first
input preparation is included. There is no allocation, lock or I/O on a capture
path. The file is written once, at shutdown, by a final dump after the runtime has
joined its native threads and closed capture admission: closing waits for any
callback already admitted, and later callbacks are refused. Joining native threads
alone does not prove every guest continuation thread has finished; the admission
gate is what keeps the dump from racing a late callback. Capture stops when input
preparation for `last_frame + 1` is reached (a nonwaiting window close). Nothing
before observer installation is reconstructed. A crash or kill before the final
dump leaves no sidecar or a file without a valid footer, which the inspector
rejects; it does not make a crash after the dump invalid.
Observation still perturbs timing, so do not read a timeline as unperturbed
production scheduling.

Records have a `lane` (`guest` for the executing guest thread, `native` for
runtime workers), the logical `frame`, `phase` (`boot`, `pre_input`, `post_input`)
and `input_started`, plus `baton_epoch` and `drain_epoch` snapshots. Kinds:
`enqueue_begin`/`enqueue_end` (the native publication call, not its atomic
linearization point), `drain_begin`/`drain_end` (`count` is the number dequeued,
including zero), `queue_send`, `queue_send_fail`, `queue_receive`,
`queue_receive_fail`, `block_send`, `block_recv`, `runnable`, `baton`,
`task_submit`, `task_begin`, `task_end`, `input_prepare` and `input_end`. Fields
not meaningful for a kind are 0 (`source` 255, occupancy and capacity -1). The
executing emitter's `role`, `thread` and `generation` are not the queue
recipient; `peer_thread` is a baton destination or awakened thread;
`callsite_pc` is the guest return address, not a reconstructed call PC.

Everything is run-local: `seq` is a slot reservation order, not chronology or
publication order; `monotonic_ns` is one process's steady clock; epochs, `request`,
`correlation`, `os_call`, generations and task IDs are local ordinals. A bracket
can be cut at the window end, and the native anchor and epochs are separate
atomic snapshots, not one combined causal observation. The footer states
`complete`, `window_closed` and `reason`: `frame_limit` (complete, window
closed), `game_stop` (complete but the game ended before the limit),
`overflow` (incomplete, with a dropped-record count), `identity_overflow` (incomplete:
the fixed 4096-entry queue/thread identity registry filled, so provenance fields may
be missing; `identity_overflow` is a separate footer flag) or `io_error`.

`inspect-scheduler.py` validates the whole file before printing anything: exact
keys and widths, contiguous slot numbers, enums, role/lane consistency, the
footer rules and no trailing data. Filters (`--frame`, `--kind`, `--thread`,
`--lane`, `--phase`) and `--limit` only limit display; `--by-time` sorts the
shown rows by run-local time. Exit 0 is a valid complete capture, 1 a valid but
incomplete one, 2 an invalid file. There is deliberately no cross-run
timeline comparison: different timings, slots and interleavings are diagnostic
evidence, not a mismatch verdict, and equal timelines would not prove GPU
completion or full determinism. Focused check:
`python3 -m unittest discover -s tests -p 'test_inspect_scheduler.py'`.


## Libraries Used and Projects Referenced

- [Snowboard Kids 2 Decompilation](https://github.com/cdlewis/snowboardkids2-decomp) for headers and some function definitions, used for making patches or some enhancements
- [RT64](https://github.com/rt64/rt64) for the project's rendering engine
- [RecompFrontend](https://github.com/cdlewis/RecompFrontend) for the menus, launcher, and input configuration
- [RmlUi](https://github.com/mikke89/RmlUi) for the UI framework used by RecompFrontend
- [FreeType](https://freetype.org/) for font rendering, used by RmlUi
- [moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue) for semaphores and fast, lock-free MPMC queues
- [Gamepad Motion Helpers](https://github.com/JibbSmart/GamepadMotionHelpers) for sensor fusion and calibration algorithms to implement gyro aiming
- [Ares emulator](https://github.com/ares-emulator/ares) for RSP vector instruction reference implementations, used in RSP recompilation

## Articles

If you're interested in learning more about decompilation and Snowboard Kids 2, the following articles might be of interest:
* [Snowboard Kids 2 is Recompiled](https://blog.chrislewis.au/snowboard-kids-2-is-recompiled/)

## Credits

- [sonicdcer](https://github.com/sonicdcer): for doing a lot of the heavy lifting, bootstrapping this project, answering questions, and providing ongoing invaluable contributions.
- Moz for designing an amazing launcher background.
- Jellsoup for designing an amazing Logo and other image assets.
- [Bl00D4NGEL](https://github.com/Bl00D4NGEL): for significant contributions to the [Snowboard Kids 2 decompilation project](https://github.com/cdlewis/snowboardkids2-decomp).
- [inspectredc](https://github.com/inspectredc): for contributing to the [Snowboard Kids 2 decompilation project](https://github.com/cdlewis/snowboardkids2-decomp).
- [SlaveOfIDO](https://github.com/SlaveOfIDO): for contributing to the [Snowboard Kids 2 decompilation project](https://github.com/cdlewis/snowboardkids2-decomp).
- [queueRAM](https://github.com/queueRAM): for contributing to the [Snowboard Kids 2 decompilation project](https://github.com/cdlewis/snowboardkids2-decomp).
- [Wiseguy](https://github.com/Mr-Wiseguy) and [DarioSamo](https://github.com/DarioSamo): for creating [N64Recomp](https://github.com/N64Recomp) and [RT64](https://github.com/rt64/rt64), assisting with fantastic technical support along the way.
