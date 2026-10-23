# Android architecture: where the platform glue should live

A proposal for discussion, not a decided plan.

**Status (2026-10-23):** the first, behaviour-preserving part of step 1 under
option B is done. The self-contained Android blocks moved verbatim into
`Support/Droid/`: the MediaCodec decoder (`DroidMediaCodec`), the surface
geometry (`DroidWindow`), start-up and lifecycle handling (`DroidLifecycle`),
and the performance panel bridge and hint session (`DroidPerfBridge`,
`DroidPerformanceHint`) -- 395 lines out of shared files, 26 added back as
calls and declarations. The inventory
below predates that move. What remains inline is the interleaved part: the
main-loop pieces, the renderer's suspend state and flip checks, and the
per-platform `FileIO` branches. No hooks interface exists yet.

## The question

The Android port has added Android-specific code to the engine's shared source
files, guarded by `#ifdef DROID`. Each Android change therefore edits files the
desktop builds compile as well, and every Android PR asks a reviewer to check
desktop behaviour in code that is meant to be Android-only. The engine is
mature and well tested on desktop; the aim is to keep Android work from
putting it at risk.

This document compares three ways to structure that glue and recommends one.

## How the port works today

`SDLActivity` (Java) loads `libmain.so` and calls its `main`. `libmain.so` is
the whole engine, SDL3 included, built by the NDK as a shared library. So the
engine already runs as a library under an Android host, much as a game built
as a library and entered through `pk2::main()` would.

The structural problem is narrower. The Android glue is not in the host: it is
in the engine's shared files.

### Inventory

A scan of `Engine/` and `Support/` (2026-10-23) found about 760 lines compiled
only for Android, all inside `DROID` guards, spread across about ten shared
files:

| File | Android-only lines |
|---|---|
| `Engine/Core/Event.cpp` | ~235 |
| `Engine/Graphics/SDL3GPUCompat.cpp` / `.hpp` | ~150 |
| `Engine/Core/ONScripter.cpp` / `.hpp` | ~100 |
| `Engine/Media/HardwareDecoder.cpp` | ~84 |
| `Engine/Components/Window.cpp` / `.hpp` | ~68 |
| `Support/FileIO.cpp` | ~64 |
| `Engine/Components/Fonts.cpp` | ~29 |
| `Engine/Core/Loader.cpp` | ~26 |
| Others | a few lines each |

Grouped by purpose:

| Group | Lines | What it is |
|---|---|---|
| Surface and lifecycle | ~340 | Pausing in the background, redrawing on resume, resizing, rebuilding the swapchain, trimming memory |
| Performance panel bridge | ~170 | Data shared with the Java panel, the Java-callable functions, and the performance-hint session |
| MediaCodec decoder | ~84 | Hardware video decoding through `MediaCodec`, already its own namespace |
| File services | ~64 | Paths, logcat output, opening URLs; one branch each of per-platform `#if` chains |
| Startup and config | ~49 | Orientation hint, the low-latency audio option, timer slack, the relaunch guard |
| Other | ~50 | Vulkan device creation, the monospace font list, profiler hooks |

The only Android-native code already outside shared files is
`Support/Droid/DroidProfile.cpp`, a sampling profiler.

### Not all engine changes are Android changes

Some fixes made during the port corrected engine bugs that Android merely
exposed, and they help every platform:

- a decoder that failed forever instead of ending its stream;
- `ons.cfg` values containing spaces being split;
- an unknown config key stopping startup;
- the rendering and submission work in PRs #8 and #9.

They belong in the engine under any of the options below. This document is
only about the Android-specific glue.

## Options

### A. Keep the status quo

`#ifdef DROID` blocks stay inline in shared files.

- **Cost:** none.
- **Risk:** stays as it is. Every Android change touches shared files, and the
  `DROID` blocks keep growing inside functions that desktop also runs.

### B. A platform hooks interface

The engine calls a small `Platform` interface at fixed points: frame start,
whether to render, surface changed, a log sink, and so on. Desktop builds get
empty default implementations. The Android implementation lives in
Android-only files under `Support/Droid/`.

- **Inside `Engine/`:** a few dozen one-line hook calls, instead of ~760 lines
  of Android logic.
- **Risk to desktop:** low. The hooks do nothing on desktop, and Android
  logic changes in files desktop never compiles.
