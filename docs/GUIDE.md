# Melodee on the Move

Melodee, the groovebox by Kerem Kiliç (Ellic Studio), on the Ableton Move:
its sampler and Chop on the 32 pads, sixteen tracks of kits, Schwung's synths,
audio and MIDI, a sequencer, a mixer with sends and buses, Song and a Looper.
Every Move key does what Ableton made it do; Melodee's own jobs take the keys
the Move leaves free. This guide is how to find them; docs/MOVE_CONTROLS.md
in the source has every control.

## Start and stop

- **From Schwung's Tools menu**: Tools > Melodee. Ableton's app stops while
  Melodee runs and comes back when it ends.
- **At power-on**, if you choose it: while the Move shows **Loading ...
  press Back to change**, press **Back**, turn the jogwheel to **Melodee**
  and press it. The Move starts in Melodee at every power-on from then on;
  choose **Schwung** the same way to change it back. Schwung Manager's
  **Boot** page (http://move.local:7700/boot) does the same from a browser.
- **Shift + Back**: back to Move, also when the Move started in Melodee.
  Save your Set before starting Melodee, as for any quit of Move.
- **Power button**: Melodee asks **SHUT DOWN?**, with the battery's charge
  beside it. Push the jogwheel to turn the Move off, saving first when
  AUTOSAVE is on (with it off the project stays as you last saved it, and
  the question says CHANGES NOT SAVED); **Back** keeps it on. Held for ten
  seconds, the button turns the Move off at once, unsaved.
- **Volume knob**: the volume, kept from one start to the next.

## The web page

Open **http://move.local:8080** on a computer joined to the Move.

- **By USB cable**: the page opens at once.
- **On Wi-Fi**: the page asks for a code. Press **Show a code on the Move**,
  then type the six digits the Move's screen shows. **Back** on the Move
  refuses, and that browser waits five minutes before it may ask again. The
  browser stays paired until Melodee stops.
- **Setup (Shift + Step 2) > WEB PAGE** shows where the page is: the USB
  address (open at once), the Wi-Fi one, the port, and while a Wi-Fi
  browser waits, the code to type there. Back closes it.

The page has three tabs. **Screen** mirrors the Move's screen live.
**Files** is Melodee's folder on the Move (`/data/UserData/Melodee`): play,
download, upload, rename and delete samples and projects. **Guide** is this.

## Where things are

Hold **Shift**: the steps with a job light. Places dim, the one open
bright; switches (metronome, 16 Pitches, Full Velocity, Repeat) bright while
on; Steps 14-16 in the track's colour. Shift + a step opens it; the same
again closes it.

- **Step 1** Projects (the Set Overview), **Step 2** Setup, **Step 3**
  Workflow (quantize, count-in, metronome, time signature).
- **Step 4** the **Mixer**; again for Knob FX, Pad FX and Flex Beat, and
  once more from Flex Beat out of the Mixer (Back leaves too).
- **Step 5** Tempo (the steps tap it), **Step 6** the metronome, **Step 7**
  swing.
- **Step 8** **16 Pitches** on a kit.
- **Step 9** **Keys & Scale**: the key, the scale and how the pads lay out
  notes.
- **Step 10** Full Velocity, **Step 11** Note Repeat and the arpeggiator.
  The arp has one rate, the same here and on a track's ARP page, and is
  never on with Note Repeat: turning one on turns the other off.
- **Step 12** the **Looper**, **Step 13** **Song**.
- **Step 14** the track's next empty pattern, **Step 15** doubles the
  pattern, **Step 16** quantizes it.
- **Shift + Loop**: Melodee's sequencer pages (Pattern, Entry, Roll, Motion,
  MOD, Macros, Feel, Follow, and on a kit Lane, where Euclid is);
  **Shift + turn** the page.
- **Note/Session** switches the pads between playing and the patterns grid;
  **Shift + Note/Session** shows all sixteen tracks.

## Undo and getting out

- **Undo** takes back the last change and names it (`UNDO TUNE A05`);
  **Shift + Undo** redoes. **Hold Undo** for the list of changes, with
  their track and age: go back or forward to any one.
- Opening another project starts its undo list afresh: the one before is
  gone.
- **Back** goes up a level: out of a menu, a browser or a sheet, back to
  where you opened it from. **Hold Back** to go straight to Play from any
  depth. On the projects (Shift + Step 1), Back opens the project picked as
  you let go; held, it goes to Play opening nothing.
- **Double-press Shift** to lock it: its light blinks until you press it
  again. Shift + a step or a knob then needs one hand; Back and Play stay
  themselves, and a kit's pads still play.
