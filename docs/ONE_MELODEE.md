# One Melodee, three devices

The plan (Kerem, 2026-11-29): one Melodee logic, the MPC Sample, the TrimUI
Brick Pro and Ableton Move adapting to it. The Move runs melodee-sample's own
shell and pages, as the Brick does since 2026-11-28 (melodee-brick), instead
of this repository's own app (`src/app`). Parity then follows by itself:
whatever melodee-sample gains, the Move has.

## Picks

Kerem, 2026-11-29, each as recommended:

1. **The screen**: every page and overlay gets a drawing of its own at the
   Move's 128 x 64, one colour, from the same `Snapshot` the MPC's drawing
   reads. Until a page has one, a generic layout draws it (header, the knob
   cards, its list or picture), so every page is usable from the start.
2. **The controls**: the Move's map as it is now
   ([MOVE_CONTROLS.md](MOVE_CONTROLS.md): every key the Move prints keeps
   Ableton's meaning, Melodee's own jobs on what it leaves free) becomes the
   Move layer that drives the shell.
3. **Plug-ins**: melodee-sample's plug-in hosting (CLAP and the rest) runs
   on the Move too, beside Schwung's modules.
4. **Order**: the Brick's console layer (melodee-sample
   `src/melodee/console/`, sample-base's canvas from the display driver and
   its gamepad input) lands on melodee-sample's and sample-base's main
   first; the Move layer is built beside it, on the same seams.

Kerem, 2026-11-30, once the map was laid against the shell (phase 2):

5. **The knobs**: knobs 1-3 are the page's K1-K3, 4-6 their Shift cards,
   7 the fader's job, 8 none. No eight-knob pages in the shell.
6. **The Move-shaped screens** (Session's 4 x 8 grid, the Set Overview,
   Loop Mode, the Device View, Workflow, 16 Pitches beside the kit) are
   shell pages and jobs, any device's to open, not the Move layer's alone.

## How it fits

| Repository | Holds |
| --- | --- |
| ellic-core | the engine, the model, the files (as now) |
| melodee-sample | the one app: the shell and the pages' logic; each device's way in and way of drawing: the MPC's surface and its 320 x 240 drawing; the console layer (the Brick); the Move layer and the Move's 128 x 64 drawings |
| sample-base | the runtime and the driver headers; a one-colour 128 x 64 canvas, the Move's surface as an input, the Move's lights |
| melodee-move | the Move's drivers (the SPI cycle: audio, pads, buttons, knobs, screen, lights, MIDI), Schwung's pieces (its modules as a plug-in kind, their pages, speech, the boot target, the realtime helper), packaging, the simulated Move's checks |

A page is a `PageSpec` in melodee-sample (`pages/page.h`): `draw` from a
`Snapshot`, and what its pads, wheel, Push, soft keys and Minus / Plus do;
pots through the page's bindings. The logic is shared as it is. Each device
adds only its way in (MPC surface, console, Move) and its way of drawing
(320 x 240, x3 with a hint bar, 128 x 64).

## Phases

Each phase leaves the Move working and released as now.

0. **Now.** The two bugs that reach users today, fixed in `src/app`: the
   open project's sheet showed another project's rows, and a track's move
   left the song, the Looper, the modulators and the mix pointing at its old
   place. `src/app` takes fixes only from here on; new features go to
   melodee-sample.
1. **melodee-sample boots on the Move.** The Move's drivers behind
   sample-base's headers, built in this repository's image (glibc 2.35,
   libstdc++ linked in, the Cortex-A72). A first one-colour view and a basic
   map. Done when a kit plays, a project saves and loads, and the audio
   thread is as on time as today (late blocks, process_us).
