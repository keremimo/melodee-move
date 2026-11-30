# One Melodee, three devices

The plan (Kerem, 2026-11-29): one Melodee logic, the MPC Sample, the TrimUI
Brick Pro and Ableton Move adapting to it. The Move runs melodee-sample's own
shell and pages, as the Brick does since 2026-11-28 (melodee-brick), instead
of this repository's own app (`src/app`, gone since phase 5, 2026-11-30).
Parity then follows by itself: whatever melodee-sample gains, the Move has.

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
| melodee-move | the Move's drivers (the SPI cycle: audio, pads, buttons, knobs, screen, lights, MIDI, the power key; the card), Schwung's pieces (its module host and pages, `src/schwung/`; its modules as a plug-in kind, speech, `src/hooks/`), the earlier Melodee's data carried over, the boot target, the realtime helper, packaging, the simulated Move's checks |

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
the Device View, and a module's presets loading as the wheel turns.

The gaps after that closed (2026-11-30), again on device-neutral seams
(melodee-sample `plugin/plugin_screen.h`, `screen_source.h`): a page may take
knob touches and the pads (`ScreenKey::Touch`, `Pad`, `Pressure`; the pads its
keys alone while it says so, `screen_key_pads`), light its own knob rings and
pads (`ScreenLights`, carried on the plug-in's panel), speak through the
device's screen reader (`screenSaid()`), and ask the shell to swap, remove or
auto-sample its plug-in (`ScreenAction`, `Context::plugin_page_action()`;
a removed sound is one undo step, from the Device View's Delete + push too).
On them a module gets Schwung's knob overlay, its keyboard on the pads, its
knob rings, its screen reader's words and its Module page's Swap Module,
Remove Module and Auto Sample rows. A source (Webstream: `"midi_in": false`)
renders about twelve blocks ahead on a thread of its own; the SPI cycle puts
the audio input where modules read it (`module_input()`); presets keep the
names the module gave them as each was loaded, with the project. A
preset-less module without `ui_hierarchy` or a UI of its own gets its
`chain_params`' grid, as Schwung's co-run gives it (`host.js`), so its knobs
turn its values. `tools/check-one.sh` checks the play head reaching a module
(123 BPM, the clock running), its MIDI out, the effect's knob, and a stand-in
source heard through its own thread.

Still to come: ToggleMotion, TurnMainEffect and PasteBounced, the lights
still listed in the hand-over, and everything checked on a real Move (the
modules above with Schwung's real ones: Webstream's stream, a real effect's
knobs, the keyboard's typing, MIDI out on the port, a big module's page reads
on the screen thread).

Phase 5, the switch (2026-11-30): `./build.sh` builds melodee-sample's app
on the Move's drivers as `build/melodee-move` (the Makefile, from a
melodee-sample checkout, `MELODEE_SAMPLE`), checks it and packs it as the
`melodee-move` Schwung tool with its boot target (version 0.7.0). Gone with
`src/app`: its drawings (`src/ui`), its web page (`src/web`), the spike and
move-base's own runtime and hosts (`src/move/runtime.*`, `host.*`,
`spi_host.cpp`, `jack_host.cpp`, `remote.*`, `tools.*`, `font.*`), their
tests, the `core/` submodule (the core is melodee-sample's now), `one.mk` and
the separate `melodee-one` tool. With them went the JACK host for
poundhard-armbian and the spike's latency page (git history keeps both).

- What the one app took from `src/app` lives on in `src/schwung/` (the
  module host, a module's pages by Schwung's screen code, its display and
  canvas; namespace `schwung`), with its tests (`tests/move_tests.cpp`).
- The Move has no card: `src/hooks/move_card.cpp` names
  `/data/UserData/melodee-card` to the runtime (`SAMPLE_BASE_STORAGE`;
  `/data` is no card to melodee-sample, so without it the app had none on a
  real Move) and starts a fresh card with MIDI Config's port at USB, the
  Move's one (the shell's default, the MPC's 1/8" jacks, heard nothing).
- The earlier Melodee's data (`/data/UserData/Melodee`) is carried over on
  the first start (`src/hooks/carry_over.*`): projects and kits converted
  (Schwung module states from its text to the MOVE kind's JSON, an entry
  without its folder pointed at it, chops onto copies of their WAVs, old
  track colours), side folders, samples, lists and the settings that have a
  place; the old home never written. `tests/carry_tests.cpp` writes an old
  home as that app did; the simulated Move opens it; a copy of a real one
  (Kerem's Move) opened in the build image and on the Move.
- The simulated Move's runs moved onto the one app (`tools/check-sim.sh`,
  lanes with a card each): see README.md, "Build".
- Shift + Back leaves again (melodee-sample's Move layer: the Exit sheet's
  LEAVE, the project saved first); before, the job was left to a runtime that
  no longer had it.
- On a Move (SSH, a scratch card): 5 late blocks in 144,700 (all at start),
  the render at most 8 % of a block, both of a real project's Schwung
  modules opened, the keys and screens, the web page on port 8080.
  [PARITY.md](PARITY.md), "The switch on a Move", lists what is left for
  hands.

Afterwards a new page in melodee-sample lands with its 128 x 64 drawing (the
generic layout until then), and a new job takes a key in the Move layer
where the MPC's own key is not enough.

## Rules now

- New features go to melodee-sample (and ellic-core); the Move's part of
  them to its Move layer and 128 x 64 drawings there. melodee-move takes only
  what is the Move's own (drivers, Schwung's pieces), behind device-neutral
  seams.
- The earlier Melodee's home, `/data/UserData/Melodee`, is read once and
  never written; it stays until its owner removes it.