- **Copy + a pad, then another pad** copies (a kit pad's sound, a pattern,
  a project) while Copy is held: let Copy go first and nothing is copied.
- **Delete + a pad** on a kit goes in stages: the pad's notes in the
  pattern first; a pad with no notes is emptied; an empty pad closes the
  gap, the pads after it moving down one. On the projects, Delete + a pad
  asks first and the same pad again deletes.

## Tracks

The four track buttons are the four tracks of the bank in view. **Hold a
track button and press a step** to pick any of the sixteen; an empty one
offers a new track: a **kit**, a **synth** (a Schwung module), a
**keygroup** (SFZ and other instruments), **MIDI** or **audio**. **Shift + a track button** is its options: colour, name, MIDI in and out.

- **Copy + a track button, then another**: the first track copied onto the
  second; onto one in use it asks, and that button again (or the push)
  says yes. **Copy + a step, then another** does the same while a track
  button is held, on the sixteen tracks (Shift + Note/Session) or on the
  Mixer.
- **Delete + a track button**: asks to delete that track; the same button
  again (or the push) says yes, any other no. **Delete + a step** too, as
  above.
- **Move a track**: hold a track button (or open the sixteen), hold **Shift
  + Copy**, press its step, then the step where it goes; a track there
  trades places.
- **Mute + a track button** mutes it, **Shift + Mute + a track button**
  solos it. **Shift + Mute** on its own lets the solos go when anything is
  soloed (a track, a submix, a kit pad), and every mute when nothing is.

## Session

**Note/Session** shows the patterns grid: a row of pads a track of the bank
in view, a column a pattern number, eight at a time (**Left / Right**; **Plus
/ Minus** the bank of tracks).

- **A pad** launches that track's pattern (the next bar while playing;
  stopped, the transport starts with it). The playing one's pad again
  turns the track off from the next bar.
- **Slide a scene**: hold a pad and press pads in other rows; each launches
  as if pressed alone.
- **Chain**: hold a pad and press more of the same row; each plays once,
  then round again.
- **Copy** duplicates the selected pattern into the track's next empty
  one; **Delete** clears it. **Copy + a pad, then another** copies that
  pattern there; **Delete + a pad** clears it.
- **Shift + Copy** copies the selected column (every track's pattern of
  it, and its sequence) into the next empty column; **Shift + Delete**
  clears the column.
- **Push the jogwheel** for the column's sequence sheet: knob 1 its tempo,
  2 its name, 3 its colour; **Capture** keeps what every track is on now,
  **Delete** clears it, pads of other columns chain sequences, **push**
  launches it.

The jogwheel walks the selected track's items, as the Move's Device View
does: the track, its sound (a kit's last pad, a synth's module), then its
effects and `+`. The eight knobs follow the item in focus. **Push the
jogwheel** to open that item's browser; on a synth's module or a Schwung
effect the push goes into its pages, and its presets are in its Sections.
**Shift + turn** for a kit pad's pages (TRIM, LAYERS, TUNE, AMP ENV, PLAY,
CLOUD, MIX, FILTER, KIT FILT); on an effect it moves the effect along the
chain. **Shift + push** on a Schwung effect swaps it, on Melodee's effects
opens their options.

## Kits

A kit has 128 pads in eight banks, **A** to **H**, 32 of them on the pads at
once.

- **Plus / Minus** move the pads 16 at a time through the banks; **Shift +
  Plus / Minus** four pads at a time. They work with **Copy** held too, to
  copy a pad into another bank.
- **Shift + a pad** picks it without playing it.
- **Hold a pad and turn the Volume knob** for its level.
- **Mute + a pad** mutes it, **Shift + Mute + a pad** solos it, **Copy + a
  pad, then another** copies its sound, **Delete + a pad** clears its notes
  (again: empties it). **Shift + Delete + an empty pad** closes the gap: the
  pads after it move down one, with their notes.
- With the pad in focus in the Device View, **Mute + push** mutes it and
  **Delete + push** empties its sound, its notes kept.

## Loading samples and kits

Push the jogwheel with a kit pad in focus. The browser opens on its places:
STARRED and RECENT, **My Samples**, **Melodee** (the web page's uploads and
your saved kits), Recordings, the **Core Library** and all of the Move's
user data.

- **Turn** to choose; each sound plays as you land on it. **Push** opens a
  folder or loads the file onto the last pad. **Back** goes up.
- **Tap a pad** while browsing to pick the pad (and the bank) a file loads
  onto.