2. **The Move layer**: MOVE_CONTROLS.md onto the shell's jobs (the steps,
   32 pads, 8 knobs, the track buttons, Note / Session, Shift + Step n).
   First a list of what this app has that melodee-sample does not (the
   Session grid, the Keys layouts, Capture's tempo guesses and the like):
   each goes into melodee-sample's shell, so nothing is lost.
3. **The Move's drawings**: the generic layout first, then a drawing for
   each page and overlay, starting from this app's screens
   (`src/app/screens/`), checked with previews at 128 x 64 as melodee-sample
   checks its pages. Sessions can take page groups side by side.
4. **The Move's own pieces**: Schwung's modules as a plug-in kind in
   melodee-sample's plug-in rack (a hook the Move sets, no `#ifdef`), their
   pages, speech, the lights, the web page with what the Move's has more.
5. **The switch**: `src/app` goes; the Move's settings and projects carry
   over; the simulated Move's checks run on the new app; a pass over every
   row of [PARITY.md](PARITY.md) on a Move, scripted where a press and a
   screen grab can tell, then by hand.

Phase 4 as it stands (2026-11-30), each on the seams the rule below allows:
the Move's own lights (melodee-sample `melodee/move/move_lights.*` from the
shell's state, sample-base's `MoveLights`, this repository's driver on
`move::Lights`); the power key's question (sample-base's
`PowerButton::asks()` / `answer()`, `src/drivers/power_button.cpp`); a pad
straight to its sound in the cycle that read it (sample-base's `move_now()`,
melodee-sample's `direct_pads.cpp`, ellic-core's `EngineHost::hand_note()`);
the screen reader's voice (melodee-sample's `shell/voice.h` and
`screen_reader.*`, `src/hooks/voice.cpp`); Schwung's synths and effects as a
plug-in kind of melodee-sample's rack (`plugin/plugin_kinds.h`,
`src/hooks/schwung_modules.cpp`); the new binary packed as its own Schwung
tool, `melodee-one`, beside the shipped one (`tools/bundle-one.sh`,
`install-schwung-tool.sh --one`).

Schwung's modules finished (2026-11-30), on device-neutral seams only: a
plug-in may draw its own screen at its own size (melodee-sample
`ScreenSource::screenSize()`, the MPC showing a smaller one twice as large)
and take Back and the knobs (`ScreenKey::Back`, `Knob`, `screenLeft()`,
`Context::plugin_screen_back()`, `plugin_screen_knob()`); an instrument can
be bypassed (`PluginRack::set_unheard()`). On them `src/hooks/schwung_modules.cpp`
gives a module what this app gives it: its pages by Schwung's own screen code
(`src/app/schwung_pages.*`, QuickJS, built into the one binary) on Stage's
PANEL or an effect's full page, the Move's 128 x 64 whole; its presets as
the plug-in's programs; its values, preset, state, drawn pages' state and
user preset record kept with the project; Melodee's tempo and transport from
the rack's play head; its MIDI out on the Move's port (`drivers/link.h`).
Every call into a module stays on the audio thread (`src/hooks/module_calls.*`:
queued values, reads answered by the next block). The Move layer's jobs
CanvasTurn, CanvasPush, CanvasBack and ModuleMenu are done, with the push
into a module's pages, Mute + push's bypass and Delete + push's removal from
the Device View, and a module's presets loading as the wheel turns. Not yet:
a source module (Webstream) rendered ahead of the audio thread, the audio
input page, Schwung's keyboard on the pads, the Module page's Swap, Remove
and Auto Sample rows (Shift + push and Delete + push do the first two).
Still to come besides: ToggleMotion, TurnMainEffect and PasteBounced, the
lights still listed in the hand-over, and everything checked on a real
Move.

Afterwards a new page in melodee-sample lands with its 128 x 64 drawing (the
generic layout until then), and a new job takes a key in the Move layer
where the MPC's own key is not enough.

## Rules meanwhile

- New features go to melodee-sample (and ellic-core), never to `src/app`.
- `src/app/track_swap.h` is a copy of melodee-sample's `swap_tracks()`;
  it goes with `src/app` at the switch.
