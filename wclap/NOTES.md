# FILT-R

A WCLAP port of [FILT-R](https://github.com/tiagolr/filtr) by tilr (AGPL-3.0, release v1.3.0). It is not an official build.

Build: `scripts/build-port.sh ../filtr` in `circuit-forge`. No submodules are needed.

## What works

Tried by script in the kit's test page, in Chromium, WebKit and Firefox:

- drawing cutoff and resonance patterns, undo and redo, the pattern buttons, linked and unlinked, choosing patterns by note or by
  the host: the module plays what is drawn
- the cutoff knob, or the host, moving the points of the pattern, and a drawn pattern moving the knob
- the sequencer for both patterns, also after reopening the editor, and the paint mode with its own patterns
- the menus for the filter type and mode, invert, reverse, double, clear, loading patterns, the options, import and export
- saving and loading the state with the editor open
- the UI scale and resizing, and the size after reopening
- the MIDI and audio triggers, the envelope's buttons, the display of the bands
- in Chromium and WebKit: editing before the host runs any audio, while it has stopped the audio, and after it goes on, and changing
  patterns in sync with the song, with the editor open and closed

Tried with the module alone: a signal in the sidechain triggers with Sidechain on, and not with it off, and drives the cutoff
envelope; the notes of the audio trigger and the CC that follows the pattern come out; the tempo without a transport, stopped, and
playing at 90 and 120 bpm.

The editor was compared with pictures the unchanged original drew natively. The differences seen are the corner for resizing, which
the port adds, and the darker button of message boxes.

The sound was compared natively with the unchanged original: 670 renders, among them every filter type in every mode, and the
states are identical to the bit. The finished module differs from a native build by rounding, as its maths library is another one: at
most -82 dB in 225 of 230 renders. The Ladder filter amplifies that, so it doesn't null against a native Mac build (up to -13 dB).
With the module's maths library in the native original the Ladder is identical to the bit too.

## What doesn't

- Loading a state while another pattern is selected moves the points of the loaded pattern with that number to the state's cutoff and
  resonance, as in the original.
- Paint patterns, the UI scale and the editor's size are settings of the plugin, not part of the state. They are only kept
  between sessions if the host gives the plugin a folder.
- Until the host runs audio for the first time, the editor shows the default paint patterns and size, and changes to them are
  dropped when the module's own arrive.
- The waves and levels in the editor are updated about 30 times a second.
- The menu of the filter types is wider than the editor at its smallest size, so its last column is cut off there.
- A note that changes the pattern while the sequencer is open makes `Sequencer::close()` put back the points on the audio thread without
  their lock, as in the original. An edit of the same pattern in that moment can collide with it.
- Changing patterns, the filter type and some settings allocates memory or waits for a lock on the audio thread, as in the original.

Not tested: the page in a native host, long sessions, the drum mode of the audio trigger by ear.

## What was changed

- `createEditor()` returns nothing with `FILTR_HEADLESS`: `module.wasm` plays and has no editor, `ui.wasm` holds a second
  processor that is only edited and shown.
- `getPattern()`, `Pattern::getContent()` and `Pattern::setContent()` were added, to send patterns between the two.
- `Pattern::buildSegments()` builds the segments before it takes the lock, so that the audio thread waits less.
- A state saved while a pattern change is waiting holds the pattern that was chosen.
- The point menu shows the mode of a loaded state.
- Grid and sequencer step, when linked and changed at once, no longer swap their values for ever, and a state in which they aren't
  linked keeps them.
- The button of a message box is darker: its text had the colour of the button.
- Import and export are left out of the module, the editor does them.

## Licences in the source tree

- The Ubuntu font is under the Ubuntu Font Licence 1.0.
- `Pattern::get_y_curve()` is based on SimpleSide (GPL-3.0).
- Filters are based on Saike's JSFX (MIT), Vital (GPL-3.0) and QuadMorphFilter (AGPL-3.0).
- `Splitter.h` is based on JSFX: 12 and 24 dB on the Linkwitz-Riley splitter by lewloiwc (CC0), 6 dB on the 3-band splitter by
  LOSER, whose licence we have not found.
- `RBJ` is a port of a part of `Effects/Tale/rbj_filter.jsfx-inc` in [TaleTN/JSFX](https://github.com/TaleTN/JSFX), Copyright (C)
  2012-2022 Theo Niessink (WTFPL 2).