- **The Move's own drum kits** are in the Core Library under Track Presets
  > Drums (Acoustic, Electronic, Hybrid). Pushing one puts its 16 pads into
  the bank of the pad picked; the other banks stay.
- **A whole kit**: anything listed **KIT** loads whole onto the kit, all
  eight banks. That is a kit you saved (Melodee > Kits), any Melodee
  project (its kit), or an MPC drum program (.xpm, which asks for the whole
  kit or a bank at a time).
- **Shift + push** stars a file; **Delete** asks, then deletes it.

### Saving a kit

**Hold Shift in the browser** for its options:

- **STAR / UNSTAR**: the file under the cursor (first, so a Shift + push
  that is slow still stars).
- **SAVE KIT**: the whole kit, all eight banks with their effects, as
  `Melodee/Kits/<name>.mldp`. It lists as KIT; push it to load it back.
- **SAVE BANK A**, **SAVE BANK B**: the 16 pads of one bank in view, as
  `Melodee/Samples/Banks/<name>.mldb`, which loads into whichever bank you
  pick.
- **SAVE SAMPLE**: the last pad's sample as you trimmed it.

The Set Overview (Shift + Step 1) can also take a kit from another project:
pick the project, push the jogwheel, **LOAD KIT**.

## 16 Pitches

**Shift + Step 8** on a kit: the left 16 pads are one bank of the kit, the
right 16 play the last pad at 16 pitches up the project's key and scale.

- **Tap a left pad** to choose which sound the right 16 play.
- **Plus / Minus** move the pitches an octave.
- **Shift + Plus / Minus** move the left 16 a whole bank, **A** to **H**, so
  every pad of the kit can be reached.
- **To sequence pitches**: play a pitch on the right 16, then press steps;
  each step gets the pad at that pitch. Or **hold a step and press pitches**:
  each one goes on the step beside the others, pressed again it comes off.
  With Rec on, what you play is recorded at its pitch.

## Notes and keyboard layouts

On a synth, MIDI or keys track the pads play notes. **Shift + Step 9** opens
Keys & Scale:

- **MODE**: **IN-KEY** (only the scale's notes), **CHROMATIC** (every
  semitone), **PROG** (chords of a progression) or **DRUMS** (two 4x4 banks,
  for a drum module or a Move kit).
- **ROWS**: **OCTAVES** or **4THS**. **CHROMATIC with 4THS is an isomorphic
  grid**: each pad a semitone to the right, each row a fourth up, every
  chord and scale the same shape everywhere.
- **KEY** and **SCALE**: the project's, Ableton's 35 scales among them.
- **Plus / Minus** move an octave; **Shift + Plus / Minus** a note of the
  key.

Setup (Shift + Step 2) > PADS > LAYOUT sets whether the 32 pads read as the
Move's rows of eight or as two MPC 4x4 banks side by side.

## Steps and step locks

- **Press a step**: the last pad's note (or the notes you hold) goes on it.
  **Tap a step** with a note to clear it. Holding a step never clears it.
- **Hold a step** to edit it: **turn a knob** to lock that knob's value on
  the step (a step lock; the steps it covers light red); **the Volume
  knob** sets its velocity, **the jogwheel** its length, **Plus / Minus**
  transposes it, **Left / Right** nudges it, **another step** stretches it
  up to there. **Delete + a step** clears it, held or not.
- **Hold a step and push the jogwheel**: the knobs become TRIG (chance,
  condition, ratchet, ramps, accent, slide, tie); push again for the locks.
- **Delete + touch a knob** clears its locks; **Mute + touch** turns them
  off and on.
- **Copy + a step, then another** copies it.
- **Rec** records what you play (a bar's count-in from stopped); the whole
  take is one undo step. **Capture** keeps what you played without Rec.

## Loops and lengths

- **Hold Loop and turn the jogwheel**: the pattern's length in bars.
- **Hold Shift and Loop and turn the jogwheel**: the length a sixteenth at
  a time, so a pattern can be **shorter than a bar** (a half bar is 8
  sixteenths).
- **Tap Loop** for Loop Mode: the steps are bars. Press one to see it, **hold
  one and press another** to loop those bars, **press one twice** for a
  one-bar loop.
- **Left / Right** move through the pattern a page of 16 steps at a time (a
  bar of 4/4 at sixteenths).
- In Loop Mode, **hold a bar** and use **Plus / Minus** (long: an octave),
  **Left / Right** (long: a whole step; with Shift, finely), the jogwheel or
  the Volume knob on its notes; **Delete + a bar** clears it.

## Halve, double, transpose a pattern

On a Play screen or in Loop Mode, **hold Loop** and:

- **Left** halves the pattern (its first half), **Right** doubles it (the
  notes repeated, as Shift + Step 15). The screen says how many bars.
- **Shift + Left** plays it at half speed: twice as long, the notes twice
  as far apart, none lost. **Shift + Right** at double speed: the notes
  twice as close, the pattern half as long. At 128 bars Melodee says so and
  leaves it.
- **Plus / Minus** transpose every note a semitone; held, an octave.

Each is one undo step. The same jobs are on the Pattern page's push (Shift +
Loop, then push the jogwheel).

