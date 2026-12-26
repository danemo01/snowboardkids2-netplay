# Synchronization and rollback design

**Status: design; only opt-in frame stepping is implemented — no netplay or rewind support.** This document describes the current source and a proposed engineering sequence. Default operation does not change input, scheduling, rendering, loading, RNG, saves or running processes; the opt-in step mode (`SK2_FRAME_STEP=1`) replaces the logical clock and ingress schedule of its own run.

## Decision and evidence limits

Build deterministic stepping and **committed-input lockstep first**. Opt-in deterministic frame stepping now exists as a diagnostic pause/step frontier; lockstep, prediction and rollback do not. Do not add prediction or advertise rollback until the simulation and its external-event schedule are reproducible and a complete restore mechanism exists. Input tapes are a useful boundary and diagnostic baseline, not either of those mechanisms.

What is established:

- Raw input capture/replay is implemented at the original guest simulation input boundary. Its portable core and boundary tests passed during the preceding integration work, together with the existing recorder/observer tests, 40 Python caller tests and a Linux native build. Those checks are not full-game determinism evidence.
- A prior investigation found matching selected state across 270 shared intro ticks, but different trace durations. Asset-cache hits while loading and deferred task initialization were observed. The originating cause of that drift is **not established**. Equal selected prefixes are not equal complete executions.
- **A bounded same-build Linux check now exists; broader replay remains unverified.** One nonneutral tape (1179 input boundaries, 53 nonneutral, all four slots carrying the frontend's mirrored single-player bundle) was recorded and then replayed with conflicting keys held; both complete audit files matched on applied input by absolute frame, and the default comparison matched 945 selected diagnostic ticks (selected fields, not a full race outcome). Full simulation, Windows-versus-Linux, independent multi-human input, netplay and rollback remain unproven.
- **A bounded stepped Story-race replay now also exists.** The prior 2491-frame record was reused, not re-recorded as a fresh pair; one fresh same-build Linux replay used the same 512-zero-byte effective boot EEPROM, `idle-frontier-v1` and `virtual-four-no-pak-v1`. The record's pause/small-step/continue history differed from replay's two chunks (2043 + 448). X11 key-state/focus logs show conflicting W/Shift held, not proof of SDL sampling. Complete comparisons matched 2491 applied-input pairs, 95745 logical delivery observations and 815 byte-identical selected ticks, including 549 active-human Story-race samples. Automatic EOF stopped at exactly 2491 admitted/completed frames with native exit 0. Different audit integrity hashes were fully accounted for by run-local drain/correlation bytes; physical provenance matched too. Both used dummy audio; real output remains untested and no audio change was needed. This does not establish expanded canonical state, Gate D, full race outcome, rollback or cross-OS certification.
- `src/game/quicksaving.cpp` explicitly says quicksaving is disabled. Opt-in frame stepping (`SK2_FRAME_STEP`, [README](README.md)) provides a pause/step frontier; the opt-in in-memory checkpoint/restore built on it (`SK2_CHECKPOINT`, Gate G engineering, one verified same-build segment) does not establish rollback safety.
- **Cross-build comparison limit.** The checkpoint trace's `domains.overlays` digest holds function offsets inside the executable image, so it differs between two different binaries (Linux against Windows, or any rebuild that moves code): a comparison across builds must exclude it (the frozen comparators have no such option, so such a comparison is made field by field or only within one binary).
- A peer state hash exchanged between two machines (a later netplay stage) must not include `domains.overlays` either; the other domains and the RDRAM hash agreed between a Linux and a Windows build of the scripted 4P race at every frontier.

Below, **source fact** means directly represented by the cited implementation; **proposal** is a new contract, not an existing API; **unknown** identifies a proof still required. Transport reliability cannot repair a failure of deterministic state evolution.

## 1. What one simulation frame means

### Existing clocks and ordering

[`mainThreadEntrypoint`](lib/sk2-decomp/src/core/mainEntrypoint.c) registers `addViConfig(..., 2)`. In [`thread_manager.c`](lib/sk2-decomp/src/system/thread_manager.c), `addViConfig` initializes `maxFrames = frameCount - 1`; `viThreadEntry` sends its special `0x5` message every two **delivered** VI events. The native [`vi_thread_func`](lib/N64ModernRuntime/ultramodern/src/events.cpp) schedules nominally 60 VIs/second from host time.

Consequently the nominal main/input cadence is **30 simulation ticks/second**, about **33.3 ms/tick**, not the renderer's 60 Hz or an interpolated presentation rate. This is source-derived, not a runtime timing measurement. Late native VIs can be skipped; guest queues can be full; main drains messages and performs only one step if it observed any special `0x5` message. Delivered/coalesced messages matter, not just an ideal timer count.

The unpaused main path is:

1. Drain `mainMessageQueue`, handling display-completion messages and remembering special-message data.
2. `processControllerInputs()`.
3. `startControllerRead()` for a subsequent sample.
4. Increment the **u16** `gGlobalFrameCounter`.
5. `cleanupUnusedNodes()`.
6. `runTaskSchedulers()`.
7. `motorUpdate()`.
8. `renderFrame((u16)messageData)`.

The low VI tag passed to `renderFrame` comes from the message selected while draining; `viThreadEntry`'s own `frameCounter` wraps at `0xFFF`. That tag, the u16 main counter, 28-bit graphics counters, race-local clocks and presented frames are different clocks. A race pause still reaches the main input boundary; the main loop's PRENMI/system-stop branch does not. Neither is a network pause primitive.

### Proposed authoritative frame contract

Use `(session, epoch, n)` with a monotonic **u64 simulation frame index**. For a boot-start epoch, the guest pre-input counter is `n mod 65536`; wrapping `65535 -> 0` does not reset the epoch. Never reconstruct long histories from an unqualified u16 value or use race-local tick zero as a synchronization point.

Define:

> `S_n -- apply exactly one committed input_n; execute exactly one agreed step --> S_(n+1)`

`S_n` is a **pre-input** state after an explicitly admitted external-event batch and before input derivation. It contains the logical controller history through frame `n-1`, not an arbitrary live hardware sample. `S_(n+1)` is the next occurrence of that same cut, including the intervening guest/render bookkeeping and agreed event delivery. Epoch changes are explicit session operations, not responses to race entry or counter wrap.

There are two existing hook positions to distinguish:

- `sk2_input_prepare`: entry to `processControllerInputs`, before its `osRecvMesg`.
- `sk2_input_begin`: instruction `0x80039C54`, **after** that receive and before the original fresh/no-fresh branch. This is where the raw tape tuple is exchanged. `sk2_input_end` at `0x8003A1D0` restores physical read-pending state. See [`us.toml`](us.toml) and [`input_bridge.cpp`](src/game/input_bridge.cpp).

The receive itself drains external messages and may switch guest threads. Therefore the post-receive tape hook is not, by itself, a globally isolated pre-input checkpoint. Opt-in step mode instead admits one permit at the pre-input boundary before this transaction and stages canonical ingress (see the README); it provides an idle frontier, not a checkpoint, and has no committed-input lockstep. Physical controller acquisition must still not introduce untracked state into a proposed canonical `S_n` outside that mode.

### Current diagnostic phase offset

[`recordDeterminismTick`](patches/determinism.c) runs at `renderFrame` entry, **after** the main counter increment, scheduler work and motor work, but **before** rendering. Tape entry `n`, exchanged with pre-input counter `n mod 65536`, corresponds to this diagnostic sample's counter `(n+1) mod 65536` when a sample exists. This is not a post-render snapshot or a complete `S_(n+1)` hash.

Future records must carry extended frame index and phase explicitly. Compare current applied-input evidence by shared absolute main frame, accounting for this offset and wrapping. [`compare-determinism.py`](scripts/compare-determinism.py) currently aligns selected race segments/local ticks; a race beginning later because of loading can make that alignment inappropriate for input-history auditing. Do not shift races until RNG or physics happens to match.

## 2. Input ownership, freshness and commitment

### What the tape preserves today

[`sk2_input.hpp`](include/sk2_input.hpp) defines one raw `Frame` per input boundary:

- One `fresh` boolean: the original nonblocking read-done receive result.
- `present_mask` and `connected_mask`.
- Four pads, each with u16 buttons, signed i8 X/Y and a u8 OS error byte.

[`processControllerInputs`](lib/sk2-decomp/src/system/controller_io.c) performs stick deadzone/scaling, stick-direction hysteresis, held/previous buttons, pressed edges and repeats. A no-fresh tick is **not** a neutral tick: it retains stick/held state while updating previous/edge/repeat processing. A fresh read with an absent/error port skips that port's update; it must not be silently converted to releases. Tapes preserve these distinctions and all four slots, not just the selected human players.

Title/menu code consumes the same derived globals: [`title_screen.c`](lib/sk2-decomp/src/ui/title_screen.c) uses slot 0 and a slot-3 debug combination; [`player_select.c`](lib/sk2-decomp/src/ui/player_select.c) uses `gConnectedControllerMask`. [`race_main.c`](lib/sk2-decomp/src/race/race_main.c) additionally derives per-player inputs or uses the game's own input playback. `numPlayers`, human count and total racers are not controller-presence or network-peer counts.

Replay injects recorded masks/pads/result and restores physical `gControllerReadPending` according to the **actual** receive outcome. Original `startControllerRead`, the shared 15-entry command ring, EEPROM/motor requests and frontend polling continue. This is deliberate faithful input replay, **not** a deterministic virtualization of the controller service. Physical queue/index differences can still affect service scheduling; they cannot simply be excluded from a complete simulation proof.

### Physical multiplayer is a separate readiness gate

The README still lists split-screen multiplayer under **Planned Features**. Current source contains multiplayer input/rendering paths, but their presence is neither end-to-end certification nor evidence of a newly discovered bug:

- [`get_sk2_connected_device_info`/`get_sk2_n64_input`](src/main/main.cpp) expose four controller/RumblePak ports and delegate sampling to [`profiles::get_n64_input`](lib/RecompFrontend/recompinput/src/profiles.cpp). That function returns `true` even when an unassigned multiplayer port produces initialized neutral values. Its single-player path reuses the SP profiles for requested ports; [`input_state.cpp`](lib/RecompFrontend/recompinput/src/input_state.cpp) combines detected controllers in SP mode. Multiplayer mode instead uses per-player device/profile assignments. `RECOMP_MIRROR_INPUTS` deliberately mirrors player 1 for validation; it is not independent-human input proof.
- [`player_count_input_mode.c`](patches/player_count_input_mode.c) calls `recomp_set_game_player_count` at title/player-count/cancel transitions. The [`native export`](src/game/recomp_api.cpp) queues `players::request_game_player_count`; [`players::apply_pending_game_player_count`](lib/RecompFrontend/recompinput/src/players.cpp) switches mode and opens assignment UI for multiple players. Input-capturing UI makes physical N64 samples neutral through `game_input_disabled`. A virtual four-pad bundle does not configure that UI, the guest's player count or independent local devices. An online owner map must represent remote slots explicitly rather than require a physical device for every remote player or fake successful assignment.
- Rendering still follows guest viewports: [`widescreen.c`](patches/widescreen.c) preserves smaller authored views and adjusts split layouts; [`race_hud_widescreen.c::updateRaceHudLayoutMode`](patches/race_hud_widescreen.c) selects single/2P/grid layouts using `GameState::playerCount` and `gRaceUsesVerticalTwoPlayerSplit`. [`render_frame_projection_tagging.c`](patches/render_frame_projection_tagging.c) and [`race_player_display_list_tags.c`](patches/race_player_display_list_tags.c) distinguish viewport/player transform ownership. These assumptions need verification with multiple humans. Injecting four pads does not provide a separate local-only camera on each host.

**Readiness requirement:** verify independent human control, holds/releases, player/character assignment, cancel/start/pause transitions and viewport/scissor/HUD/interpolation ownership in an actual multi-human race, and independently in battle before claiming battle support. Cover each advertised player count/layout without the mirror override; unowned/CPU slots must not acquire another owner's controls. The first network prototype below targets two humans and the game's authored split view on both peers, not a new per-host camera mode. Battle and other layouts remain gated by their own results. No such play/presentation check was run for this design.


### Proposed online input contract

Separate physical sampling from logical delivery:

1. Each owner samples its local controls into the already-quantized guest integer pad representation once. Remote peers do not rerun the owner's host floating-point stick conversion.
2. A session fixes ownership of each of four logical slots. Presence/error changes are committed logical input, not another peer's live USB discovery. Platform/UI controls stay local.
3. Store immutable input commands by `(epoch,n,slot)`. Conflicting owners or conflicting duplicate commands are errors. An input set is committed only when all required owners' commands for that frame are present and validated.
4. No committed input, no next simulation step. A timeout is not permission to inject neutral controls, repeat a packet as confirmed, or skip a frame. Input delay is specified in **simulation ticks**: two nominal ticks are about 66.7 ms before other latency, not a measured end-to-end figure.

**Proposed policy requiring its own version:** provide one logical complete controller-read result per admitted online step, normally `fresh=true`, even if an owner's most recent physical sample is unchanged. The unchanged sample is an explicit command for that frame. This prevents each machine's poll-completion timing from becoming the network freshness clock. It changes the delivery policy relative to arbitrary physical fresh/stale traces and must not be silently applied to existing raw tapes. Presence/error semantics, holds and releases still run through the original input derivation. A different global-fresh policy is possible only if it is explicitly agreed and transmitted; independently combining owners' asynchronous fresh bits is not well-defined.

This requires separating physical acquisition from the **logical guest controller-service model**, while retaining the model's command ordering/pending/index effects. Do not implement it by bypassing `startControllerRead` or deleting controller/EEPROM/Pak work. The current physical-pending restoration remains appropriate for tapes. Step mode already owns that service for its own profile: it accepts only a fixed virtual four-port, no-Pak controller profile (host devices cannot change canonical query traffic), polls live/recorded values at logical SI time, and, during replay, services neutral reads while the tape supplies the applied tuple. Those are four virtual ports, **not independent humans**; no network, human-multiplayer or default-mode change is implied.

### Proposed first session: fixed-membership host-relayed lockstep

After the local determinism and human-multiplayer gates, use **two trusted local/LAN peers running the same Linux build**, one host and one client, with one TCP connection. Both execute the full guest simulation; the host relays committed inputs, not authoritative fragments of RDRAM. Membership, four-slot ownership/topology, compatibility profile and fixed delay `D=2` are agreed before boot. No adaptive delay, join-in-progress, host migration, NAT traversal or untrusted-Internet security is in this prototype.

1. **Label future input explicitly.** On first arrival at pre-input `S_n`, sample each locally owned slot once and label it for frame `n+D`, before any wait for input `n`. Do not relabel wall-clock samples or resample that command while stalled. Agree and commit frames `0..D-1` as neutral pre-roll with fixed virtual presence/error topology before stepping. This is declared startup input, not a missing-packet/EOF fallback.
2. **Commit complete frames.** The host validates sender ownership, epoch/frame, pad widths and logical masks, then publishes one immutable four-pad `FRAME_COMMIT(n)` once every required owner has supplied its command. Inactive slots use the agreed values. The bundle names the logical freshness policy. An identical retained duplicate is idempotent; a conflicting duplicate, wrong owner or invalid/out-of-window frame freezes/aborts rather than replacing committed input.
3. **Keep three frontiers separate.** `committed_through` is the highest contiguous input frame finalized/published by the host; each receiver advances its local copy only upon receiving that complete prefix. `executed_through` is the last input actually applied locally. A verified-state frontier names `S_k`, not input frame `k`: it covers execution through `k-1` and the agreed admission batch at that cut. Empty prefixes are explicit. Receiving input for a future frame does not authorize execution before the step/checksum barrier.
4. **Compare the same state.** Initially exchange a checksum at every pre-input `S_k`, including `S_0`, with `(session,epoch,k,phase,schema/profile)`, the input-prefix hash through `k-1` and the admitted-event-prefix identity. The host permits the next step only after both peers report that same cut and matching digests. Current post-scheduler selected-state hashes are additional diagnostics, not substitutes for this canonical-state contract. A mismatch freezes admission at the safe barrier and captures both manifests, hashes and bounded input/event histories. Never recover by overwriting selected fields, reseeding RNG or realigning race-local clocks.

**Transport and bounds are explicit proposals:** TCP provides an ordered byte stream, not message boundaries or simulation order. Use versioned/type-tagged, length-prefixed messages (u32 network-byte-order length, at most 4 KiB), with session/epoch/frame validation; partial reads accumulate only to that bound, malformed/partial-at-EOF frames fail the session. Agree a 128-frame future window, at most 128 pending protocol messages per connection and a 256-frame retained input/checksum history. Backpressure or exhausted history stops admission outside the guest permit, never silently evicts needed input; diagnostic event storage has its own bounded, fail-closed budget. A disconnect or host failure freezes/ends the fixed session; continuation requires an explicit fresh boot/session, not automatic neutral input or unsupported state transfer. These constants are conservative prototype choices, not measured network performance.


### Prediction is not commitment

First lockstep has no prediction. A later rollback mode may predict held buttons/axes from the last input, but predictions have a separate ledger and cannot advance `committed_through`. A late release or stick correction requires resimulation from the earliest differing unconfirmed frame. Logical freshness comes from the agreed policy, not from whether a packet was predicted.

A bounded history retains confirmed and predicted values, frame IDs and the matching checkpoint/event history. If a correction is older than the supported window, stall or perform an explicitly supported resynchronization; never discard it and continue as if confirmed. The present tape API is strictly sequential: [`exchange`/`tick_status`](src/game/input.cpp) reject earlier ticks. It is not the seekable history store for resimulation.

## 3. Why lockstep needs more than matching input

### Completion delivery is an immediate observability target

[`mesgqueue.cpp`](lib/N64ModernRuntime/ultramodern/src/mesgqueue.cpp) maintains native `external_messages`. VI, timer, SP/DP, PI and SI producers enqueue host messages; guest OS calls and idle/yield paths later deliver them to guest queues. `dequeue_external_messages` can deliver, drop on full, or requeue. The source enum passed to `enqueue_external_message_src` is **not retained** in `QueuedMessage`; today it only determines the requeue flag.

Thus identical input can encounter different completion batches at different guest OS calls. Recording only task state after it changes cannot identify every earlier delivery decision. The existing selected-state/events logs are useful context, not a complete event transcript.

ROM loading is not currently a disk-latency problem: [`pi.cpp::do_dma`](lib/N64ModernRuntime/librecomp/src/pi.cpp) calls `do_rom_read` synchronously from the in-memory ROM, then queues PI completion. Preloading the ROM again is not a cure. The source-grounded seam is the completion's native enqueue/delivery and subsequent guest PI/task scheduling.

### Real dependencies that must be preserved

- [`runTaskSchedulers`/`processActiveTasks`](lib/sk2-decomp/src/system/task_scheduler.c) execute ordered handlers and task transitions. Scheduler DMA-pending state waits on node ownership; the exact pass where a callback becomes runnable matters.
- [`cleanupUnusedNodes`](lib/sk2-decomp/src/system/memory_allocator.c) requires zero refs, an unlocked node and a completed-render cleanup timestamp. Scheduler cleanup similarly uses `gBufferedFrameCounter`. Render-completion timing can therefore affect allocation/cache/task lifetime. It is not safe to declare graphics counters irrelevant or just skip `renderFrame` during catch-up.
- [`display_list_extension.c`](patches/display_list_extension.c) adds extension cleanup and diagnostic observations around cache release and task termination. These patches are part of the actual lifetime behavior, not merely the decomp's original task code.
- Native VI emits screen updates, VI and AI messages on host time and can catch up/skip. The guest VI thread and main message drain further divide/coalesce them. Timer deadlines and `osGetTime`/`osGetCount` also use host time in [`timer.cpp`](lib/N64ModernRuntime/ultramodern/src/timer.cpp). Timer use by the relevant game/mod paths must be established before excluding it.
- [`get_remaining_audio_bytes`](lib/N64ModernRuntime/ultramodern/src/audio.cpp) obtains device queue depth through `get_frames_remaining`; the game's audio manager consumes `osAiGetLength`. This definitely affects audio work/buffers. Whether it can influence gameplay state through shared scheduling/allocation is **unknown**, not permission to ignore it. In frame-step mode the depth is logical ([`logical_audio.hpp`](lib/N64ModernRuntime/ultramodern/include/ultramodern/logical_audio.hpp)): it drains with the logical clock and, since `38-logical-ai-deficit`, carries what it drained beyond what was queued (down to one VI) instead of clamping at zero, so the game's buffer sizing produces the AI's rate (22050 Hz) instead of 4.2% less. The game's audio buffers, and so RDRAM, differ from earlier builds in frame-step mode: determinism, audio-trace and correction references made before that change do not compare with later builds.

### Proposed deterministic admission

Own a virtual VI/time schedule and a stable logical completion ledger. Each operation receives a stable logical request identity/generation; apply its guest-visible result in an agreed order at an agreed admission point. Record the VI/message tag and which guest messages were coalesced, not merely an ideal count.

A completion barrier may wait for already-requested local work to be ready, but later host arrivals stay staged. Waiting must not accumulate and then burst arbitrary wall-clock VI/AI events into the guest. Render lifetime fences and controller/EEPROM service completions must also be modeled or conservatively synchronized. The deterministic policy must preserve original logical effects, with any changed timing policy explicit and versioned; it is not a license to force a task ready.

For current synchronous ROM DMA, retain the byte-copy/request ordering and investigate delivery first. For actual asynchronous graphics/audio work, either quiesce safely or hand off immutable work storage with explicit logical completion fences. Never publish completion before memory is safe to reuse merely to make peers agree.

## 4. Where a wait is scheduler-safe

**Do not wait on a host network condition variable inside an input hook while retaining the guest execution baton.** Another guest thread needed for SI, PI, audio or scheduler completion may never run. Native VI/timer/graphics producers can still advance and fill external queues while that hook sleeps.

There is an actual guest-safe blocking mechanism: [`mesgqueue.cpp::do_recv`](lib/N64ModernRuntime/ultramodern/src/mesgqueue.cpp) links the current guest into `blocked_on_recv` and calls `run_next_thread_and_wait`; [`threads.cpp`](lib/N64ModernRuntime/ultramodern/src/threads.cpp) hands execution between per-thread semaphores; [`scheduling.cpp`](lib/N64ModernRuntime/ultramodern/src/scheduling.cpp) handles runnable priorities and external-message waits. A dedicated guest admission queue can use this mechanism. A native coordinator/network producer may wake it through the existing external-message ingress, not by mutating guest queues from a host callback.

However, **parking only main is not a freeze or checkpoint**. Other guests and native producers continue. A future runtime coordinator must park every guest state owner at declared safe points and stage canonical ingress; producer work may finish into staging while no unadmitted event changes canonical state. UI and physical input collection remain outside this barrier. A coordinator may wait on a host CV only after it is outside guest execution and all required owners have acknowledged the barrier.

The opt-in frame-step runtime now parks the first pre-input boundary and publishes `paused` only from an idle continuation (see the README), using the guest runnable queue and baton rather than an input-hook wait. It is a pause/step frontier, not a global checkpoint or serialized guest continuation by itself: rollback and netplay remain absent. An opt-in in-memory checkpoint/restore of such a frontier (`SK2_CHECKPOINT=1`, README) was verified, including its heap-extent bound, version 6 determinism-log boundary records and the rewinding of the run-local `request`/`os_call`/`race`/`tick` counters (compared by value), on one same-build Linux Story-mode race segment of the 2491-frame replay tape: identical compared fields over the re-stepped frontiers after a restore, and normal completion of the tape. It is a Gate G engineering result for that segment only: it is not full-state determinism (`seq`, the footer totals, `audit_hash`, `correlation` and the `drain` ordinal are not rewound), it does not cover saves/EEPROM writes, other modes or tracks, or real audio, and it is not netplay or rollback readiness. `MessageQueueControl` requeue settings, `osStopThread`, gameplay pause and PRENMI are still not substitutes, and `sk2_input_abort`/`ultramodern::quit` stay terminal shutdown operations.

## 5. Rollback state inventory

A checkpoint requires ownership of the following state, not just a convenient RDRAM copy.

| Domain | Actual source/state | Required treatment before rollback |
| --- | --- | --- |
| Memory ranges | [`addresses.hpp`](lib/N64ModernRuntime/librecomp/include/librecomp/addresses.hpp): `mem_size` is **512 MiB** by arithmetic (despite its comment), with a 4 GiB address-space allocation; game RAM, PI handles at `0x80800000`, patch data/statics at `0x80801000`, mods/heap from `0x81000000`. [`heap.cpp::init_heap`](lib/N64ModernRuntime/librecomp/src/heap.cpp) spans the remaining modeled memory. | Inventory actual live/dirty ranges and patch/mod allocation extents. Do not budget or restore only 8 MiB, nor assume all 512 MiB must be copied each frame. |
| Guest/native continuations | [`run_thread_function`](lib/N64ModernRuntime/librecomp/src/recomp.cpp) creates `recomp_context` on a native stack. [`threads.cpp::osCreateThread`](lib/N64ModernRuntime/ultramodern/src/threads.cpp) creates a native `std::thread`/`UltraThreadContext` and puts its context pointer in `OSThread`. | Serializable continuations for **every** guest, or a proven way to reconstruct each exact continuation. Guest stack bytes plus GPRs do not restore native call frames, return sites or live locals. |
| Context and TLS | [`recomp.h`](lib/N64ModernRuntime/N64Recomp/include/recomp.h): registers, FR mode, `status_reg`, native `f_odd` pointer, but no complete native continuation. Thread TLS includes runtime identity, input restoration scratch and allocator-observer scratch. | Rebind internal pointers, restore thread-local/FPU state and prove no half-completed input/observer transaction at the cut. Never serialize native pointers as portable identities. |
| Runnable/blocked queues | [`threadqueue.cpp`](lib/N64ModernRuntime/ultramodern/src/threadqueue.cpp): `running_queue_impl` is native; guest queue/ring/blocked-list data is in RDRAM. Native semaphores and thread-deletion queues are outside it. | Restore the complete runnable/blocked topology and permit ownership consistently. RAM restoration must not resurrect stale native thread-context pointers. |
| External events and clocks | `external_messages`, requeue configuration, VI registration/`ViState`, `total_vis`/remaining retraces and timer action queue plus the timer thread's local active `std::set`. | Serialize logical pending events and virtual deadlines; isolate later arrivals by generation. Do not read live host queues as if their state were in RAM. |
| RSP and task handoffs | [`events.cpp::submit_rsp_task`](lib/N64ModernRuntime/ultramodern/src/events.cpp) copies graphics task descriptors but queues raw guest `OSTask*` for audio. [`rsp.cpp`](lib/N64ModernRuntime/librecomp/src/rsp.cpp) has persistent `dmem[0x1000]`; [`aspMain`](rsp/aspMain.cpp) has invocation-local scalar/vector execution state. | Initially allow no in-flight RSP task at a cut; retain DMEM unless complete overwrite-before-read is proven. Preserve pending tasks/registrations. Task yield is not a usable checkpoint facility: [`sp.cpp`](lib/N64ModernRuntime/librecomp/src/sp.cpp) ignores yield and reports not yielded. |
| Graphics/RDP | Native action queues, RDP status, RT64 resources/caches/interpolation and guest frame/fence counters. `gfx_thread_func` sends SP completion **before** `send_dl`, then DP completion. [`RT64Context::send_dl`](lib/RecompFrontend/recompui/src/renderer/rt64_render_context.cpp) reads live RDRAM. | Finish or safely detach all memory readers before copying/restoring. Preserve guest-visible logical fences; invalidate/rebuild abandoned presentation history without replaying speculative presentation. A main-thread hook is not sufficient exclusion. |
| Overlay and mod mappings | [`overlays.cpp`](lib/N64ModernRuntime/librecomp/src/overlays.cpp): native `loaded_sections`, `func_map`, `section_addresses`; [`overlay_dma_loading.c`](patches/overlay_dma_loading.c) loads mappings. [`recomp_data_api.cpp`](src/game/recomp_data_api.cpp) owns native maps/slotmaps used by mods. | Restore/rebuild mapping generations and supported mod state with matching guest handles. Restored RAM plus a later overlay's function map is invalid. An equal mod-content hash is not a state serializer. |
| Audio | RSP/audio guest buffers plus native sample rate, device queue depth and queued audible output. | Virtualize guest-visible queue accounting; retain its state. Audio already heard cannot be rewound. Start with output committed only once its frame is confirmed. |
| Saves, Paks and rumble | [`pi.cpp`](lib/N64ModernRuntime/librecomp/src/pi.cpp) owns native `save_buffer` and a disk writer; [`eep.cpp`](lib/N64ModernRuntime/librecomp/src/eep.cpp) reaches it. [`pak.cpp`](lib/N64ModernRuntime/librecomp/src/pak.cpp) currently reports no Pak. [`input.cpp`](lib/N64ModernRuntime/ultramodern/src/input.cpp) drives motor callbacks. | Keep a rollbackable virtual save image; journal disk writes until confirmed. Treat current no-Pak behavior as part of the profile, not nonexistent Pak data to snapshot. A future writable Pak needs equivalent isolation. Emit physical rumble only from committed commands. |
| Input/diagnostic histories | Native tape cursor/hash/writer, `input_session`, recorder queues/bindings and append-only output files. | Use a separate seekable per-frame history and branch-aware diagnostics. Do not feed earlier ticks through current `exchange`, duplicate speculative tape entries or claim an append-only trace proves the final committed history. |
| Frame-step coordinator | Opt-in step mode adds native state: the permit/admission counters and mode, the logical VI/time and canonical timer set (46.875 MHz, +781250 ticks per VI), virtual audio queue depth, request-ordered staged ingress with its origin/requeue identity (bounded at 4096 records), held SP/DP completions, the presentation-read gate, and the control/status sequence. | All of it is runtime-native and is **not** serialized or restored; it would need to be captured with the rest of this inventory. The `paused` frontier is not a checkpoint of it. |

A raw RAM checksum is not a portable semantic checksum: it can include native `OSThread.context` pointer values, scratch buffers, unused bytes and audio/render output. Conversely, dropping a state field merely because it differs is not valid normalization. Every exclusion needs an ownership/non-influence argument.

## 6. A legal checkpoint and resimulation protocol

**No existing hook is certified as a legal complete rollback boundary.** Pre-input is the proposed cut because it separates input history from the next update; it becomes legal only after all the following are true:

1. The coordinator stops admission of new simulation frames, while explicitly allowing already-issued work to reach an agreed completion frontier. Blindly freezing VI before a guest waiting for a completion can drain is a deadlock risk.
2. All guests are at declared checkpointable continuations, the execution baton has an unambiguous owner, and no native task is reading/writing captured guest memory. Later external arrivals are staged, not delivered into that state.
3. All logical event/clock state, context/TLS/FPU state, mapped memory ranges, overlay/mod state and virtual I/O state in the inventory are captured together. A serializer has a defined lock order and does not wait for guest work while holding locks that work needs.
4. The resulting checkpoint is labeled pre-input `S_n`, with the exact input/event-history positions and side-effect commitment frontier.

The present recompiler enters ordinary native C functions. Restoring `RDRAM + recomp_context` cannot jump back to a suspended C return site or repair live native locals in main, scheduler, display, audio, PI and controller threads. Even recreating a blocked receive thread at its function entry is unsafe unless all prior locals/continuations are proven reconstructible. Copying native stacks, cross-OS OS-thread snapshots or `fork` of this multithreaded graphics process is not a portable solution.

There is a useful existing observation seam, not a restore API: `GameEntry::thread_create_callback` in [`game.hpp`](lib/N64ModernRuntime/librecomp/include/librecomp/game.hpp) receives `&ctx` before `run_thread_function` enters the guest function. The current supported game entry in `src/main/main.cpp` does not configure it. A future runtime-owned registry could observe these contexts while their threads are safely parked, but would also need destruction/recreation notifications, lifetime ownership and synchronization. Registering a context pointer does not capture its native continuation or fix `f_odd` when restoring/recreating it.

Generated code makes the hidden liveness concrete: [`funcs_0.c`](RecompiledFuncs/funcs_0.c), `schedThreadEntry_000712B8`, keeps scheduler status/current task/pending task in `ctx->r17/r18/r19` across `osRecvMesg_recomp`. `displayThreadEntry_000715B8` carries a delay counter in its context. [`funcs_28.c`](RecompiledFuncs/funcs_28.c), `mainThreadEntrypoint`, keeps pause/message state and loop constants in context registers. The no-calls interval after the input hook is locally favorable, but proves nothing about restoring those callers or other threads.

The likely enabling work is explicit checkpointable execution/continuations in the runtime/recompiler or a source-grounded reconstruction protocol for every thread. Feasibility and cost remain **unknown**. A deterministic restart from boot plus confirmed history can be a recovery/debugging mechanism; it is not low-latency rollback and must not be presented as one.

Once that gate passes, correction from `S_k` must:

- Quiesce current work again and invalidate abandoned-future completions by generation, without discarding valid saved pending events.
- Restore paired guest/native state, mappings and logical I/O before any guest resumes; rebind native pointers locally.
- Resimulate exact admitted steps with the corrected seekable input history and deterministic event schedule. Do not repoll physical controls for historical frames.
- Continue guest render/audio bookkeeping and logical SP/DP/AI completion behavior. Suppress only external speculative presentation/audio/rumble/disk effects; simply skipping `renderFrame` or audio jobs is not proven equivalent.
- Commit side effects exactly once using stable logical operation identities, and rebuild/discard RT64 interpolation history from the corrected timeline. Previously confirmed disk/audio effects must never need undoing.

A rollbackable save image must change immediately for speculative guest reads, then rewind with the checkpoint. Only its confirmed journal reaches the real file and `.bak`. Current EEPROM writes signal a native saving thread immediately; there is no such speculative isolation today.

## 7. Compatibility and cross-OS arithmetic

### Preflight

Reuse the current boot identity work in [`determinism_bridge.cpp`](src/game/determinism_bridge.cpp): ROM bytes, enabled mod contents/order/configuration, build identity and the effective EEPROM image. This game is checked as `Eep4k`; the effective image is **512 bytes**, with the runtime's primary/backup open semantics, zero padding for missing/short data and ignored bytes beyond the image. Missing and equivalent zero-filled files are compatible; path names and physical controller masks/indexes are not portable identity.

Current tape replay enforces ROM, mods, effective save hash/size, format and start tick; its explicit build override changes only executable hash/version checks. That override is an experiment permission, **not a cross-OS determinism certificate**.

An eventual online preflight additionally needs a portable simulation-compatibility manifest: input-delivery policy, virtual event/clock policy, state schema, guest patch/hook/recompiler inputs and supported mod/native-state policy. Host executable hashes differ across platforms and remain provenance. Equal version strings alone cannot certify that guest patches or native math agree. Freeze simulation-affecting configuration and reject unsupported runtime mod/state changes rather than silently diverging.

### What the source does and does not guarantee

- [`recomp.h::get_cop1_cs/set_cop1_cs`](lib/N64ModernRuntime/N64Recomp/include/recomp.h) translates the low rounding-mode bits via `fegetround`/`fesetround`; conversion helpers use host `lrint`/`llrint` variants. This is not a complete saved MIPS floating-point exception/environment model.
- `recomp_context` does not contain the whole host floating-point environment. Each native guest thread needs an explicit, checked FP contract, including rounding and applicable denormal/exception control. Logging one thread's initial rounding mode is insufficient.
- [`recomp_api.cpp`](src/game/recomp_api.cpp) includes native `sqrtf_recomp` and `recomp_powf`/`std::pow` paths. Native stick conversion also uses host math before the tape's integer boundary. Host libm/compiler behavior is a concrete audit target, not assumed bit-identical.
- [`CMakeLists.txt`](CMakeLists.txt) gives recompiled targets aliasing/warning options and the native executable x86 `-march=nehalem` where applicable; the inspected options do not establish one cross-toolchain strict-FP/contraction contract. Runtime target CMake files likewise do not certify it. [`patches/Makefile`](patches/Makefile) uses MIPS Clang `-ffast-math -fno-unsafe-math-optimizations`; those patch-generation flags must be distinguished from host compilation.

Before cross-OS lockstep, inspect the actual effective compiler commands, FP contraction/rounding handling, helper/library implementations and relevant simulation call sites. Compare bounded same-input/same-event traces and locate the first differing operation. Do **not** blanket-quantize floats, replace math or reseed/suppress RNG differences to force matching hashes. Any required arithmetic change needs its own correctness argument and compatibility version.

## 8. Diagnostics and the smallest next implementation

Current [`sk2_determinism_schema.h`](include/sk2_determinism_schema.h) hashes selected configuration, inputs, RNG indices, physics, progression, items and recognized projectiles. It omits cameras, many pointers, allocator/task state and unrecognized/mod-added types. Event logs add context but do not enter selected-state equality. FNV-1a-64 is a diagnostic integrity/hash tool, not cryptographic authenticity or a proof of complete state.

Version-3 input provenance requires the same validated tape identity and final `tape_hash`, full `frames`, `consumed`, `complete` and error result. Record/replay modes may differ. These fields prove complete use of the declared tape under that format, not equal simulation. Preserve that distinction in any online history hash; do not confuse an integrity hash over a tape header/nonce with a semantic hash of committed input commands.

**The next implementation should be observability, not a network loop or snapshot memcpy:**

1. Add a bounded, phase-tagged **absolute main-frame input audit**, before/after original derivation, for all four pads and derived sticks, held/previous/pressed/repeated fields. Keep physical pending/index provenance separate. This makes menu/intro input verifiable without requiring a race to exist. Advance an extended observer clock once per real input boundary; validate the guest u16 projection without changing it.
2. Extend `QueuedMessage` to retain source identity and an appropriate logical producer/request token, without reading guest RDRAM on producer threads. Observe actual delivery/drop/requeue results at `dequeue_external_messages` and the external wait delivery paths, where guest execution is serialized. Include guest thread/OS-call sequence, target queue identity/generation, message, source, order and main-frame phase.

   Preserve each message's correlation identity across retries and record every delivered/requeued/dropped outcome. Delivered means inserted into a guest queue, **not consumed by its receiver**; a consumer observation is a separate phase. Source/request identity must also distinguish multiple producers of the same source kind.

   A global atomic enqueue number, if useful for run-local correlation, is **not deterministic ordering**: a producer can obtain a number before another producer inserts first. The vendored [`concurrentqueue.h`](lib/N64ModernRuntime/thirdparty/concurrentqueue/concurrentqueue.h) explicitly describes interleaving producer streams; do not assume a globally ordered FIFO or hash incidental enqueue numbers as portable state. Compare logical request/per-producer identities and actual serialized delivery decisions. Producer identities must be stable roles or logical guest-thread identities, not host OS thread IDs; raw addresses likewise require lifetime/generation context.

   Keep `ultramodern` generic through an observer callback and opaque context. The SK2 adapter can supply frame/phase and inspect guest state at the serialized consumer boundary; the runtime must not hardcode SK2 addresses. Native producers supply metadata only, with no unsafe guest-memory reads or calls into the SPSC diagnostic producer.
3. Use bounded capture and off-thread formatting with explicit overflow failure. Existing diagnostic producers are externally serialized, not arbitrary MPSC producers. Never call the existing SPSC recorder concurrently from VI/timer/SP/gfx callbacks or infer guest context by unsafely reading RAM there. Version the extended diagnostic schema and update consumers deliberately; do not silently append incompatible records to version 3.
4. Run the bounded offline tape proof and inspect the earliest absolute-frame input or delivery difference. **One bounded run has been done (see below); further controlled experiments remain.** Only then select the deterministic delivery/clock policy that addresses the observed dependency. Do not add arbitrary loading delays or disk preloading as a substitute for evidence.

**Implementation status (diagnostics only).** Items 1-3 now exist as the opt-in `SK2_DETERMINISM_AUDITS=1` version-4 diagnostic format: an absolute input-boundary audit (before/after original derivation, all four pads, physical provenance kept separate), serialized message-delivery audit records with logical producer identity, retry attempt, queue lifetime and consumer site, a bounded capture ring with explicit overflow failure, and consumers that validate the whole file and compare input and delivery decisions by absolute frame and phase (`scripts/compare-determinism.py --audit`, `scripts/inspect-determinism-events.py --audits`; usage and limits in the [README](README.md#input-and-message-delivery-audits-opt-in-format-version-4)). Capture begins at the first input prepare, so producer requests, retry attempts and queue lifetimes may predate the log; footer completeness covers captured consumer observations, not the whole process enqueue history. Item 4 is only partly done: one bounded same-build run exists (below), no delivery or clock policy has been chosen, and nothing here implements netplay, rollback, prediction or a new deterministic policy.

**First bounded evidence.** The record/replay experiment summarised in line 13 and detailed in the [README](README.md#input-and-message-delivery-audits-opt-in-format-version-4) matched on applied input by absolute frame, while the first message-audit difference was a consumer-thread observation at frame 0 `post_input`. That is an observation of serialized delivery, not a proven root cause, and it does not by itself select a delivery policy. The consumers stream records, but their retry, lifetime and terminal-ID bookkeeping grows with the distinct IDs seen.

**Scheduler timeline (diagnostic only).** To locate where the frame-0 delivery difference arises, an independent opt-in sidecar (`SK2_SCHEDULER_LOG`, format `sk2-scheduler` version 1; see the [README](README.md#scheduler-timeline-sidecar-opt-in-independent-sk2-scheduler-version-1)) can capture bounded boot and early-frame scheduling context: native enqueue brackets, empty and non-empty drains, actual queue receives and occupancy, blocked/runnable transitions, baton handoffs and task events. [`inspect-scheduler.py`](scripts/inspect-scheduler.py) validates and displays it. Slot numbers, clocks, epochs and IDs are run-local, so timelines are deliberately not compared across runs and are not evidence of GPU completion or full determinism. It does not by itself establish why record and replay differ.

This increment is confined conceptually to the existing input bridge/observer seams, runtime message-delivery metadata and their diagnostic consumers. It does not require sockets, speculative gameplay, altered RNG or a new rendering rule.

## 9. Acceptance gates and implementation order

These are future acceptance criteria. The original source-only design pass ran no experiments, tests or builds; the later diagnostic implementation was verified separately (see the status and bounded evidence above). That bounded run is partial evidence toward gate A only; it completes no gate.

| Gate | Required evidence before proceeding |
| --- | --- |
| A. Applied-history baseline | From identical effective boot saves, record a bounded nonneutral hold/release and stick sequence, then replay that exact validated tape with conflicting physical input. Verify complete consumption/automatic EOF before an extra step. Compare all relevant raw/derived input fields by extended absolute main frame, not only the comparator's first race-local mismatch. Separately classify per-player AI/cutscene/playback and simulation-phase differences. |
| B. Clock and event audit | A bounded synthetic clock case covers `65535 -> 0`; do not wait for a full wrap in a long game run. Delivery records identify drops/requeues/coalesced VI messages and preserve message tags. Find the first causal difference in repeated bounded boot/intro/transition histories; matching a selected prefix alone does not pass. |
| C. Scheduler-safe step admission | **Implemented opt-in (`SK2_FRAME_STEP`, policy `idle-frontier-v1`, see the [README](README.md#deterministic-frame-stepping-opt-in)). The earlier boot/logo proof is supplemented by one bounded native Linux Story-race segment (lap 1/3) passing step/pause/steering/UI/Quit checks, and one fresh same-build replay of its 2491-frame tape matching the bounded applied-input, logical-delivery and selected-state history. This does not establish a race finish, full canonical-state determinism, rendering accuracy or gate D.** Required evidence: a host wait releases guest execution correctly, while canonical time/ingress is controlled. One admission executes exactly one whole main update, completed after `renderFrame` returns (not at `input_end`); resuming after host delay does not inject a VI backlog or lose completion decisions. UI/physical sampling remains responsive. No global quit, retained-permit CV wait or unsafe RAM access is used as a pause. |
| D. Deterministic local runtime | Repeated bounded runs with the same committed input and admitted event histories agree on the expanded canonical state and its logical I/O/overlay/task state. Rendering retirement and audio feedback are either modeled or proven non-influential. Fail closed on unexplained drift; do not patch RNG symptoms. |
| E. Certified platform profile | First certify same-build Linux/Linux under the agreed ABI/FP profile; this is sufficient to start a same-OS prototype after the other gates. An actual Windows-native/Linux pair must additionally agree on the same bounded histories, initialization/loading and supported mods **before a cross-OS claim**, not before first same-OS development. A PowerShell-started Linux process is not the Windows half of that certification. |
| F. First lockstep session | Pass the separate physical/virtual-human readiness requirements in §2 for every advertised race/battle mode, player count and layout. Then only committed inputs advance; four-slot ownership, duplicate/conflicting/late-input outcomes and same-phase checksum barriers are enforced, and controlled transport stalls do not change canonical event/time behavior. Start with fixed membership/delay and no prediction; virtual-pad injection alone does not pass this gate. |
| G. Checkpoint feasibility | Demonstrate a legal quiescent cut and restore of every inventory domain, including native continuations, overlay switches and virtual save state. A save/step/restore/re-step round trip agrees beyond selected race fields and performs no duplicate side effects. Failure here means true rollback remains unavailable even if lockstep works. |
| H. Corrected resimulation | A bounded late-input case reaches the same state as a non-predicted reference with the corrected full history, without calling sequential tape exchange backwards. Confirmed saves/audio/rumble/diagnostic history are emitted exactly once; abandoned completions and presentation history cannot leak into the restored branch. |

Snapshot size and resimulation throughput must be budgeted from actual live ranges and controlled, scaled workloads after gate G, not from an assumed 8 MiB image or a full slow race benchmark. Nominal rollback horizon `H` ticks spans `H * 33.3 ms`; whether that horizon is affordable is unknown.

Measured once (AMD Ryzen 7 7800X3D, WSL2, RT64 on llvmpipe under Xvfb, lean mode, 30 checkpoints/restores in the active race, 16.8 MB
captured): checkpoint median 2.0 ms (p95 18 ms, first-touch of the new copy), restore median 3.0 ms inherent (p95 8.5 ms; thread
rewind 0.9 ms, memory copy 1.6 ms), guest-thread cost of a frame about 1 ms (p95 2.7 ms). CORRECTION of an earlier reading of the same
file: the "0.9 ms per frame at k=1, 19-30 ms at k>=2" figures were an attribution artefact of `admit_to_settle_ns`, which starts at the first
admission. The virtual VI only ticks while a permit or an unfinished frame exists, so the list a frame built is drawn in the NEXT frame's window,
before that frame is admitted (VI ticks, the previous list's `send_dl`, the screen updates): the first frame's share lies before the
timestamp. The same file gives 30-34 ms per inter-frame gap for every k >= 2 (settle/(k-1): 31.4, 33.9, 33.2 ms lean) and 23-27 ms of renderer
calls per frame (3 calls per frame), so a frame costs about 32 ms on llvmpipe whatever k is, nearly all of it the renderer: with visible frames a
rollback of depth k costs the restore plus k x ~32 ms, which does not fit a 33.3 ms tick for k >= 2 on this host; hidden frames target exactly
that renderer share. Those numbers are llvmpipe-bound and say nothing about a hardware GPU. Version-2 timing files record `request_to_settle_ns`. Full-diagnostics mode adds about 25 ms per hash (capture, restore verification, trace frontier) and 17 ms per extent scan.

**Gate H status (bounded engineering evidence; the gate is not met for live play).** An opt-in speculative input override
(`input_override`/`input_clear`, README) lets a driver feed an explicit misprediction for tape frames in a paused run; the
correction is `restore` (the tape cursor goes back only through `replay_seek` of the `sk2_tape` domain, never by calling the
sequential exchange backwards), `input_clear`, re-step. On one same-build Linux Story-race window of the 2491-frame tape,
two mispredictions (neutral, and the opposite stick; k = 20 and 30) made the abandoned branch diverge from a straight
reference, and the corrected committed branch equalled that reference at every compared frontier and determinism slice
(selected fields; `scripts/compare-correction.py`). Not shown: a prediction policy, a live or real-time loop, output
commitment for audio/presentation, EEPROM writes in the window, other modes. Side effects of an abandoned branch by channel
(`lib/N64ModernRuntime` paths abbreviated `um/` = `ultramodern/src`, `rc/` = `librecomp/src`):

| Channel | What an abandoned branch has emitted | Class |
| --- | --- | --- |
| EEPROM/save file | A guest write lands in the in-memory image (`rc/pi.cpp:202` `save_write`) and wakes the saving thread, which writes the file (`rc/pi.cpp:141,164`). The `eeprom` domain refuses a restore when the image differs from the checkpoint (`rc/pi.cpp:103-118`); there is no write journal, so a disk write already issued cannot be undone. | REFUSED (fail closed). A speculative window must contain no save write: the earlier real round trips restored over frames 0-15 and 2200-2230 without a refusal; a window at the end of the tape has not been exercised. |
| Rumble/motor | In step mode every controller is the virtual four-no-pak topology: `osMotorInit` returns `PFS_ERR_NOPACK` (`um/input.cpp:235-262`), so `__osMotorAccess` (`um/input.cpp:274`) never reaches `set_rumble`. | NOT POSSIBLE BY CONSTRUCTION |
| Guest-visible audio accounting | `logical_bytes`/ticks drive `osAiGetLength` in step mode and are the `audio` domain (`um/audio.cpp:22-41,101-115`), restored with the checkpoint. | NOT POSSIBLE BY CONSTRUCTION (rewound) |
| Audio samples queued to the SDL device | `queue_audio_buffer` forwards each AI buffer to the host device (`um/audio.cpp:80-82`, `src/main/main.cpp:298-370`). The device queue is neither guest-visible in step mode nor rewound: the abandoned branch's samples are already queued and the restored branch queues its own. A hidden frame skips only this call (`um/audio.cpp:80`); the logical accounting and the native RSP audio task (which writes RDRAM) are unchanged. `queue_samples` keeps a resampling history, so a dropped span resumes with an audible discontinuity. | LEAKS TODAY for abandoned visible branches (presentation only, not simulation; dummy audio in the tests, real audio untested); NOT EMITTED for hidden frames |
| Presented frames, RT64 caches, interpolation/history | Canonical display lists and screen updates run through RT64 (`um/events.cpp`); its caches and presentation history are class X (`um/events.cpp:237`), not captured, and paused redraws replay the cached frame. **RT64 DOES write guest RAM by default** (corrected: an earlier version of this row said it only reads): with render-to-RAM on, `lib/rt64/src/hle/rt64_state.cpp:1481,1484` (`copyNativeToRAM`, `rt64_framebuffer.cpp:137`) write the colour (0x8038F800, three buffers 0x25800 apart) and Z (0x8016A000) framebuffers into RDRAM synchronously on the gfx thread inside `send_dl`, before the DP completion; `renderToRAM` defaults to true (`rt64_emulator_configuration.cpp:13`) and nothing in the game, patches or frontend overrides it (the only other write is `gEXGetVersion`, not used; `tests/test_hidden_frames_static.py`). The earlier real round trips matched every RDRAM hash because the re-rendered frames rewrote the same bytes, not because RT64 does not write. In frame-step mode render-to-RAM is now disabled for the whole session, so the renderer writes nothing (counter in the `renderer` status object, failure on a non-zero value); RDRAM hashes recorded before that change include the framebuffers and are not comparable with later ones. | Renderer RAM writes: NOT POSSIBLE BY CONSTRUCTION in step mode (configuration plus tripwire). Presentation history and caches: LEAKS TODAY (presentation only). |
| Staged completions / ingress | A restore needs no outstanding native task, an empty ingress ring and no pending drain retries (`um/checkpoint.cpp:179-188` `collect`; `um/events.cpp:238-250`; `um/mesgqueue.cpp` `ingress_pending`), so none of an abandoned branch's completions can be in flight; delivered ones live in restored RDRAM or counters. | REFUSED (fail closed) |
| Determinism / site-audit / checkpoint-trace / timing files | Append-only: the abandoned branch's records stay, delimited by `checkpoint`/`restore` boundary records or markers (`src/game/checkpoint.cpp` `marker`); nothing is rewritten or emitted twice. `seq`, footer totals, `audit_hash`, `correlation` and the `drain` ordinal are not rewound. | NOT POSSIBLE BY CONSTRUCTION (history is kept, marked) |
| Input tape | Read-only in replay; a recording session refuses checkpoints. The cursor moves only by `replay_seek`; the override table is separate state the driver clears. | NOT POSSIBLE BY CONSTRUCTION |
| Scheduler timeline, mod data API | `SK2_SCHEDULER_LOG` and any mod data API object refuse checkpoint and restore (`src/game/checkpoint.cpp` `validate`). | REFUSED (fail closed) |

Nothing found leaks into simulation state. This is an inventory of this build's channels, not a proof about untested modes.

Hidden frames (`frame-step.py step N --hidden M`, README "Hidden frames") apply the same separation to re-simulation: a hidden frame's
display list, screen update and device audio are not produced, while every completion, message and the logical audio accounting are
(`ultramodern/src/events.cpp` gfx thread, `audio.cpp`, `frame_step.cpp` `hidden`). Which frame an output belongs to is fixed where it is produced
(`completed < until`, on a baton-holding thread), the display list a frame builds belongs to the next frame's window, and the mode travels with the
queued task. The sentence in the RT64 row above about the earlier round trips (identical re-rendered bytes) is an [INFERENCE] that the new
write counter does not need: with render-to-RAM off the counter must read 0 in a visible reference run. Whether hiding every frame of a long
window leaves the simulation byte-identical to the straight run (RDRAM hash, domain/park digests, determinism records by value) is a real-run
check; it has now been made once (below).

Hidden-frames evidence (bounded: one route, one build, one host, RT64 on llvmpipe, dummy audio). A visible reference run with render-to-RAM off had
0 renderer writes into RDRAM (7804 writes / 1.14 GB with it on); the two runs' determinism logs are identical (default, messages, inputs), their RDRAM
hashes differ only in the framebuffer chunks, so the game does not read the framebuffers on this route. Hiding every frame 1800-2430 left all 693 frontiers
and 692 determinism slices equal to the visible reference by value, with and without a checkpoint/restore in the window; a corrected pass stepped hidden
matched too. Presentation-only costs remain: stale interpolation/textures after a hidden span, an audio gap and click on resume. Restore + re-simulation of depth k
(lean, render-to-RAM off, llvmpipe-bound where it draws, median of 10; request-to-settle + restore total): visible k=1 6.2 ms, k=2 17.2, k=5 62.4, k=8 106.4;
first k-1 hidden k=2 8.8, k=5 15.7, k=8 19.2; all hidden k=1 4.4, k=2 7.1, k=5 11.9, k=8 18.4 (p95 at most 29.4 ms, n=10 so p95 = max), against the 33.3 ms tick.
A hidden frame costs about 2 ms (0.6 ms guest + 1.4 ms coordinator gap); this says nothing about a live loop, prediction policy or a hardware GPU.

Local rollback session (stages S0-S2, README "Local rollback session"). Rollback is intended only for the 2P/4P multiplayer modes, so the session
is per pad: each pad has its own arrival delay D[pad] (0 = local player, never predicted; 1..8 = remote, predicted as that pad's last confirmed
input, corrected on arrival), the served frame takes each pad's confirmed value if known else its prediction, a contradicted arrival is that
pad's misprediction, the rollback goes to the oldest contradicted frame, the committed tape gets frame n once every pad of n is confirmed, and the
frame-level fields (fresh, present/connected masks, errno) are known locally and never predicted. Equal delays are the special case the first
design described. When this paragraph was written, everything the checkpoint machinery had been shown to do (site whitelist, parked-thread set, extents, domains,
display threads) was shown on the Story route only and the synthetic fixtures proved the session logic and the ring against straight runs; the next two paragraphs
record what a real 2P/3P/4P BATTLE route has since shown, and what it has not.

Multiplayer bring-up (README "Multiplayer (BATTLE) in step-mode replay"): on the BATTLE route in step-mode replay, 2P, 3P and 4P races run unattended from
authored tapes, and the Story-only items above are now also shown there for the checkpoint machinery (one build, one host, llvmpipe, zero save): the
same ten guest threads from frame 3 and no unknown/deep/off-rest park at any frontier of the route, a constant 16,781,312-byte slot, a checkpoint saved at
every frontier (none refused), the legacy checkpoint/restore round trip and one-remote-pad Gate H corrections (every remote pad of the 4P route, two pads
with overlapping windows) equal to the straight run, hidden equal to visible, one gfx task and the same per-frame message pattern as Story. Lean costs
(llvmpipe, two lean runs per player count under the timing lock; the host was shared, so the two sets differ by up to about 1.6x): hidden frame 3-5 ms at
every count, visible frame 7-9 ms (2P), 9-20 ms (3P), 23-37 ms (4P), restore 2.5-5.4 ms, restore plus a k = 8 resimulation with the first 7 frames hidden
27-29 ms (2P), 31-36 ms (3P), 32-41 ms (4P). Still NOT shown: any other multiplayer course or mode, the pause menu, race end and results, a rematch, real
pads or live input, a hardware GPU, the Windows build, and EEPROM behaviour beyond "the save file was opened read-only and never written along this
route". (The session results on these routes are in the next paragraph.)

Rollback session on the multiplayer routes (stage S3 and a paced run; README "Local rollback session"). One build, one host, llvmpipe, zero save, an 800x600 window (neither the tape nor the determinism log records the
window or the graphics settings: a session and its reference must be launched with the same ones). Unpaced sessions from boot with the authored tapes (default PREDICT_FROM 16, W = max(8, largest delay)), pad 0 local and pad 0 remote: 2P `0,2,0,0`,
`0,5,0,0`, `2,0,0,0`; 3P `0,2,2,0`, `0,5,3,0`, `2,0,2,0`; 4P `0,2,2,2`, `0,5,5,5`, `0,3,1,8`, `0,0,4,4`, `2,0,0,0`, `3,3,3,0`; plus 2P `0,5,0,0`, 3P `0,5,3,0`, 4P `0,5,5,5` and `0,3,1,8` on worst-case "busy" tapes
(every human pad's stick changes every 1-3 frames, 0.83-0.99 rollbacks per race tick). Every session finished (exit 0, `committed_ok`), its committed tape's records equal the source's, and `compare-correction.py --determinism` matched a straight
`step 1` replay of the committed tape with every abandoned pass state-diverged (55-175 rollbacks on the normal tapes, 637-761 on the busy ones, depths up to the window); 0 save or restore refusals, 0 unsafe steps, 0 ring gaps, 0 halts, stalls only in the
first 17-23 delay-only ticks; with pad 0 remote, 18-22 rollbacks on the pad-0-only menu screens (two per late press) and none of the above at their transitions. The first real comparison found and fixed two defects of the session code (the determinism
log's input mode label, and a tape-domain digest that included the input mode and entry count and so could never equal a replay's); the comparison was shown able to fail on the real route (a REF tape differing in one pad at one frame: the first
difference is at that frame's frontier). One busy run needed its reference tape extended by two records so the last correction's window contained a compared frontier. Paced at 33.3 ms (real clock, lean, busy tapes, under the timing lock): no
rollback or a delay of ~100 ms (`0,3,..`) keeps the grid in 2P, 3P and 4P (median tick work 5-8 ms with no rollback, 19-21 ms with a rollback on nearly every tick); ~167 ms (`0,5,..`) is on the grid in 2P/3P (11-13% of ticks late) and not in 4P (median 34.8 ms,
78% of ticks late, schedule 6.5% slow). What costs time is the re-simulation, not the visible frame: per rollback tick about 6-11 ms visible, 2.5-3.4 ms per hidden frame, 1.1-1.6 ms per ring save, 2-3.3 ms per restore; the per-tick restore check is
negligible. The 2P and 4P attract demos (recorded races with projectiles of racers 0 and 1 in the log) were also replayed twice equal, round-tripped (k = 5, 30) inside projectile windows and run hidden-equal-visible. The session fails closed on an
EEPROM write inside its window (the `eeprom` domain refuses the restore, the session halts with that reason); no battle tape writes a save, so that path and the save deferral are untested and open for race end/results. Still NOT shown: any
other course or mode, race end/results/pause/rematch under a session, items fired by human input under a session, real audio, a hardware GPU, the Windows build (what the live-device stage added is in the next paragraph).

Live input stage (`SK2_ROLLBACK_SOURCE=live`; README "Live session"). The idle guest takes one sample per tick, before the tick's first event: the newest snapshot of the device board (`LiveSource`, `DeviceBoard`),
which the frontend's main loop fills through `ultramodern::input::sample_pads` (`pump_devices()`), so the values are the post-conversion guest units that record mode produces; never during a re-simulation, never
while paused or assigning. The tick thread calls nothing of the device layer: not the sampler, not `attached`/`ready`/`describe` (the producer leaves their answers for it), not the host's poll from the guest's
own read, not the rumble update (README "Live session" has the reason: on a player's PC ticks stood for up to 1.5 s inside the device read). A snapshot that was not renewed since the tick before
repeats (the inputs hold), one older than 250 ms reads neutral; fixtures: the same tape with the devices read by another thread, a producer held inside the device read for 50 ticks (7 held, 42 neutral, every tick on
its deadline, no device call from a tick) and for 2 s of real time, and the board itself under a writer that never pauses. The frame-level fields are pure functions of the frame index (fresh
except at frame 0, masks 0x0F, errno 0), a CPU port and a detached device read neutral and are recorded as true input, and `finalize()` appends every sampled truth, so the committed tape holds exactly the
samples. In a session the frontend is never told the player count (`recomp_set_game_player_count` returns early because the guest calls it from predicted and re-simulated frames), so `ASSIGN=modal` makes the session
ask for it once, before tick 0, through function pointers (`DeviceHooks`: request, ready, attached, describe; the fixtures install fakes, `src/main/main.cpp` the frontend), and `mirror` leaves the frontend in
single-player mode (every port reads the same bundle). Fixtures on Linux: one sample per tick and port (fake device = f(call, slot), H = 3 `0,3,1,0`, with per-tick log sums), the committed branch equal to a straight
replay of its own tape for `0,0,0,0`, `0,3,1,0`, `2,0,0,0` and `3,3,3,3`, pause/stall/overrun, a slot detached for a span (neutral for exactly that port and span, counter = span, stream continues after), the
startup refusals, two mutations caught (slot read for the wrong port; two samples per tick) and the assigning state (no tick and no sample until `ready`). Real game on Linux, `ASSIGN=mirror`, keys by `xdotool`, started
with `--game` without a click, 2P `0,0,0,0`, `0,2,0,0`, `2,0,0,0`, 3P `0,2,4,0`, 4P `0,2,2,2`: every run exited 0 with `committed_ok`, 0 refusals, 0 unsafe steps, 0 halts, mispredictions only on the delayed
ports (259, 265, 339+339, 258x3), and `compare-correction.py --determinism` matched a straight replay of the committed tape (1448-1522 frontiers; every abandoned pass, 258-427 per run, diverged). A modal run with
two keyboard players matched too (1441 frontiers, 30 abandoned passes) and showed the dialog before tick 0, the keyboard-bindings wait, one stream per player, and exactly the Esc-menu span read as neutral on both
ports (80 records) while the session kept ticking. Two defects were found by these runs and fixed: (1) a quit asked for from outside the guest threads (Esc, Quit; the control file; a signal) while the idle
coordinator was inside a checkpoint save unwound the guests that `thread_save` was reading: 3 of 6 quits segfaulted in `thread_save` (a stale `recomp_context*` of an exited thread). `ultramodern::quit()` now defers to
the coordinator's next quiescent point when frame stepping runs (`frame_step::defer_quit`, forced after 5 s), through a flag that is not part of the quiescence a checkpoint demands (the first version used
`finish_requested`, which made a save and the restore dry run refuse and turned the quit into a counted "door": exit 3); fixture: the quit-running control scenario holds the coordinator before a save, requires the quit
to wait and no refusal afterwards; with the final version 6 stress quits at heads 620-960 (including the head that had exited 3) and every quit of the runs above exited 0. (2) A final in-flight correction cannot be proven by `compare-correction.py` (its window lies past the end of the session), so the
driver quiesces (keys up, 20 ticks without a rollback) before quitting. Not shown: any real controller, hot-plug, the dialog with a pad, Windows, a hardware GPU, pacing on any host (the runs overran their periods
with full diagnostics on), a network feed, race end/results under a live session.

Netplay lobby (README "Netplay"). What a session needs before its first frame is split in three. (1) Process: frame stepping, checkpoints and the event/timer mode are latched when the program starts, so the launcher's Netplay entry
restarts the program into netplay mode (`--netplay`; `src/main/sk2_netplay.cpp` sets the environment a session needs and `SK2_ROLLBACK_SOURCE=lobby`, which installs nothing yet). (2) Agreement: `sk2::net::Lobby` (`include/sk2_net_lobby.hpp`)
on one UDP socket per program: JOIN / ROSTER / LEAVE / START / START_ACK; the host is endpoint 0, the joiners endpoints 1..3 in join order, one port each; START carries everything that is identity (members and addresses, port map, input
delay, period, window, hash interval, timeouts, the three pins by the number of players, the prologue id, the save mode). (3) Session: `settings_for_lobby()` builds the `Settings` (`lobby_environment()` writes the equal `SK2_ROLLBACK_*`
list beside the run), `configure()` installs it, `adopt_link()` hands the lobby's socket to the transport, and the game starts. The first P frames are the prologue `battle:N` (`include/sk2_prologue.hpp`: the first 764 / 783 / 795
records of the authored battle tapes), confirmed on every port, unpaced, hidden, without the network; the transport counts frames from P and the first state hash the machines compare is the state at P. The save is the zero image in
memory. A view (own pane or split) is each machine's own and never identity. Fixtures: `sk2-net-test lobby` (rosters, starts, loss, hostile input, the automatic delay), `sk2-net-udp-test` (three sockets, then a session on them),
`sk2-net-session-test` (the prologue cases 11a-11d; the lobby's Settings equal its environment), `sk2-session-pins-test` (the pins by players). Real game on Linux: 2, 3 and 4 processes through the screen (start, equal state at the end
of the prologue, character select), and 2 processes unattended with a tape after the prologue, equal to the straight replay of that tape. Not shown: the same comparison for 3 and 4 processes, Windows (restart by `CreateProcessW`), two
machines, NAT, rejoining, more than one local player per machine, a return to the lobby without restarting.

Relay through the host (README "Who must reach whom"; `include/sk2_net_relay.hpp`). The session is a mesh, but a player needs a network path to the host only. In the lobby (version 2) every member probes every other member
(PROBE / PROBE_ACK: an answer shows both directions), reports what it found with its JOIN, and the host's table says per pair of members direct (both found it so), through the host (either found no path within two seconds) or checking;
ROSTER carries the table, START the routes (a pair still being checked is relayed), and the automatic input delay goes by the slowest pair of the lobby. In the session `RelayLink` sits between the `Endpoint` and the socket link: a
datagram for a relayed peer goes to endpoint 0 in a 12-byte envelope (`SK2R`, version, from, to, session id) and the host passes it on unchanged, only when it came from the member it names, for another member, on a pair the routes
name, of this session, with a session datagram inside: one in, one out, to a configured address. The `Endpoint` is unchanged: it addresses peers by index and measures the relayed path like any other (round trip, frame advantage,
time sync). The host forwards from a thread of its own (`RelayPump`: it sleeps on the socket), because its game looks at the socket only once per tick: forwarding there added up to two frames to the relayed pair in the fixture that
has both. That thread and the `Endpoint`'s thread share the link under the relay's mutex; a session without routes has no relay link, no thread and no lock. Routes are identity (`SK2_ROLLBACK_NET_ROUTES`; "the rollback window or the
routes differ"). The host of a finite session stays until the members it carries have said goodbye. Fixtures: `sk2-net-test relay` (the envelope's rules and every refusal, 20 sessions on the simulated network with cut pairs: 3
machines with one pair, 4 as a pure star, mixed, over loss, jitter, duplication, bit flips and a blackout; the forwarding thread against forwarding at the tick), `sk2-net-test lobby` (probing, one-way paths, the host's rule, a
start while checking, a path that changes, the delay from the worst pair), `sk2-net-udp-test` (the added delay of the thread on loopback; a lobby with a blocked pair and its session on the same sockets), `sk2-net-session-test` (real
processes: 3 machines with one pair and 4 as a pure star, clean and late with loss; the same block without the route does not start; other routes are named as the difference). Not shown: Windows, real machines, a host behind NAT.

If deterministic stepping cannot be established, neither adding input delay nor adding prediction is a fix. Reconsider an explicitly authoritative simulation architecture with its own complete replication contract rather than describing selected-state logging as synchronization or rollback.
