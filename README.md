# melodee-move

Melodee, the groovebox by Kerem Kiliç (Ellic Studio), on the **Ableton Move**,
with the Move to itself and the shortest way from a pad to the speaker.

Since the switch (2026-11-30, [docs/ONE_MELODEE.md](docs/ONE_MELODEE.md)) the
Move runs Melodee itself: [melodee-sample](https://github.com/keremimo/melodee-sample)'s
app, its shell, pages, engine (ellic-core) and plug-in hosting, as the MPC
Sample and the TrimUI Brick do. melodee-sample's Move layer puts its jobs on
the Move's controls ([docs/MOVE_CONTROLS.md](docs/MOVE_CONTROLS.md): every key
the Move prints keeps Ableton's meaning) and draws every page for the Move's
128 x 64 screen. Whatever Melodee gains, the Move has; where a feature stands
on the Move is [docs/PARITY.md](docs/PARITY.md).

This repository is what is the Move's own:

| Where | What |
| --- | --- |
| `src/drivers/` | the Move's drivers behind sample-base's headers (`src/drivers/include/drivers/`): the SPI cycle (audio, pads, buttons, knobs, screen, lights, MIDI on cable 2, the power key), the card (`move_card.h`), the services |
| `src/move/` | the device's pieces the drivers use: the SPI protocol and a simulated Move (`spi_protocol.*`, `spi_device.*`), the lights and their palette and fades, the screen format, memory, realtime, the power key's answers, Schwung's speech client |
| `src/schwung/` | Schwung's pieces: the module host (Schwung's v2 API, `module_host.*`), a module's pages by Schwung's own screen code (`schwung_pages.*`, `schwung_pages/host.js`, `canvas_page.*`, `schwung_display.*`; QuickJS) |
| `src/hooks/` | the Move's hooks into melodee-sample's seams: Schwung's modules as the plug-in kind MOVE (`schwung_modules.cpp`, `module_calls.*`), the device's voice (`voice.*`), the card named to the runtime and the earlier Melodee's data carried over (`move_card.cpp`, `carry_over.*`) |
| `src/boot/` | the realtime helper Schwung's heal installs (`heal.c`), power-on's signal unblocker |
| `module/` | the Schwung tool: `module.json`, `standalone`, the boot target's `boot-entry.sh`, `help.json` |
| `tools/` | the build image, the build and its checks (`check.sh`, `check-sim.sh`), packaging, release, deploy and probe scripts |
| `tests/` | the pieces' unit tests, the carry-over's, stand-in Schwung modules and speech sidecar, the web page's check |

## On the Move

On Ableton's firmware the Move's XMOS I/O processor and the CM4 swap one
4096-byte page every 128 frames (44.1 kHz, 2.9 ms) through a blocking ioctl
(`src/move/spi_protocol.h`): 16-bit stereo audio both ways, 20 MIDI messages
out (lights) and 31 in (pads, knobs, buttons, USB MIDI on cable 2, the power
key on cable 14), and one chunk of the 1-bit screen the XMOS asks for. Only
one process may hold the device, so Ableton's app is stopped first:
Schwung's standalone launcher does that for a tool, `tools/run-stock.sh` for
a run over SSH.