- **Cost:** medium. Define the interface, then move the blocks one group at a
  time, checking desktop and Android after each.
- **Review:** one interface change to agree on, then Android-only files.

### C. The Android host owns its native code

The engine builds as a static library exposing a small, platform-neutral C
API. A separate native module under `Resources/Droid/` links it, does all the
Android setup, and then calls an entry point such as `ons_main()`.

- **Inside `Engine/`:** only platform-neutral capabilities, described below,
  and no `DROID` logic.
- **Risk to desktop:** lowest. Android work happens outside the engine tree
  entirely.
- **Cost:** high. The engine build must also produce a library, and the
  Android side needs its own native build. On top of that it needs the same
  interface design as B.
- **Review:** after the one-off change, most Android PRs would not touch
  `Engine/` at all.

### Comparison

| | A. Status quo | B. Hooks interface | C. Host owns native code |
|---|---|---|---|
| Android code in `Engine/` | ~760 lines across ~10 files | A few dozen one-line calls | Platform-neutral capabilities only |
| Risk to desktop from Android work | High | Low | Lowest |
| One-off cost | None | Medium | High |
| Build system changes | None | None | Engine as a library; a separate Android native build |
| Android PRs touch `Engine/` | Always | Rarely, and only at hook call sites | Almost never |

## What could leave the engine, and what cannot

**Could move out of the engine entirely under C.** These need no engine
internals, only a hook or a query from the host, about 300–350 of the ~760
lines:

- **Startup settings.** SDL hints (orientation, low-latency audio) can be set
  before `ons_main()` runs. So can the timer-slack `prctl`, which applies per
  thread, as long as the host calls it on the thread that then calls
  `ons_main()`.
- **The `MediaCodec` setup.** FFmpeg takes the Java VM through
  `av_jni_set_java_vm`, which the host can call before the engine starts.
- **The lifecycle watch.** The host can install it with SDL's own
  `SDL_AddEventWatch` and tell the renderer to pause or resume; that renderer
  call exists already (`GPU_SetPresentationSuspended`).
- **Logcat.** The host registers a log callback.
- **The Java bridges** for the performance panel and the touch layer's input
  context. The host exports the Java-callable functions and asks the engine
  through small queries, for example `ons_input_context()` and
  `ons_perf_snapshot()`.

**Has to stay in the engine under any option.** This is engine behaviour, but
it can be written as platform-neutral capabilities instead of `#ifdef DROID`,
and iOS needs most of it too:

- **Rendering:** stop presenting while there is no surface, rebuild the
  swapchain, and accept window geometry that changes from outside the engine.
- **The main loop:** skip rendering while in the background.
- **Hardware decoders:** the media layer chooses the decoder. The `MediaCodec`
  code could become a decoder the host registers, but that needs a larger API.

## Recommendation

Do **B now, and treat C as the direction.**

- **B** delivers most of the safety. Shared files keep one-line calls into an
  interface with empty desktop defaults, and all Android logic sits in
  Android-only files. It needs no build-system changes, and each group can be
  moved and verified on its own.
- **C** then becomes mostly a build-system step: build the engine as a library
  and move the Android implementation of the interface into `Resources/Droid/`.
  By then the interface has been proven in use.
- **Going straight to C** means designing the API and restructuring the build
  at once, which is the largest change to review in a single step.

Suggested order for B, smallest risk first:

1. **The `MediaCodec` decoder** into its own file. It is already self-contained
   behind the `HardwareDecoderIFace` dispatch; the VideoToolbox code beside it
   could move the same way.
2. **The performance panel bridge** into `Support/Droid/`. It is mostly
   whole top-level blocks in `Event.cpp`.
3. **Startup and config** into two small Android functions.
4. **Surface and lifecycle**, the largest group and the most interleaved with
   the main loop, last.

## Open questions

- **Is the direction acceptable?** Specifically, a `Platform` hooks interface
  in the engine (B), and eventually an engine library with a small C API (C).
- **The shape of the C API.** For example `ons_main()`, `ons_input_context()`
  and `ons_perf_snapshot()`, plus how the host registers callbacks (a log sink,
  lifecycle notifications).
- **Where Android native code should live** under C: in `Resources/Droid/`
  beside the Java code, or a new top-level `Android/` directory.
- **iOS.** It shares the surface and lifecycle needs, so a platform-neutral
  interface could serve both. Is that worth designing for now?
