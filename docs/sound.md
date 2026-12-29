# Sound

The terminals have a piezo sounder for the alarm and the keyboard clicker.
em34xx plays that piezo's sound on the host's default audio output, with
the firmware's own timing and levels. Where no output opens, the terminal
is silent: nothing stands in for its sound, the desktop's alert sound
included.

## The hardware (3477)

From the 3477's firmware, traced in em34xx while driving Setup, and from a
recording of a real 3477 (a phone, keyboard noise and mains hum filtered
out).

Registers of the system gate array:

- `20010`: bit 7 sounds the alarm; bits 6-0 are the level of the next
  sound, alarm or click (observed). Setup's volume settings write these
  values (observed):

  | | Off | 1 | 2 | 3 | 4 | High |
  |---|---|---|---|---|---|---|
  | Alarm volume | `00` | `07` | `0A` | `1F` | `40` | `5D` |
  | Clicker volume | `00` | `10` | `18` | `1F` | `3F` | `48` |

- `20011`: a click is the clicker level written to `20010` with bit 7
  clear, then `04` written here (observed). The firmware never clears the
  register between clicks, so every write with bit 2 set is one click.
- `20015` bit 1, the speaker gate: never set on these paths (observed). It
  is reported to the machine but not played.

Timing follows the firmware's 50 Hz timer (observed in emulation; matches
the recording):

- an invalid key: the alarm for 13 ticks, 260 ms (recorded: 249 ms);
- selecting an alarm volume in Setup: a 600 ms sample;
- selecting a clicker volume: three clicks 200 ms apart (recorded:
  196-219 ms);
- power-on: the alarm is on from reset, at level `1B`, until the early
  checks pass, about 37 ms in emulation.

The sound (observed, recording):

- one resonance at about 3.43 kHz, nearly a sine: the 2nd and 3rd
  harmonics are 40-65 dB down;
- a click is a burst of about 12 ms;
- loudness is not linear in the level. The clicker's High, 4, 3 and 2
  measured 0, -0.8, -12.0 and -18.4 dB. Amplitude proportional to
  level^1.8 fits within 1.3 dB (hypothesis: three steps, a phone recording
  with automatic gain). Level 1 is faint but audible.

The 3486 and 3487 use the same latch (observed: the 3487 image writes
`20010` with the 3477's values at POST), and their sound is the 3477's.
The 3483 reports its alarm and clicker on `58402` (bringup-3483.md,
"Alarm and clicker") and plays the same piezo.

## In em34xx

- The gate arrays report the alarm on and off and each click, with its
  level (`AudioSink`, `machine/peripherals.hpp`). The machine stamps each
  event with the emulated time (`SoundEvent`) and passes it to its
  `SoundOutput`.
- `PiezoSynth` (`sound/piezo.hpp`) plays them: a 3430 Hz sine at
  amplitude 0.5 x (level/127)^1.8, the alarm for as long as the firmware
  holds it and each click for 12 ms, with 1 ms ramps so starts and stops
  do not pop. It plays each event at its distance in emulated time from
  the one before, 50 ms behind, so a sound lasts as long as the firmware
  holds it however the host schedules the emulation thread. While nothing
  sounds and the emulation has drifted further than that from the host's
  clock (a pause, another speed, a new machine), it starts its timeline
  again.
- `AudioOutput` (`sound/audio_output.hpp`) opens the host's default
  output with [miniaudio](https://miniaud.io) (public domain or MIT-0,
  from vcpkg; playback only): WASAPI, DirectSound or WinMM on Windows 7
  and later, Core Audio on macOS, PulseAudio or ALSA on Linux. No output,
  no sound; it is logged in the `sound` category.
- The Application builds both when it has a front end, so every front end
  (em34xx-qt, em34xxw, em34xx.app and the SDL em34xx) plays the same sound
  without code of its own. Tools and tests stay silent.

## The switch

`--no-sound`, or `[sound] enabled = false` in a configuration file, keeps
the terminal silent and its audio output closed. The GUIs keep it in
`settings.toml` (`[sound] enabled`, on by default) and show it in Settings
as "Enable sound"; a change applies at once (`Application::set_sound`). The terminal's own Setup volumes still apply
while it is on, the clicker's Off included.

`EM34XX_AUDIO=none` in the environment keeps the output closed whatever
the settings. The test suites set it, so that a terminal booting in a test
does not sound its POST alarm through the speakers.

## Not yet

- The speaker gate is not played (no firmware path seen to use it).