The cycle runs on the audio thread, in the order that gives a pad the
shortest way to the speaker (`src/drivers/audio.cpp`): the exchange, the
screen chunk, MIDI in, the controls handed to the app in that cycle
(`App::move_now()`: a pad that can only play a note goes straight to the
engine, melodee-sample's `direct_pads.cpp`), the render, the audio sent with
the next exchange.

**Melodee's files** are in `/data/UserData/melodee-card`, laid out as on a
card (`Melodee/Projects`, `Melodee/Samples`, `Melodee/settings`...). The Move
has no card: `src/hooks/move_card.cpp` names that folder to the runtime as
its storage before the app starts. On the first start, what the earlier
Melodee (melodee-move's own app, before the switch) kept in
`/data/UserData/Melodee` is carried over (`src/hooks/carry_over.h`): its
projects converted (Schwung module tracks, chops, track colours), kits,
samples, the browser's lists, the settings that have a place here.
Nothing there is written, moved or removed; `Melodee/Carried over.txt` says
what came over and what did not.

### How a Schwung module is hosted

Schwung's sound generators and audio effects (`/data/UserData/schwung/modules`)
are a plug-in kind of melodee-sample's rack (`plugin/plugin_kinds.h`), listed
on top of the picker's Plugins folder. Each is its own `dsp.so`, loaded
through Schwung's v2 plug-in API (`src/schwung/schwung_api.h`, declared from
Schwung's `plugin_api_v1.h`), as Schwung's Signal Chain loads one;
[Movy](https://github.com/DimaDake/schwung-movy), which hosts Schwung's modules
in a standalone program too, was the guide for what a host outside Schwung
must provide (`src/schwung/module_host.*`):

- A complete host table: 44.1 kHz, 128 frames, the device page with each
  block's input where a module reads it, Melodee's tempo and transport.
- `schwung_move_info()`, exported from the binary: modules look it up in the
  process for the tempo before falling back to what the last Schwung
  session left in shared memory.
- Every call into a module stays on the audio thread
  (`src/hooks/module_calls.*`): values queued and set at the top of the next
  block, reads answered by it. A module replaced is destroyed off the audio
  thread; its library is never closed (modules start threads).
- A source, not an instrument (`"midi_in": false`: Webstream, Radio Garden),
  renders about twelve blocks ahead on a thread of its own; the audio thread
  only takes its next finished block.
- Its pages are Schwung's own screen code, run from the Schwung on the Move
  (QuickJS), drawn on the Move's whole screen; its presets are the plug-in's
  programs; its values, preset, pages' state and user preset record are kept
  with the project; its MIDI out goes out on the Move's port.

### Remote

`melodee-move --runtime-dir DIR --ctl 'COMMAND'` (over SSH, on the Move;
`DIR` is the tool's `run/` folder) talks to the running Melodee:

- `status`: the status line (the runtime's and Melodee's fields: page,
  track, transport, the Move layer's last job, late blocks as `xruns`...);
- `move ...`: the Move's controls as the cycle reads them: `pad N [VEL]`,
  `step N`, `knob N +-D`, `wheel +-D`, `volume +-D`, `[press|hold|release]
  BUTTON` (`wheel-push row1..row4 shift menu back capture down up undo loop
  copy left right play rec mute sample delete`);
- `melodee-press SPEC`: the MPC's surface, as melodee-sample's tools press it;
- `melodee-midi [usb] HEX...`: a message into MIDI in;
- `midi`: the MIDI driver's report (the Move's lights, the power key's
  answers, modules' MIDI out); `screenshot`: the screen as `DIR/screen.png`.

## Build

```sh
./build.sh quick    # the build and the unit tests, while working
./build.sh          # also the simulated Move's runs and the packages, before a merge
```

Everything builds in the image `tools/Dockerfile` makes (Ubuntu 22.04,
linux/arm64, GCC 12; glibc 2.35 is Ableton's newest) from a melodee-sample
checkout: `MELODEE_SAMPLE`, by default `../melodee-sample`, with its `core/`
and `base/` submodules and its pinned fonts and CLAP headers (its
`tools/dependencies.py`); it is mounted read-only. Compiles go through
ccache (`MELODEE_CCACHE`, by default `~/.cache/melodee-move/ccache`, shared by
every checkout and worktree).

The full check (`tools/check.sh`): `build/move-tests` (the SPI protocol, the
simulated device, lights, screen, power, speech, Schwung's module host and
pages), `build/carry-tests` (the carry-over against an old home it writes
as the earlier Melodee did), the boot entry's and the helper's tests; then
`tools/check-sim.sh`, the whole app on the simulated Move, lanes side by
side, each with a card of its own: start, sound, the Move layer's keys and
lights, Shift + Back saving and leaving; a kit's Chop and To Pads, banks, 16
Pitches, Copy; a project kept and opened again; transport, tempo, the
metronome and the sequencer recording; Song; the Looper; the Set Overview's
new project and Setup; MIDI in on the USB port; a busy mix playing; the
stand-in Schwung synth, effect and source with their pages, presets and
values; the power key's question and the screen reader; the earlier
Melodee's data carried over and opened; the web page. Then the packages
(`tools/bundle.sh`, checked by `tools/check_package.py`).

## Run on the Move

**From Schwung's Tools menu** (Schwung installed, root SSH to the Move):

```sh
tools/install-schwung-tool.sh move.local
```

Then Tools > Melodee (Shift + Volume + Step 13). Schwung stops Move, runs
Melodee and starts Move again when it ends: Shift + Back, or Power, then
LEAVE (the project saved first). Output goes to `melodee-move.log` in the
tool's folder. `--remove` takes the tool out again. `--beside` installs the
build as a tool of its own, "Melodee (new)" (`tools/melodee-next`), beside
the installed one and without a boot target, to try it first.

**Realtime there too.** Schwung runs tools as the `ableton` user, which may
not take realtime priority itself. Melodee has its own privileged helper,
the one Schwung lets a standalone tool have (Schwung's `docs/MODULES.md`, "a
privileged helper of their own"): `src/boot/heal.c`, shipped as
`bin/realtime-helper`. `module/standalone` stages it as `bin/heal.new` and
runs Schwung's `schwung-heal`, which installs it as `bin/heal`, root-owned
04755. When SCHED_FIFO is refused, the audio thread runs `bin/heal` with its
own thread id (`src/move/realtime.cpp`), and the helper does one thing:
SCHED_FIFO 70, Move's own audio priority, for that thread, after checking
that its parent is the `bin/melodee-move` beside it.

**The screen reader.** With Schwung's screen reader on (Global Settings,
Screen Reader), Melodee's screen reader (melodee-sample's
`shell/screen_reader.*`) speaks through Schwung's own speech, in the user's
voice, speed and volume: `src/hooks/voice.*` starts Schwung's `schwung-tts`
sidecar and the speech is mixed into the output in the SPI cycle
(`src/move/speech.*`).

**At power-on** (Schwung 1.9 or later, which has a boot selector): the
install registers Melodee as a boot target
(`/data/UserData/boot-targets/melodee-move`), one more row in Schwung's choice
of what the Move starts in. It never makes Melodee the start: that stays the
user's choice, in Schwung (Back while `Loading <name>` shows at power-on, or
Schwung Manager's Boot page, http://move.local:7700/boot). Leaving Melodee,
or a crash, goes to Schwung, and a Move restarted before the next power-on
stays Schwung (`module/boot-entry.sh`).

**The web page**: http://move.local:8080 on a computer joined to the Move
(Ableton's Move Manager keeps port 80): Melodee's files, uploads, plug-ins.

**Over SSH, as root**:

```sh
tools/deploy-stock.sh move.local
```

It copies the package to `/data/UserData/melodee-move` and runs it in your
terminal: Ableton's app is stopped as the Move's own shutdown stops it,
Melodee runs with realtime priority, and Ableton's app comes back however it
ends (Shift + Back, Ctrl-C, the connection dropping, a crash).
`tools/stop-stock.sh move.local` ends a run from another terminal. Its
control channel is `/data/UserData/melodee-move/run`.

## Probing a Move

`tools/probe-stock.sh move.local` reads, and changes nothing: the kernel,
glibc, free space, libraries, who holds `/dev/ablspi0.0`, how Ableton's app
starts, Schwung and RNBO. The report stays in `.local/probe/`.

## Release

Schwung's module catalog (Schwung's `docs/MODULES.md`, "Publishing to the
Module Catalog") lists a module by an entry in its `module-catalog.json`
naming this repository and `melodee-move-module.tar.gz`. Schwung Manager
reads `release.json` from this repository's main branch for the version and
where to download it, unpacks the asset into
`/data/UserData/schwung/modules/tools/melodee-move` (a merge, file by file:
the log stays), and registers `module.json`'s boot target, never as the
default. A release:

1. `module/module.json`'s version, the same in `release.json` (its
   `download_url` the release's asset), and its section in `CHANGELOG.md`;
   committed.
2. `tools/release.sh` builds it from that commit, never from the working
   tree: the commit exported into `build/release/vX.Y.Z/src`, melodee-sample
   at a commit on its origin (`MELODEE_SAMPLE_REF`, by default `origin/main`)
   with the ellic-core and sample-base commits it pins (each on GitHub: they
   are this build's source too, named in the asset's `SOURCE.txt`), and the
   full check run there. It leaves the asset, its SHA-256, `release.json`
   and the release's notes in `build/release/vX.Y.Z/`, and prints the tag
   and upload it would make.
3. The tag `vX.Y.Z` on that commit, pushed with main, and a GitHub release
   of it carrying the asset.

## Tested on a Move

2026-11-30, the switched build on a Move on Ableton's firmware with Schwung
1.9 (over SSH as root, `tools/run-stock.sh`, a scratch card): the earlier
Melodee's data carried over (one project with two Schwung module tracks,
Webstream and Melodee Modules, both opening as the MOVE kind; both chops
carried onto copies), the project played (85 BPM, its kits), 5 late blocks
in the first 23 s (start-up and the project loading) and none in the next
six minutes, playing or not (the render's load at most 8 % of a block);
the Move's own lights, the Move layer's keys (Tempo, Session, track select,
a module's own page, Song, the Set Overview, Setup), the screens drawn, the
web page on port 8080. What was left for hands: [docs/PARITY.md](docs/PARITY.md),
"The switch on a Move".

## Licence

AGPL-3.0-only, as Melodee, with melodee-sample's additional terms
(`licenses/NOTICE.txt` in the package). Third-party parts:
[THIRD_PARTY.md](THIRD_PARTY.md).
