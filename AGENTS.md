# melodee-move

Melodee on the Ableton Move: move-base (`src/move/`), a runtime with two
hosts, the Move's own device `/dev/ablspi0.0` on Ableton's firmware (`spi`)
and `jackd -d move` on poundhard-armbian (`jack`), and the apps on it
(`src/spike/` for now). README.md says what each part does and how to run it.

- The goals are Melodee's sampler and Chop on the Move, and the shortest
  way from a pad to the speaker. Never add a thread, queue or block between
  a pad and its sound: pads go to `App::audio_event()` on the audio thread
  in the cycle they were read.
- Realtime: `render()`, `audio_event()`, the SPI cycle and JACK's process
  callback never allocate, lock, wait, log or touch files. Threads share
  state through atomics and the queues in `src/move/queues.h`.
- The device: one ioctl per 128-frame block; answer only the screen chunk
  the XMOS asks for; clear MIDI in once read; lights go out on channel 1,
  cable 0 (JACK's jack_move wants channel 16; Lights writes 16 and the SPI
  host moves it).
- Build on Ubuntu 22.04 (glibc 2.35, Ableton's newest) with its GCC 12
  (`tools/Dockerfile`; its default GCC 11 spends minutes on Melodee's
  model) and libstdc++ linked in, for the Move's Cortex-A72
  (`-mcpu=cortex-a72`, ARMv8.0-A); never the MPC Sample's A55 tuning.
  libjack is loaded at run time only.
- Never ship or commit `jack_move.so`, `/opt/move` or anything else taken
  from a Move; keep downloads, captures, probe reports and device data in
  ignored `build/`, `dist/` or `.local/`.
- Never read or adapt code from bobbydigitales/move-anything (CC BY-NC-SA,
  forbids AI-made adaptations). EvilGenius is MPL-2.0: learn from it, write
  our own, credit it in THIRD_PARTY.md. Never use FM-1 firmware code
  (EvilGenius's core is one).
- Schwung and schwung-spi are MIT (Kerem, 2026-11-22): their code may be
  run, adapted or copied here, with their notice kept. Run Schwung's own
  code from the Schwung on the Move where it can be run (a module's pages:
  `src/app/schwung_pages.h`), so Melodee follows Schwung as it changes; adapt
  only what cannot be run, as `src/app/schwung_pages/host.js` adapts
  Schwung's `shadow_ui.js`. A file that takes Schwung's code says so at its
  top with Schwung's copyright line; Schwung's licence ships in `licenses/`
  (`tools/bundle.sh`); THIRD_PARTY.md says what was taken and where.
- Nothing here may change a Move for good: scripts stop and start Ableton's
  app, add folders under `/data/UserData` and say how to remove them.
- Melodee's engine, model and files (`melodee/engine`, `melodee/model`,
  `melodee/shell/...`) are ellic-core, the `core/` git submodule, compiled
  unchanged through `core/core.mk`. The core is changed in ellic-core
  (`core/AGENTS.md`), then the submodule moved
  (`git -C core pull origin main && git add core`); never edit `core/`
  from here. A melodee-sample checkout beside this one (`MELODEE_SAMPLE`)
  only draws the web page's wordmark.
- One Melodee (Kerem, 2026-11-29, [docs/ONE_MELODEE.md](docs/ONE_MELODEE.md)):
  the Move is moving to melodee-sample's own shell and pages, as the Brick
  runs them. `src/app` takes fixes only; a new feature goes to
  melodee-sample (and ellic-core), and the Move's part of it to the Move
  layer and drawings there.
- Four-space indentation, `SPDX-License-Identifier: AGPL-3.0-only` headers,
  Conventional Commits.

Run `./build.sh quick` (build, unit tests) while working and `./build.sh`
(also self-test, previews, the simulated Move, packages, crush) before a
merge to main. On a Move: `tools/deploy-stock.sh HOST` or
`tools/install-schwung-tool.sh HOST`; `tools/probe-stock.sh HOST` reads one.
A release for Schwung's module catalog is `tools/release.sh` on a commit
(README.md, "Release"); it tags, pushes and publishes nothing.

## Credit

Melodee is the work of Kerem Kiliç (Ellic Studio). Keep his name, Ellic
Studio and the copyright and SPDX headers as they are, and name Melodee by
Kerem Kiliç (Ellic Studio) as the origin wherever a fork describes where it
comes from.
