# melodee-move

Melodee on the Ableton Move. Since the switch (docs/ONE_MELODEE.md, phase 5)
the Move runs Melodee itself, melodee-sample's app, as the MPC Sample and the
Brick do; this repository holds what is the Move's own: its drivers behind
sample-base's headers (`src/drivers/`, on the SPI cycle and its pieces in
`src/move/`), Schwung's pieces (`src/schwung/`: the module host and a
module's pages by Schwung's own screen code), the hooks into melodee-sample's
seams (`src/hooks/`: Schwung's modules as a plug-in kind, the voice, the
card and the carry-over of the earlier Melodee's data), the boot target and
the realtime helper (`src/boot/`, `module/`), packaging and the simulated
Move's checks (`tools/`). README.md says what each part does and how to run
it.

- A feature goes to melodee-sample (its shell and pages, and the Move's part
  of it in its Move layer and 128 x 64 drawings, `src/melodee/move/`,
  `src/melodee/move_screens/`) or to ellic-core, never here. What only the
  Move has (a driver, a Schwung piece) comes here, behind a device-neutral
  seam of melodee-sample's or sample-base's, never an `#ifdef`.
- The build takes a melodee-sample checkout (`MELODEE_SAMPLE`, by default
  `../melodee-sample`, mounted read-only), with its `core/` (ellic-core) and
  `base/` (sample-base) submodules and its pinned fonts and CLAP headers.
  Never edit those from here: melodee-sample, ellic-core and sample-base are
  changed in their own repositories (and worktrees), then this build follows.
- The goals are Melodee on the Move and the shortest way from a pad to the
  speaker. Never add a thread, queue or block between a pad and its sound: a
  pad read in the SPI cycle reaches the app on the audio thread in that cycle
  (`App::move_now()`, melodee-sample's `direct_pads.cpp`).
- Realtime: the SPI cycle and the render never allocate, lock, wait, log or
  touch files. Threads share state through atomics and the queues in
  `src/move/queues.h`. Every call into a Schwung module stays on the audio
  thread (`src/hooks/module_calls.*`).
- The device: one ioctl per 128-frame block; answer only the screen chunk
  the XMOS asks for; clear MIDI in once read; lights go out on channel 1,
  cable 0.
- Build on Ubuntu 22.04 (glibc 2.35, Ableton's newest) with its GCC 12
  (`tools/Dockerfile`) and libstdc++ linked in, for the Move's Cortex-A72
  (`-mcpu=cortex-a72`, ARMv8.0-A); never the MPC Sample's A55 tuning.
- The user's data: Melodee keeps its files in `/data/UserData/melodee-card`
  (`src/drivers/move_card.h`). What the earlier Melodee kept in
  `/data/UserData/Melodee` is read once, on the first start, and never
  written, moved or removed (`src/hooks/carry_over.*`); test with copies of
  old-format data only (`tests/carry_tests.cpp` writes one). Never delete a
  user's data, on a Move or in a script.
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
  `src/schwung/schwung_pages.h`), so Melodee follows Schwung as it changes;
  adapt only what cannot be run, as `src/schwung/schwung_pages/host.js`
  adapts Schwung's `shadow_ui.js`. A file that takes Schwung's code says so
  at its top with Schwung's copyright line; Schwung's licence ships in
  `licenses/` (`tools/bundle.sh`); THIRD_PARTY.md says what was taken and
  where.
- Nothing here may change a Move for good: scripts stop and start Ableton's
  app, add folders under `/data/UserData` and say how to remove them. Try a
  build beside the installed Melodee first (`tools/install-schwung-tool.sh
  --beside`); ask Kerem before replacing the installed tool.
- Four-space indentation, `SPDX-License-Identifier: AGPL-3.0-only` headers,
  Conventional Commits.

Run `./build.sh quick` (build, unit tests) while working and `./build.sh`
(also the simulated Move's runs and the packages) before a merge to main.
On a Move: `tools/install-schwung-tool.sh HOST [--beside]` or
`tools/deploy-stock.sh HOST`; `tools/probe-stock.sh HOST` reads one. A
release for Schwung's module catalog is `tools/release.sh` on a commit
(README.md, "Release"); it tags, pushes and publishes nothing.

## Credit

Melodee is the work of Kerem Kiliç (Ellic Studio). Keep his name, Ellic
Studio and the copyright and SPDX headers as they are, and name Melodee by
Kerem Kiliç (Ellic Studio) as the origin wherever a fork describes where it
comes from.