## Time-stretch

- **A kit pad**: its **TUNE** page (Shift + turn to it) has **WARP**: **SEQ**
  fits the sample to the tempo, a percentage stretches it by that much, the
  pitch kept. **FOLLOW** on the same page fits every loop of the kit to the
  tempo by the tempo found in it.
- **An audio track**: **Shift + turn** to its **WARP** page: warp on or off,
  the take's BPM, and its pitch in semitones and cents.

## Audio tracks

An audio track plays a recording, a **take**, for each pattern.

- **Push the jogwheel** for the browser: **a sound file pushed there becomes
  the playing pattern's take**. Melodee finds its tempo, sets the pattern to
  its whole bars and turns WARP on, so it follows the project's tempo (a file
  whose tempo it cannot find plays at its own speed, WARP off, over the bars it
  needs). Undo brings back the take before it.
- **Sampling** opens its INPUT (source, monitor, gain); **Rec** arms it and
  the next pass of the pattern is recorded.
- **Knobs 1-6** are the take's CLIP: level, start, end, fades, reverse.

## Sampling and Chop

- **Sampling**, then a pad: records onto that pad; the pad again, or
  Sampling, stops. **Shift + Sampling** puts the last 25 seconds of the input
  on the next empty pad.
- **Shift + push the jogwheel** on a kit pad: Sample Options, with **Chop**,
  Reverse, Trim, Normalize and Save.
- In Chop the pads play the slices; **the jogwheel** sets how many,
  **knobs 1 and 2** the slice's start and end, **knob 3** the chop type;
  **push** places the slices on pads; **Shift + a pad** splits that slice
  in two.

## Mixer, sends and buses

**Shift + Step 4** opens the Mixer: eight tracks on the knobs, **Left /
Right** for 1-8, 9-16 and the submixes S1-S8. **Turn the jogwheel** to
change what the knobs set:

- **LEVEL** and **PAN**. **Push the jogwheel** on them to open the selected
  track's effects (a kit or a synth track; on other tracks the push does
  nothing).
- **SEND A** to **SEND D**: how much of each track goes to the four FX
  buses. **Push the jogwheel on a SEND page** to open that bus's chain: its
  RETURN level first, then `+` to add effects (reverb, delay ...).
- **MAIN**: the returns and the master's compressor; push for the master's
  chain.
- **EQ** and **COMP** of the track in hand; push turns them off or on.
- **A track's OUTPUT** (the track item in the Device View) sends it to a
  submix, S1-S8, with its own chain.
- **The steps** select a track; **Mute + a step** mutes, **Shift + Mute + a
  step** solos, **Copy + a step, then another** copies a track, **Delete +
  a step** asks to delete one. **A track button** selects that track too;
  the Mixer stays open.

A track's own effects are in its Device View: turn the jogwheel past its
sound to `+` and push.

## Song and the Looper

- **Shift + Step 13**, Song: the bank's four tracks as lanes, a row each,
  eight bars on the pads. Push on empty time to place a pattern; **Rec**
  writes the patterns you launch as clips. **Sampling** on Song exports a
  mixdown, stems, MIDI, an MPC 3 project or an Ableton Live Set.
- **Markers** on Song: **Shift + push** puts one at the cursor (on one,
  its next name); **Shift + turn** steps the name under the cursor either
  way; **Delete + push** removes it. **Shift + Left / Right** jump between
  them.
- **Shift + Step 12**, the Looper: a pad row a loop, L1 the top row. **To
  clear a loop**, hold its clear pad (the row's fourth) or hold **Delete**
  and press any pad of its row.

## Saving

The project saves itself a few seconds after each change and on the way out
(Setup's AUTOSAVE can turn that off). **Shift + Step 1** shows the projects;
push the jogwheel on the open one for Save, Save as new, Rename, Colour and
the rest. Samples are kept by path: one that has gone keeps its pads, silent,
until it is back.
