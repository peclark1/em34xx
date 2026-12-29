# 3477 bring-up log

Hardware facts and hypotheses for the 3477, as worked out from running the
firmware. Each entry is labelled **observed** (seen in emulation or on
hardware), **documented**, or **hypothesis**. This file describes hardware
only: register addresses, bit meanings, reset values and protocols.

## Memory map

| Range | Contents | Status |
| --- | --- | --- |
| `00000-1FFFF` | RAM, 128 KiB | Observed: the firmware tests and clears all of it. Includes the character window (`08000-17FFF`, cell offsets in the display registers are relative to `08000`) and the character-generator RAM (`18000-1FFFF`). |
| `20000-200FF` | System gate array (registers at `20000-2003F`) | Observed. |
| `20100-201FF` | Display controller (registers at `20100-2013F`) | Observed; see `src/hw/display_controller.hpp`. |
| `40000-7FFFF` | Optional RAM, absent | Observed: probed by a write/read-back on every boot. Mapped as open bus (reads `FF`, writes ignored) so the probe is not an unexpected access. |
| `A0000-BFFFF` | Optional feature ROM, absent | Observed: a signature word near the top is read on every boot. Mapped as open bus. |
| `C0000-DFFFF` | ROM `95F4172` | Observed. |
| `E0000-FFFFF` | ROM `95F4171`, reset vector | Observed. |

No port I/O is used, and no 80186-only opcode is executed (observed), so an
8088 core is sufficient. The CPU type and clock are still board-level
questions; 8 MHz is a pacing placeholder.

## System gate array (`20000`)

Registers are 16 bits wide at even addresses. Where a register belongs to
the two Twinax channels the even byte is channel 0 and the odd byte channel 1
(observed: per-channel code reaches its byte through a pointer to `20000` or
`20001`).

| Address | Dir | Function | Status |
| --- | --- | --- | --- |
| `20000/1` | R/W | Twinax channel control (ch 0 / ch 1), see [Twinax engine](#twinax-engine-20000-20009-20015-20020-2002b) | Observed access, hypothesis meaning. |
| `20002/3` | R | Interrupt request register (16 bits); also read as per-channel status | Observed. |
| `20002/3` | W | Acknowledge: write 1 to clear. Clearing a channel's `02` also clears its `08` (see [Channel events](#channel-events)). | Hypothesis, strong (`FFFF` clears all at init; handlers write their own bit); the `02`/`08` coupling is a hypothesis. |
| `20004/5` | R/W | Interrupt enable mask, 1 = enabled; readable | Observed use; bit map hypothesis. |
| `20006` | W | Written `FF` at init; function unknown | Stored. |
| `20007` | R/W | Bit 0: keyboard interrupt enable | Observed. |
| `20008/9` | W | Twinax station addresses (`20008`) and engine control (`20009`), see below | Observed use, hypothesis meaning. |
| `2000A` | R | Configuration straps, see below | Observed. |
| `2000A` | W | Timed output latch, function unknown | Stored. |
| `20010` | W | Status/alarm latch: bit 7 = alarm on, bits 6-0 = level of the next sound, alarm or click (Setup's volume settings); `9B` while booting or after a fatal error | Observed (sound.md). Logged in the `sound` category. |
| `20011` | W | Bit 2: one click at the level in `20010`, each write | Observed (sound.md). |
| `20012-20014` | | Keyboard interface, see below | Observed. |
| `20015` | W | Bit 1 = speaker gate (click/beep codes); bit 0 set at end of POST; bits 7, 6, 4, 3, 2 = Twinax loop-back test control | Hypothesis. |
| `20020-2002F` | R/W | Twinax engine loop-back test registers: transmit DMA address (`20020`) and count (`20022`), frame generator (`20024-28`), receive latch (`2002B`) | Hypothesis. |
| `20030` | R/W | Printer port data | Observed use; see "Printer port". |
| `20031` | R/W | Printer port: written, bit 0 nSTROBE and bit 1 nINIT; read, the status lines in bits 0-3 | Observed use, line assignment a hypothesis; see "Printer port". |

Everything else in the page is plain storage.

### Interrupts

There is no 8259 and no end-of-interrupt write (observed). Each source has a
fixed vector, presented on the interrupt-acknowledge cycle. Bit assignments
are a hypothesis consistent with every mask value the firmware uses:

| Source | Request | Enable | Vector |
| --- | --- | --- | --- |
| Timer | `20002` bit 15 | mask bit 15 | `06h` |
| Twinax ch 0 event | bit 0 | mask bit 0 | `07h` |
| Twinax ch 1 event | bit 8 | mask bit 8 | `08h` |
| Twinax ch 0 status | bits 1-6 | mask bits 1-6 | `09h` |
| Twinax ch 1 status | bits 9-14 | mask bits 9-14 | `0Ah` |
| Display | display controller (`20136` acknowledges) | none identified (always enabled) | `0Ch` |
| Keyboard | receive status (`20014` clears) | `20007` bit 0 | `0Eh` |

Priority, highest first, is the table order. Requests are levels: a source
stays pending after the acknowledge cycle until it is cleared, which matches
handlers that first narrow the mask and then enable interrupts (observed).
Vectors `00h-0Eh` are the only ones in use; NMI is not used (observed).

### Timer

A fixed-rate tick sets request bit 15. The rate is not programmable
(no rate register is written). **50 Hz** is a strong hypothesis: the firmware
counts an hour meter with prescalers that give exactly one increment per
hour at that rate. The emulator derives it from CPU cycles and the model's
clock (`clock_hz / 50`).

### Configuration straps (`2000A`)

| Bits | Meaning | Status |
| --- | --- | --- |
| 0 | Test/diagnostic strap; 0 for normal operation | Observed (read), meaning hypothesis |
| 3-1 | Display type. Only `010`, `110` and `111` (byte values `04`, `0C`, `0E`) are accepted; anything else makes POST beep for ever | Observed |
| 5-4 | Boot mode: `00` normal; `01`, `10`, `11` select manufacturing/burn-in modes | Observed (mode select), meaning hypothesis |

The three accepted codes are display types 3, 4 and 5. The firmware reports
the type in the Read Info VPD as the model suffix after "3477": `FD0`, `FE0`
and `FW0` respectively, always with the monochrome model ID `24` (observed).
Type 5 also has its own character-cell height (19 instead of 21 scan lines
in the 24x80 format) and monitor-control setting in `2012F`, so it is a
different tube.

### Colour

The firmware knows six display types, with VPD suffixes `FG0`, `FA0`,
`FD0`, `FE0`, `FW0` and `FC0` (types 1-6). Type 6 is colour, and the code
handles it everywhere (observed): model ID `50` for Read Device ID `8C`
and the extended ID, Read Info monitor characteristics `FA` instead of `7A`,
ECB info `E0` instead of `C0`, four ECB planes instead of three, colour
attribute tables, its own `2012F` and `20128` settings and video-signature
table entries, and mode records and fonts (21/18/12 scan-line cells, as
types 3 and 4).

The type is written in one place only: the strap decoder at the start of
POST, which yields types 3, 4 and 5 and nothing else (observed). No other
input sets it. Not the other `2000A` bits, the `2012F` sense bits,
`20006`, the I2C devices or the battery-backed setup values (observed).
So **this ROM pair cannot identify as a colour 3477**, nor as `FG0` or
`FA0`. The 1989 PAI lists FGx (14" green), FAx (14" amber), FCx (14"
colour) and FDx (15" green) (documented). This ROM accepts only the 15"
family (FD/FE/FW). The 14" models, colour included, presumably ran a
different POST ROM, whose decoder maps other strap codes to types 1, 2 and 6
(hypothesis).

### The colour unit's firmware (`65f2995.bin`, `65f2996.bin`)

That different ROM exists: a pair dumped from a colour 3477 (roms/ROMS.md),
which the variant `3477-FC` runs on the same board model. Observed with it:

- **Straps.** It reads `2000A` bits 3-1 like the other pair but accepts
  only `001` (byte `02`), which gives display type 6; any other code makes
  POST sound the alarm for ever with the picture off. The monochrome pair
  rejects `02`. The straps are therefore the monitor's sense lines: the
  tube tells the logic board what it is (documented for the connector:
  three sense pins with pull-ups, two of them grounded by the colour
  monitor, flatpack.microwavepizza.co.uk InfoWindow notes).
- **Picture on.** It keeps `20128` bit 4 clear and writes the register
  with bit 6 once a screen is ready (`40` in the display test, `C0` in
  use), as the 3486 family's firmware does. The colour unit's display
  description takes bit 6 as "picture on" (hypothesis); the monochrome
  unit's keeps bit 4.
- **Display test.** Unlike the monochrome pair's type 6 path (no
  measurements), this firmware measures eight signatures. The values it
  accepts are, in order: selector 1, 2 and 3 on the first screen `0`, `2`,
  `2`; the second screen selector 1 `0` and selector 0 non-zero; then `6`
  (selector 3), `D` and `7` (selector 1) on three more screens. These equal
  the 3487 colour unit's values for the corresponding screens, which
  supports one signature function for both families (hypothesis). The
  temporary shim has entries for them.
- **Cells and stroke weight.** The 24x80 format has 12-dot cells with
  strokes one dot wide, 960 dots per line; the monochrome unit's are 16
  dots wide with two-dot strokes. That is the 3486 family's geometry, so
  the colour unit is drawn the same way (docs/bringup-3486.md, "Stroke
  weight"): lit dots last half a dot longer, and the beam keeps the width
  it has on the 1280-dot tube. Drawn dot for dot with a beam a third wider,
  the text was blurred and reversed text hard to read (observed in the
  emulator). Not compared with a real colour 3477 tube (hypothesis).
- **Keyboard.** After the handshake it sends its echo (`EE`) by writing
  `20012` while the line is already released (`20013` = `02`) and waits
  for the answer; the monochrome firmware holds the line (`03`), writes
  and releases. The keyboard interface sends a byte written in either
  state. Without that the colour unit shows a keyboard error (`K` in the
  status line) and resets the keyboard on every key.
- **Setup.** Its setup block is not the monochrome firmware's: given a
  battery-backed RAM image saved by the other pair it resets the
  selections. The emulator keeps `3477-FC.nvram` apart from `3477.nvram`.
- **On line.** With a station address chosen in Offline Setup it answers
  the controller as model ID `50` (`ID C2, model 50 (3477), 27x132`) and
  shows a TN5250 host's sign-on screen in colour.

Untested on this firmware: the second session, printer sessions, 27x132
and 43x80 pictures, the alarm, and everything listed as open for the
monochrome unit.

### Earlier experiment on the monochrome pair

Forcing type 6 in RAM after the decoder ran (a private experiment, not an
emulator setting) brings the station on line with model ID `50` under
`--twinax-host wsc`. The screen is then blank, because colour mode leaves
`20128` bit 4 clear and the display model treats that bit as "video on"
(observed). In colour mode the bit must mean something else (hypothesis).

27x132 is offered on every type: mode records and 132-column fonts exist
for all six (observed), and the PAI says the same for all models
(documented).

Straps per variant (docs/models.md):

| Variant | Straps | Reported model, 8C / Read Info ECB | Status |
| --- | --- | --- | --- |
| `3477-FG`, any phosphor | `0C` (type 4) | `3477 FE0`, `24` / `C0` | hypothesis |
| `3477-FC` | `02` (type 6) | `3477 FC0`, `50` | observed with the colour unit's own ROM pair (see below) |

The firmware's paper-white type (`0E`, type 5, `3477 FW0`; hypothesis: W =
white) is not selected by any variant: paper-white is a phosphor of the
monochrome unit. Type `010` (`FD0`) is not selected either. The whole byte can be
overridden with `--straps HEX` or `[emulator] straps`.

### Display test and the sense lines (`2012F` bits 7-4)

POST's display test (`VDO`) is the only user of `2012F` bits 7-4 and
uses them as a **video signature** (observed protocol, hypothesis meaning):

- Written bits 6-5 select a source and bit 7 starts a measurement. The test
  waits for the start of vertical retrace (bit 3), writes the selector with
  bit 7 clear and then with bit 7 set.
- It then requires that retrace ends within 10-31 status reads and that
  the next retrace begins after 629-1888 reads, i.e. one field later, and
  reads bits 7-4 at that moment. The model's 60 Hz frame with a retrace of
  1/90 of the frame meets both windows (observed).
- Selectors `01` and `10`: the nibble must equal a value that depends on
  the screen contents (a few marked cells at the corners of the main area
  and the ends of the status line, in the 24x80, 27x132 and 43x80
  formats; a nearly empty screen; the same with the cursor shown), on the
  selector and on the display type (types 3 and 4 share their values,
  type 5 has its own). On types 3/4 both selectors give the same value for
  the same screen, on type 5 they differ, which suggests separate video
  signals (colour planes or intensity) per selector.
- Selector `00`: the nibble only has to be non-zero (read up to ten times).
- Any mismatch fails the test; POST then sets the alarm latch and halts.

So the hardware folds the video of one field into a 4-bit value. Its exact
function (which signal, which pixels and blanking intervals count, the
feedback polynomial) is unknown. It cannot be a monitor ID: the values
change with the screen contents.

What the test sets up (observed, from the register and RAM state at each
measurement):

- The character generator holds only the test's own glyphs: a 2x2 dot
  block, a full-height pattern of alternating columns, and a 2x2 block in
  the second font; everything else is zero after the RAM test.
- The marked cells are: top-left reverse, top-right underlined,
  bottom-left with column separators, bottom-right from the second font,
  and the two ends of the status line (one of them high intensity). The
  132-column format starts on an odd address (`4201`).
- The "nearly empty" screen puts the striped glyph in the cells just
  outside the main window and the status line, where it must not be
  displayed, and a blank glyph with attribute `60` in row 0, column 1.
- The cursor subtest reuses that screen: cursor at row 0, column 1
  (`20117`/`20118`), `20127` = `40` (cursor on, no blink, hypothesis from
  the bit's use in normal operation), and `20129` with its high nibble
  cleared (`00`, or `0F` on type 5).
- Types 3 and 4 run with identical register settings, so their shared
  expected values are one case, not two.
- In all three formats, rows x scan lines + register `0E` is constant per
  type: 551 lines on types 3/4, 529 on type 5. So `0E` is the vertical
  blanking in scan lines and the frame length is fixed per tube.
- An empty screen must give `0` on types 3/4 and `F` on type 5.
- The firmware still contains two subtests for selector `11` (the corner
  screen and the cursor screen), but no table entry uses them (observed).
- During the test `2012F` bits 4-3 are `11` on every type; in normal
  operation they are `11` only on types 1, 2 and 6 and `00` on the 15-inch
  types 3-5 (observed). Their meaning is unknown.

**Selectors `01` and `10` (hypothesis, consistent with every expected
value).** `20129` bits 3-0 are `F` on the paperwhite set-up of the test
and `0` on types 3/4. In normal operation the firmware sets them to `F`
(together with `20128` bit 5) only on type 5 with the setup's reverse-image
choice, so they invert the video (dark characters on a light screen). If
selector `10` taps the video before that inversion and selector `01` after
it, then:

- on types 3/4 both selectors see the same stream: equal values for the
  same screen (observed in the expected values);
- on type 5 they see complementary streams, so for a linear signature the
  two values differ by the signature of an all-lit raster, which is what an
  empty screen gives through selector `01` (`F`): the two values for the
  same screen are bitwise complements (observed in the expected values).

That accounts for three of the twelve values structurally; the others need
the actual signature function.

**What has been excluded (private tooling, 2026-11-20).** Any 4-bit linear
signature register with a zero start can be written as `M x (sum of x^k
over the lit clocks, modulo its feedback polynomial)`, where the 4x4 matrix
`M` absorbs the injection point and the readout. Testing whether one `M`
maps all screens to their expected nibbles (a rank test over GF(2)) covers
every injection and readout at once, and with 9-10 equations for 16
unknowns a wrong model passes by chance with probability 2^-16 or less. With
the selector model above, 6912 rendering variants (80-column cell 12 or 16
dots; column separator none/left/right/both, full height, underline lines
only or alternate lines; cursor underline, last line, block, from line
`10`; status rule on the underline lines, last line or the status row, or
off; high intensity and attribute bit 6 shown or hidden; font 2 shown or
hidden; status row shown or not) and every feedback polynomial, **no
model passes**, for:

- one clock per dot, active area only;
- one clock per dot through horizontal blanking (any horizontal total, a
  separate total and offset for 132 columns), with the result latched at
  the end of the active area or at the start of vertical retrace;
- one clock per two dots (a 30 MHz clock against a doubled dot rate) with
  the even dot, the odd dot, their OR or their AND as input;
- four dots per clock into a 4-bit multiple-input register (both bit
  orders, Galois and Fibonacci forms);
- a 16-bit serial signature (CRC-16, CCITT, the HP 16-bit signature
  polynomial, both bit orders) read out as fixed nibbles.

The one near-miss: with the result latched at the start of vertical
retrace and free horizontal totals for both column modes, a few variants
pass on the reducible polynomial x^4+x^2+x+1 (period 7), all with the
second font not displayed and no status row. Random expected values give
0-3 such passes in the same search, the readout matrix they need is not
a plain register tap, and the passing variants need font 2 hidden, so this
is treated as chance, not as a model.

A single wrong rendering detail is enough to fail this test, so the result
does not exclude a linear signature as such; it says that the rendering or
the tap point differs from every variant above in some detail that
cannot be inferred from the firmware alone. The previous search (event
counters mod 16, 4-bit slices of the character bus) found nothing either.

**Timing (hypothesis).** The 3486 board has a single 30 MHz oscillator and
a V20 CPU (see docs/bringup-3486.md); the 3477 is assumed to be the same
design. A 960-dot (80 x 12) or 1280-dot (80 x 16) active line cannot fit a
~30 us line at 30 MHz, so the dot rate is a multiple of the crystal (for
example both clock edges, 60 Mdot/s). If the first timing register (`67`
= 103) is the horizontal total minus one in units of 8 crystal clocks (one
16-dot 80-column cell at 60 Mdot/s), a line is 832 clocks = 27.7 us
(36.1 kHz), the frame 551 lines = 65.4 Hz on types 3/4 and 529 lines =
68.2 Hz on type 5, with 80 of 104 units active (77 %). Not confirmed;
the 132-column format then has a narrower active area at the same dot
rate, which would explain why only it sets the extra registers `25`/`2D`
(horizontal position, hypothesis).

**Observation that would resolve it.** The unknown is the signature
function itself, and the expected values only sample it on six screens.
The decisive experiment is on the real hardware, with a small test EPROM of
our own (not IBM code) in place of the system ROM: set a format, clear the
screen, light **one dot** (a one-dot glyph) at a chosen cell, line and
column, run the same measurement (`2012F` = selector with bit 7 clear,
then set, at the start of vertical retrace; read bits 7-4 at the next
one) and show or beep out the nibble. About twenty single-dot positions
(adjacent dots in one line, the same dot one line and one row lower, the
first and last column, the status row) give the impulse response directly:
whether the register is linear, its polynomial, how many clocks a dot, a
line and the horizontal blanking take, and the readout. Without a custom
ROM, a scope on the video and sync outputs (line frequency, dot clock,
active width) and close-up photos of a column separator and of the cursor
in each format remove the rendering unknowns, which would make the
search above decisive.

**Timing fixed from the board (2026-11-20, private tooling).** With the
59.8185 MHz crystal as dot clock and 104 units of 16 dots per line (the
132-column format packing two 8-dot characters per unit), the searches were
repeated with the line length fixed and the window = one frame (551 or 529
lines):

- a different reading of the type-5 complement: `20129` bits 3-0 XORed
  into the **readout** (`sel 01` = signature XOR `F`) instead of inverting
  the video. Dot-serial, active area only: no model passes;
- per 16-dot character time, a 1-bit function of the dot word (OR, AND,
  parity, any single dot) into a serial 4-bit register, or a 4-bit function
  (OR or XOR per 4-dot group, XOR fold, any 4-dot group, both bit orders)
  into a 4-bit MISR, every feedback polynomial, active area aligned to the
  top or the bottom of the frame, with the readout-XOR or video-inversion
  reading. Many models pass, but the same search with random expected
  values that keep the real data's structure passes as often (1400-10000
  hits per random set against 150-2600 for the real values), so the nine
  independent equations cannot single out a model in this family. Nothing
  here is a candidate.

So the board timing does not make the existing data decisive: the
expected values are too few for any family flexible enough to contain a
plausible gate-array design. The single-dot measurement above is still
what is needed.

**TEMPORARY shim (implemented, `src/hw/display_controller.*`).** Until the
function is measured, the display controller stands in for it so that the
firmware can boot:

- Bit 7 written 0 -> 1 starts a measurement; at the next start of vertical
  retrace the result is latched into bits 7-4 and held until bit 7 is
  cleared (observed protocol).
- The result is looked up in a table keyed on the selector (bits 6-5) and a
  64-bit FNV-1a **fingerprint of the displayed frame**: the CRT timing block
  and cursor registers (`00-18`), the mode block (`25-2E`, which includes
  the inversion bits in `20129`), the window starts (`30-35`), and for every
  displayed cell its three bytes and the glyph scan lines it fetches. The
  display type enters through the timing registers, which differ per tube.
- The table has twelve entries: the six test screens on types 3/4 (which
  share their raster settings) and on type 5, with the results a working
  unit measures for them (the values the test requires). A frame that is
  not in the table gets a placeholder nibble derived from the fingerprint;
  selector `00` never reads `0`.
- It does not look at the CPU, the firmware's code addresses or its stack,
  and holds no ROM bytes. It is on by default; `--no-vdo-shim` or
  `[emulator] vdo_shim = false` turns it off (bits 7-4 then read `0` and
  POST stops at the display test with the alarm on).

Remove the table and implement the real function as soon as single-dot
signatures (above) or the gate array's documentation are available.

### Screen cells: attributes, colour and non-display

A cell is three bytes: character, attribute, extension. Read from the
cells the firmware writes for a TN5250 host's sign-on screen that uses
green, white, red, yellow and blue blocks, column separators, an underlined
field and a password field, compared with IBM PCOMM's picture of the same
screen (observed unless marked):

| | 3477 (both ROM pairs) | 3486 family |
| --- | --- | --- |
| Reverse, underline, column separators | attribute bits 0, 2, 4 | the same |
| High intensity, monochrome units | attribute bit 1 | attribute bit 1 |
| Blink | attribute bit 3 (hypothesis) | the same (hypothesis) |
| Font 2 | attribute bit 7 | the same |
| Colour guns, colour units | attribute: red `02`, green `20`, blue `40` | extension: blue `02`, green `04`, red `08` |
| Non-display, all units | extension bit 7 | attribute bit 5 |

- Colours are the gun combinations: yellow is red + green (`22` / `0C`),
  white all three (`62` / `0E`). Turquoise and pink follow (hypothesis; not
  on that screen). A cell with no gun has not been seen and is drawn green.
- The status line's cells are blue on both colour units; the rule above it
  is drawn blue too (hypothesis: its colour is in no register seen).
- The monochrome 3477 writes attribute `20` for some plain cells and `00`
  for others; they are drawn alike.
- The colours are in the cells: nothing was found to come from the
  EEPROM or the setup values. The shades are the emulator's own choice.
- Each board states its bits in its display description
  (`DisplayLayout::Cells`, `src/models/board_*.hpp`).
- Before this was read from a colour firmware, the model guessed the
  colour from attribute bits 4-1 and hid cells with 7 in bits 2-0. That
  drew blue as green and red as white, and showed non-display fields.

### Auto dim (`20129` bit 7)

On line, about 600 s after the last key or, with no key, after power-on
(the interval of the saved setup used), the firmware (observed, with
`--twinax-host wsc`, the same on the 3477, the 3477-FC and the 3487):

- writes `20129` = `C0` (`40` until then) and `20127` = `20` (`60`);
- puts a screen-shaped symbol in column 50 of the status line and removes
  the row/column indicator there. The cells of the data area are not
  touched.

At the next key it writes `40` and `60` back and restores the status
line. **That key is not posted to the controller**: poll byte 2 stays
`00` and the keys after it arrive as usual. `20129` bit 7 is set at no
other time from power-on to that point.

This is the terminal's auto dim. Documented for the 3489 (3489 UG 5.2.7 and
3.2.2): after 5, 10 or 20 minutes without a key the data area and the
message line are blanked, the dim indicator is shown on the status line,
whose other symbols are not affected, and the screen comes back when a key
is pressed or host communication resumes. No 3477 guide is on hand.

The model blanks every row above the status line while `20129` bit 7 is
set (hypothesis: the register and bit are observed, their effect on the
tube is inferred from the 3489's documented behaviour). The rule above the
status line stays (hypothesis). Before this was modelled the data stayed
on the screen with the indicator next to it, and the key that ended the
dim state looked like a keystroke lost on the way to the host.

A queue load from the controller also ends the dim state (observed with
`--twinax-host script`: a Write Data and Load Cursor while dimmed brings
`20129` back to `40`). A real 3477 swallows the restoring key as well
[observed by the owner]: it lets the user wake the display without
affecting the running application.

### Keyboard interface (`20012-20014`)

A byte-wide shift register on the keyboard's clock and data lines, connected
to the set-3 keyboard model (`src/input/set3_keyboard.*`, `docs/keyboard.md`).

| Address | Dir | Function |
| --- | --- | --- |
| `20012` | W | Byte to send |
| `20012` | R | Last byte received |
| `20013` | W | Line control. `03` line held (idle, the keyboard cannot send); `02` line released: a byte written to `20012` is sent and the keyboard may send; `01`/`03` toggling clocks the shift register by hand (wrap test). |
| `20013` | R | Status: bit 0 = received odd-parity bit, bit 1 = busy sending, bit 2 = byte received |
| `20014` | W | Clear the receive status and the keyboard interrupt |

The keyboard interrupt (vector `0Eh`, enabled by `20007` bit 0) is raised
when a byte has been received **and when a byte has been sent** to the
keyboard (observed: the firmware waits for one interrupt per byte it sends,
discards it, and only then expects the keyboard's `FA`). The keyboard cannot
send while either is pending. Each byte takes about 1 ms on the line
(11 bits at the keyboard's 10-16.7 kHz clock).

Observed: the parity bit in `20013` must be the odd-parity bit of the data
byte (set when the byte has an even number of ones), or the firmware asks
for a resend. Hypothesis: bit meanings of `20013` written values, chosen to
match a clock/data line (`02` starts a transmission on the 1->0 edge of bit
0, and receiving is possible only in the released state).

**Wrap test (observed protocol, hypothesis implementation).** With the line
held (`01`), the self-test writes a byte to `20012` and toggles `20013`
between `01` and `03` eleven times (start, 8 data bits, parity, stop). The
byte must then appear in `20012` with the right parity in `20013` bit 0 and
raise the keyboard interrupt. The emulator loops the transmit register into
the receive side on the eleventh 0->1 edge of bit 1.

Keyboard protocol seen on the line (observed): reset `FF` answered by `FA`,
`AA` and the two ID bytes; each ID byte must have bits 7-6 = `10` or `01`
(the emulated 122-key keyboard reports `BF` + the layout byte). After the
reset the firmware configures key modes with the standard set-3 commands:
`F9` (all keys make-only), `FB` + a list of keys (typematic), `F3` + rate,
`FC` + a list (make/break), `F4` (enable), expecting `FA` after every byte.

### Printer port (`20030-20031`)

The parallel printer port. Implemented in `src/hw/system_gate_array.*`;
what is plugged into it is a `ParallelDevice` (`src/machine/peripherals.hpp`,
em34xx's printer with `--printer-pages DIR`, docs/printing.md).

- **Setup.** Customization offers Terminal Mode One-Display, Two-Display
  and Display-Printer. Display-Printer adds Printer Address (0-6),
  Printer character set (PC, Type A, Multilingual1-4) and Printer
  Emulation (5256, 4214, 5219; default 4214) (observed). The printer
  station then answers the controller with the ID of the chosen emulation
  (`2C`, 4214-2, by default) (observed).
- **Output.** For each byte the firmware writes the data to `20030`, then
  `02` and `03` to `20031`: a low pulse on bit 0, nSTROBE (observed). A
  reset writes `01` and then `03`: bit 1 is nINIT (observed). The emulated
  port hands the data byte to the printer when bit 0 falls.
- **Status.** The firmware reads `20031` until two reads agree and
  dispatches on the low four bits (observed). It handles `3` as ready, `0`
  and `F` alike (no printer), and three other groups as distinct
  conditions. That fits bit 0 nERROR, bit 1 SELECT, bit 2 BUSY and bit 3
  PE, the Centronics status lines [hypothesis, strong]. No interrupt
  serves the port: the firmware polls it, and vectors `0Bh` and `0Dh` stay
  on the default handler (observed).
- **What it sends** (Display-Printer, 4214, Multilingual1; observed with
  the local controller and a ready capture printer): on line, an
  initialisation string of 36 bytes in the IBM Proprinter command set
  (`ESC [ T` selecting code page 850, `ESC A` / `ESC 2` line spacing,
  `ESC [ @`, `ESC W`, `DC2`, `SI`, `ESC I`, `ESC C`, `ESC 6`; reading of
  the documented Proprinter commands). An SCS job of EBCDIC text, New
  Line (`15`) and Form Feed (`0C`) then arrives as ASCII text with CR LF
  per line and CR FF at the end (observed). The printer is therefore
  driven as an IBM Proprinter-compatible printer, not a PCL one. The
  virtual printer (`src/pcl`) takes Proprinter commands besides PCL; its
  reading of this string is in [pcl.md](pcl.md), "The 3477's
  initialisation".

- **Printer conditions** (Display-Printer, 5219, local controller, the
  monitor's `printer` command; observed 2026-12-09). The printer station's
  poll byte 2 shows end of forms (`02`) when the port reports paper end
  (PE with BUSY and nERROR): `12` idle, `22` and then `02` in the middle of
  a job. Off line (SELECT low, BUSY, nERROR) and error (BUSY, nERROR,
  SELECT high) set no bit: the firmware sends nothing and the station
  shows `00` while a job waits. Back to ready, the job goes on from where
  it stopped with nothing lost (8000 lines with a paper-out in the middle,
  every line once). The screen shows no printer indicator. Shift+Print on
  the keyboard does not raise Cancel (`08`) on the printer station.
- **Offline Setup** marks with `*` the address the other station holds:
  with the display at 0, the printer's 0 shows as `*` (observed).

Not yet known: the other printer character sets and emulations, graphics
and transparent data, and how quickly a real port takes bytes.

### Two-wire bus and the EEPROM

The display controller register `2012F` bit-bangs an I2C bus (observed:
bit 0 = SDA, bit 1 = SCL, written 1 pulls the line low, read 1 = line is
low; the master honours clock stretching). Devices:

| Address | Device | Status |
| --- | --- | --- |
| `A0/A1` | Serial EEPROM (random reads, byte writes) | Observed protocol. Modelled as a 24C02 (256 bytes, 8-byte pages); size is a hypothesis. |
| `8C` | Write-only device, probably the monitor's deflection/geometry controller | Hypothesis. Acknowledges and logs (`i2c` category, debug). |

The EEPROM does **not** hold the setup configuration (observed): the only
code that reads or writes it handles monitor alignment values (registers
`01`-`1B` and `29`-`2B`, the latter also sent to `8C`), and it runs only in
a service mode (a firmware state flag equal to 2), never on a normal boot or
when Offline Setup saves. A normal boot therefore performs no EEPROM
transaction at all.

Bit 0 of `2012F` doubles as a static output: the firmware leaves it at 1
(SDA pulled low) after POST on display types 3 and 4 and during the display
test (rest values `19`/`01`), so the bus sees a START with SCL high and no
traffic until the next transaction begins by releasing both lines, which is
a STOP (observed). The bus model treats this like a real EEPROM: the device
waits for an address and is reset by the STOP.

Persistence: `--eeprom FILE` (or `[emulator] eeprom = "FILE"`) selects an
image file. An existing file is loaded and must be exactly 256 bytes; a
missing file starts blank and is created on the first write. Every write
transaction is saved when it ends (STOP), and pending changes are saved on
exit. Without an image the EEPROM is **ephemeral**: blank at start,
discarded at exit. The monitor shows its state in `info` and offers
`eeprom`, `eeprom dump`, `eeprom save [FILE]` and `eeprom set ADDR BYTE`
(hexadecimal; edits one byte as a programmer would).

### Battery-backed RAM (setup configuration)

The setup configuration lives in RAM at `01A0` (observed): Offline Setup
writes it there, POST test 7 validates it in place (byte pairs and two
blocks that sum to `EA`; a blank or invalid block sends the firmware to
Offline Setup), and nothing copies it to or from another device. The POST
RAM tests skip `01A0-0A9F` (the other ranges are tested destructively), and
the same range holds a power-on counter and an hour meter that is
incremented once an hour (observed). This RAM must therefore keep its
contents with the power off: **battery-backed static RAM** (hypothesis,
strong). Whether the battery backs only part of the 128 KiB is unknown; the
emulator keeps all of it, which the firmware cannot tell apart because it
reinitialises everything else.

`--nvram FILE` (or `[emulator] nvram = "FILE"`) selects the image
(131072 bytes): it is loaded at power-on and written at exit (power-off).
Without it the RAM starts cleared, as with a flat battery, and every boot
enters Offline Setup. With it, a configuration saved in Offline Setup
(F3) survives a restart and the next boot goes straight to the on-line
screen (observed). `dev nvram` shows the state.

## Twinax engine (`20000-20009`, `20015`, `20020-2002B`)

Implemented in `src/hw/twinax_engine.*` as a generic engine
with N station channels (two on the 3477). All entries are **hypotheses**
built from the firmware's register traffic and the 5250 station protocol
(documented: IBM 5250 Product Attachment Information), unless marked
observed. With this model the POST communications test (`COM`) passes
(observed).

### RAM structures (the engine is a bus master)

The engine's tables live in ordinary RAM, which the firmware fills and the
POST RAM test covers (observed). Buffer addresses are 16-bit linear
addresses (first 64 KiB).

| RAM | Contents |
| --- | --- |
| `0060-007F` | Command-class table, indexed by `command & 1F`: `00` queue, `40` write activate, `80` poll, `C0` read activate. The normal setting gives Read Activate (`00`) `C0`, Activate Write (`01`) `40` and Poll (`10`) `80` (documented command codes); the self-test assigns other codes on purpose (observed). |
| `0080-00FF` | Channel 0 programs, 32 bytes each, one per class (`class >> 6`) |
| `0100-017F` | Channel 1 programs |
| `0180-018F` | Channel 0 descriptor |
| `0190-019F` | Channel 1 descriptor |

Descriptor fields: `+0/+1` activate buffer address, `+2/+3` activate count,
`+4` activate mode (0 = not armed), `+5` free bytes in the command queue,
`+6/+7` queue write address, `+8` station address and fill, `+9` mode,
`+A` function control (bit 2 or 3 set = two-frame poll response), `+B`
polled flag (the poll program clears it), `+C` poll status (exception code
in bits 3-1, `0E` = power-on), `+D` poll byte 2 (keyboard scan code),
`+E` latched activate mode, `+F` zero source.

### Programs

For each message addressed to an enabled channel the engine runs the
channel's program for the command's class, one byte per step, with one
accumulator and a 16-byte register file shared by all channels:

| Opcode | Action |
| --- | --- |
| `2r` | register `r` := accumulator |
| `3n` | descriptor byte `n` := accumulator |
| `4r` | accumulator := register `r` |
| `5n` | accumulator := descriptor byte `n` |
| `8x`/`9x` flags | `08`: if the accumulator is 0, raise invalid activate (`20`) and stop; `02`: queue mode (store the command frame too, raise `02` when done); `10`: raise activate done (`04`); `04`: end |
| `A1` | transmit `r2/r3` bytes from RAM at `r0/r1` as the response (last frame address 7) |
| `A2` | store the message's data frames at `r0/r1`, at most `r2/r3` bytes (more raise overrun `10`); `r0-r3` are updated; at the end of the message raise end of message (`08`), in queue mode and for Activate Write data alike |
| `C0` | start the response; for the poll class it is the status response |

Any data transfer sets the channel's busy latch.

### Registers

| Address | Function |
| --- | --- |
| `20000/1` W | Bit 7: drop busy. Bit 4: a new poll byte 2 was posted (the next poll with ACK flips the response level). |
| `20000/1` R | Bit 7: busy latch. Bit 3: program running (never seen set here). |
| `20008` | Station addresses: channel 0 bits 2-0, channel 1 bits 5-3. |
| `20009` | Bit 1/2: channel 0/1 enable. Bit 7: engine run (0 = held; held, nothing is taken from the line). Bits 3-6 are written per channel but have no modelled effect. |
| `20015` | Bit 6: loop-back (line disconnected). Bits 3/2: transmit path; while loop-back is on, every write with bit 3 or 2 set sends the frame generator's message. Bit 4: send it with a parity error. Bit 7 (or `20025` bit 5): the message comes from the transmit DMA. |
| `20020/1` | Transmit DMA address, `20022/3` count. |
| `20024` | Frame generator: bits 2-0 = address of the first frame. |
| `20025` | Bit 5: DMA message. Bit 2 or 3: two frames (else one). |
| `20026` | First frame data (command). `20027`: second frame data (address 7). `20028`: written with the same value as `20027`; no modelled effect. |
| `2002B` R | Loop-back receive latch: data of the last frame on the looped line (the station's response, or the last transmitted byte when nothing answers). |

### Channel events

Request bits in the gate array (`20002` for channel 0, `20003` for
channel 1; see [Interrupts](#interrupts)): `01` poll response sent (vector
`07h`/`08h`), `02` command queued, `04` activate done, `08` end of a received
message (a queue load or Activate Write data), `10` overrun, `20` invalid activate, `40` line parity error (vectors
`09h`/`0Ah`).

After an Activate Write the firmware's status handler takes `04` first
(it records the new address counter and asks for a redraw) and only then
`08`; the `08` path resets the command queue and writes `80` to the
channel control register, which drops busy (observed in a trace of the
firmware). Without `08` the terminal stays busy after every Activate Write.
That the receiver raises `08` for Activate Write data as for a queued
message is a hypothesis that this behaviour supports.

A queue load raises `02` and `08` together. What the firmware does with
them (observed in traces and in the code of the 3487 image's display
channel handler; the 3477 image shows the same fault and the same cure):

- The handler serves one condition per interrupt, `04` before `40` before
  `02` before the rest, so `02` is served first: it executes the queued
  commands, taking each byte as the receiver's pointer passes it.
- When it wants another byte and none has come, it waits in a loop that
  watches the request bits; `08` is what ends that wait, and has the queue
  reset. Set Mode at power-on (`13 00`, no End of Queue) depends on it:
  without `08` after a queue load the terminal stays busy for good.
- The queue reset acknowledges `02`, sets the receiver up again, looks at
  the request bits once more and only then writes `80` to drop busy. An
  `08` it finds there goes to the error path, which clears the "armed for
  Activate Write" state that Write Data (`1E`) has just set.
- With that state cleared, the `04` of the Activate Write takes the short
  exit: the data is in the buffer, but no redraw is asked for. It shows
  only when a later Write Data and Load Cursor redraws the screen.

So after Write Data the `08` of the queue load must be gone by the time
the queue is reset. The model drops `08` when `02` is acknowledged, on
each channel's request register (`20002`, `20003` and the 3486 family's
`2000D`); this is the one exception to "write 1 to clear" there
[hypothesis; the real adapter may equally not raise it once the queue has
been reset]. Before this, a repaint made only of Activate Writes left the
screen stale (seen with a TN5250 host: a panel sent as full-width rows
after one that had left nulls on the screen).

### Poll response

Status byte: bit 7 busy, bit 6 line parity error, bit 5 toggles on every
response in loop-back (the self-test checks this) and stays clear on the
line [hypothesis; docs/twinax-link.md, "What the real controller needed
from the model"], bits 4-1 from descriptor `+C`, bit 0
response level. Busy = the busy latch or any unacknowledged request bit of
the channel (this makes the self-test's second poll read busy, observed
requirement). A poll with bit 6 (`40`) resets the line parity error first.
After a parity error the channel ignores everything but polls. With `+A`
bits 2-3 clear the response is one frame with address 7 (power-on, before
Set Mode, documented); otherwise two frames: status with the station
address, then byte 2 (register 7 for channel 0, 8 for channel 1) with
address 7.

A new response level, and the byte 2 that comes with it, goes out on a poll
with ACK (bit 5) only. A poll without ACK gets the former response again, the
old level with the old byte 2, and does not raise the event that tells the
firmware its byte was taken; busy and the error bits stay current
[documented: PAI 2.4.3.1.6; the missing event is a hypothesis]. IBM's 5362
controller code looks at the level on its polls with ACK. When every poll
could flip it, two flips between those looked to it like none, and after 13
such polls without a change it dropped the station [observed]. Loop-back
flips the level on any poll. The rule holds for a printer session's level
too; its byte 2 is always current.

Byte 2, once the firmware posts it (control bit 4), goes out until the
controller acknowledges a response that carried it: ACK (bit 5) in a poll
confirms the station's previous poll response, so the poll that first
carries a byte cannot take it [hypothesis]. A response the controller threw
away (line parity error, exception) or never received gets no ACK, and the
byte goes out again at the same level. A response answered busy carries it
like any other. Once acknowledged, the response carries 00 at the same level
while the register still holds that byte [hypothesis]. The firmware clears
the byte itself, but only some 100 ms after the acknowledging poll
[observed, 3487 firmware], and IBM's 2661 controller code takes every
non-zero byte 2 it is handed as a keystroke: polling faster than that, it
took one key dozens of times [observed]. A byte the firmware writes without
posting it reads as the register holds it, whatever was posted before, once
the posted byte has gone out. A write between a post and the poll that first
sends it is taken as the posted byte: the poll program loads the register
only when that poll arrives. Loop-back reads the register as it is, and so
does a printer session. Both firmwares post the printer status (`10`,
print complete) about every other poll while it holds: the 3487 on its
third channel, the 3477 on its second in Display-Printer mode. Under the
ACK rule the controller read `10` and `00` ("printing") by turns [observed,
`--twinax-host wsc`, Display-Printer mode, both terminals]. The engine tells
a printer session by register 5 as the poll program loads it from
descriptor +A: bit 0 is set for the printer (`0B` on the 3477's second
channel, `43` on the 3487's third) and clear for every display session seen
(`02` and `06` on the first channel, `0A` for the 3477's second display in
Two-Display mode) [observed; that bit 0 means "printer" is a hypothesis].

Busy after a transfer: received data (a queued command or an Activate Write)
leaves the station busy until the firmware writes control bit 7. Data sent
for an Activate Read does not: the firmware writes nothing to the channel
control register between sending the data and the next command it receives
[observed, 3477 and 3487 firmware: traced under `--twinax-host wsc` through
identification, five reads each]. A controller that waits for not-busy before
its next command (the 2661's code) otherwise waits out its limit after every
read [observed, 3487 behind the 2661].

### Line timing

The line runs at 1 Mbit/s: a message takes about 8 + 16 x frames bit times,
the station answers 45 bit times after the end of the command (documented:
45 +- 15 us), all counted in CPU clocks from the model's clock. The engine
follows the `TwinaxHost` contract: it takes a message only when the line is
idle and the engine runs, and reports either the response or
`no_response()`. Loop-back messages are processed at once.

### Bring-up transcripts

Observed with the display test skipped by hand (see [Boot
progress](#boot-progress-with-real-devices-no-forced-results)) and a saved
setup configuration (`--nvram`), so that the firmware reaches the on-line
screen. It then runs the engine (`20009` = `83`: run, channel 0 enabled)
with station address 0 (`20008` = `00`) and enables the channel 0
interrupts (`20004` = `807F`).

With `--twinax-host script`, frames typed at the monitor:

```
twinax send 10/0        -> 0e/7         power-on exception, one frame
twinax send 10/0        -> 2e/7         same, response bit 5 toggled
twinax send 13/0 00/7   (no response)   Set Mode
twinax send 10/0        -> 01/0 00/7    two frames from now on
twinax send 30/0        -> 20/0 00/7    poll with acknowledge
```

With `--twinax-host wsc` (the workstation controller, see
docs/twinax-bridge.md), the whole discovery:

```
30/0 -> 0e/7                       poll: power-on
13/0 00/7 -> (none)                Set Mode
30/0 -> ae/7, 8e/7, ... 80/7       busy while the firmware handles Set Mode
30/0 -> a0/0 00/7                  two-frame responses
0c/0, 00/0 -> c2/7                 Read Device ID: display
8c/0, 00/0 -> 24/7                 model ID: monochrome
2c/0, 00/0 -> 02/7                 keyboard ID: 122-key typewriter
88/0, 00/0 -> 24 ff ff 00 ...      extended ID (16 bytes)
0b/0 80/7, 00/0 -> f3 f4 f7 f7 c6 c5 f0 ...   Read Info: "3477FE0", 64 bytes
05/0 40/0 02/0 62/7                Write Control Data, end of queue
15/0 ... 12/0 51/0 02/0 17/0 ... 62/7   clear, indicators, cursor
30/0 -> 01/0 00/7, 21/0 00/7, ...  on line, polled every 25 ms
```

The terminal then shows a blank screen with the cursor at the top left and
the System Available symbol at the left of the status line. Keys reach the
controller as scan codes in the second poll byte, one per poll, with the
response level toggling (observed: host keys `a b c` on the 122-key
keyboard arrive as `11`, `05`, `03`, the PAI fig. 105 codes; see
docs/keyboard.md), and the controller echoes them on the local screen.

## Boot progress with real devices (no forced results)

Observed with `--display green` and no Twinax device:

1. Reset, register-only RAM test, ROM checksums, strap decoding.
2. POST tests: RAM passes and the communications loop-back test (`COM`)
   passes with the Twinax engine model (observed). The display test
   (`VDO`) passes with the **temporary** signature shim (see [Display
   test](#display-test-and-the-sense-lines-2012f-bits-7-4)); without it
   (`--no-vdo-shim`) POST stops there with the alarm tone on (`20010` =
   `9B`) and the CPU halted.

Later stages (observed with the shim; before it, by letting the failed
display test continue from the monitor):

- the keyboard wrap (`KWP`) and keyboard (`KBD`) tests pass;
- the main firmware installs its handlers for vectors `06h`, `07h`, `09h`,
  `0Ch` and `0Eh`, runs the 50 Hz timer, completes the keyboard reset, ID and
  key-mode handshake, and then sends `EE` (echo) to the keyboard
  periodically as a presence check;
- with a blank (or invalid) setup block in RAM it shows the **Offline
  Setup** menu ("Customize workstation", "Update serial number", "Test
  workstation"), as a new unit would. Choosing a display address in
  "Customize workstation" and leaving with F3 writes a valid block; with
  `--nvram FILE` it survives a restart and the next boot skips setup;
- near the end of POST it shows the IBM logo ("3477 Control Program",
  "Copyright IBM Corp. 1989"); with a valid configuration it then shows
  the on-line screen, arms the Twinax engine for its
  station address and answers the controller: with `--twinax-host wsc` the
  station is discovered, identified and polled (see the transcripts
  above).

## Board

From the annotated board drawing in MAME's `ibm3477` skeleton driver
(documented; BSD-3-Clause, hardware notes only):

| Part | Role |
| --- | --- |
| AMD N8088-2 | CPU (genuine 8088, 8 MHz grade; the 3486 uses an NEC V20) |
| 59.8185 MHz crystal | Master clock |
| IBM 38F5768 / Toshiba TC110G17AF | Gate array |
| IBM 38F5769 / Toshiba TC110G26AF | Gate array; same Toshiba master slice as IBM's 1988 Enhanced 5250 adapter (TC110G26AF), differently programmed |
| 2x Sony CXK58257M-10LL | 32K x 8 SRAM |
| 2x EPROM | System ROMs (95F4171, 95F4172) |
| SN75112, SN751xx | Twinax line drivers/receivers |
| 10124 | TTL-to-ECL translator |
| SN74LS74 | Glue logic |

Derived timing (hypothesis): CPU = 59.8185 / 8 = 7.48 MHz. If the dot clock
is the crystal and an 80-column cell is 16 dots, CRT register 00 = 67h
(104 character times) gives 1664 dots per line = 35.95 kHz, with 1280 of
1664 dots active (77%), matching the estimate from the display-test work.



- **Observed (owner, 2026-11-20):** the link-side gate array is a Toshiba
  TC-family part, with SRAMs and line drivers similar to those on IBM's ISA
  5250 emulation adapters (whose Enhanced adapter uses a Toshiba TC110G26AF
  gate array with a byte-wide SRAM and a 16-pin line-interface part). This
  supports the hypothesis that the terminal's Twinax engine is the same
  engine design wired directly onto the CPU bus.

## Next steps

1. The video signature behind `2012F` bits 7-4 (display test), to replace
   the temporary shim. Needs hardware: single-dot signatures from a real unit (see [Display
   test](#display-test-and-the-sense-lines-2012f-bits-7-4)), or the gate
   array's documentation.
2. Twinax engine: Activate Read/Write edge cases not yet seen from the
   firmware (a zero count, a transfer cut short by a parity error).
3. Confirm the strap/display-type mapping and the CPU type and clock on a
   board.


### Clipboard pacing comparison (2026-12-08)

Observed on Intel macOS, Cocoa, 3477-FC original firmware, US 122-key
keyboard (BF BF, controller ID 02), single TN5250 connection to OS/400 V3R2.
An experimental build (not in this repository) compared keyboard idle alone, acceptance
feedback with normal polling, and acceptance feedback with accelerated
idle polling. The test string was 77 characters: uppercase alphabet,
space, digits 0 through 9, space, lowercase alphabet, space, AAAABBBBCCCC.
Each mode used repeated pastes into the Command Entry field without Enter.

| Mode | Completed uninterrupted requests | Median wall-clock time | Observation |
| --- | ---: | ---: | --- |
| Keyboard idle only, normal polls | 10 | 364 ms | Repeated missing uppercase characters, despite completed status |
| Acceptance and modifier drain, normal polls | 16 | 542 ms | No visible discrepancies; earlier overlapping requests excluded |
| Acceptance and modifier drain, 2 ms idle polls | 18 | 448 ms | Completed; field wrapped and overwrote its start |

These are start-to-completion log timings, not a byte-for-byte capture
of the entire host field. The normal-poll screen was visually consistent
with the expected text. The accelerated-poll screenshot cannot establish
integrity of overwritten cells. The idle-only failure is directly visible:
for example, the initial ABCDEFGHIJKLMNOPQRSTUVWXYZ became
ABKLMNOPQRSTUVWXYZ. Keyboard-interface idle is therefore insufficient on
its own: firmware can still have work pending after consuming keyboard
bytes. This experiment does not establish precisely which firmware or
controller stage lost the characters.

Decision: retain one outstanding stroke and the existing TN5250
controller's character-acceptance feedback, but remove the paste-specific
poll acceleration entirely. The normal 25 ms idle timing and immediate
repoll after a key are unchanged. Accelerating polling saved about 94 ms
per test string, not enough to justify the extra timing hooks. The
feedback is an emulator convenience (not a real hardware signal); it
observes the existing controller's input processing, not direct writes to
terminal memory or bypasses of keyboard firmware. No key content was
logged by the paste-specific timing instrumentation. Punctuation correctness
is a separate investigation; these results concern letters, digits and spaces.

### Clipboard punctuation capture (2026-12-08)

Observed with the same 3477-FC US 122-key setup using a diagnostic build (not in
this repository). The 64-character string alternated a letter marker and
each of the 32 ASCII punctuation characters. Events 33 through 96 were
all accepted, and paste completed. Interpreted as CCSID 37, 63 of 64
characters matched the requested input, including 31 of 32 punctuation
characters. The only mismatching controller value was caret: Shift+6,
wire 36h, produced 5Fh (logical not), rather than B0h (caret).

| Requested | Wire code | Shift | Controller byte (CCSID 37) |
| --- | --- | --- | --- |
| exclamation | 31 | yes | 5A |
| left bracket | 2B | no | BA |
| right bracket | 2C | no | BB |
| caret | 36 | yes | 5F (logical not) |
| vertical bar | 1C | yes | 4F |

The earlier screen-copy result returned vertical bar, cent, exclamation,
left bracket, and right bracket respectively for these five inputs. The
controller capture therefore does not support remapping the four correct
ASCII strokes to other key positions. Screen-copy decoding of the actual
firmware display cells needs separate investigation. The observed
substitutions are all explained by CCSID 500 when the intended character
at wire 36h is understood to be logical NOT rather than caret. Do not
assume a universal code page without verifying the display representation
on each supported ROM.
### Logical NOT versus caret

The owner recalled that IBM mainframe keyboards use a logical NOT legend
where a PC keyboard has caret. This is consistent with IBM's support note
[NetView: How to Code or Type the Not Sign](https://www.ibm.com/support/pages/netview-how-code-or-type-not-sign-%C2%AC-netview-automation-table),
which describes NOT entry using a 3270/5250 keyboard layout, and with
[Century Software's 3270 keyboard layout documentation](https://www.censoft.com/help/windows/3270-keyboard-layouts.php),
which explicitly describes Shift+6 as NOT. These references corroborate
IBM keyboard conventions, not the exact legends of every 5250 variant.

Observed on the emulated 3477-FC with US 122-key ID BF BF: Shift+6
produces wire code 36h with shift active; the controller maps it to
CCSID 37 5Fh (U+00AC, NOT). The caret (U+005E) is a distinct character
at B0h. The current controller tables for both keyboard types use 5Fh
for Shift+6; live Enhanced-keyboard validation is still outstanding.
This is a keyboard-layout limitation for clipboard input, not evidence
of a defect in the IBM firmware. Preserve ordinary key behavior and
reject any paste containing caret before issuing a stroke, until a valid
caret entry path is established. Direct Unicode NOT paste is a possible
follow-up; it must remain distinct from caret. Do not infer a cent-sign
stroke from the earlier screen-copy discrepancy.

The automated wire regression uses the existing firmware stand-in,
not execution of the original ROM.

### Comparing the 3487-HC display (2026-12-08)

The same 64-character diagnostic on the 3487-HC produced identical
controller scan codes, positions, Shift states and EBCDIC bytes. All 64
were accepted. Paste completed in 867 ms (3477-FC: 580 ms). The copied
3487-HC command field instead contained the intended characters, with
logical NOT in place of caret. The 3487 therefore needs no change to its
existing CCSID 37 copy decoder for the tested characters.

The 3477-FC's five divergent copied characters imply the following raw
cell bytes (inferred from the old CCSID 37 clipboard decoder):

| Controller byte | Inferred display byte | Old CCSID 37 copy | CCSID 500 copy |
| --- | --- | --- | --- |
| 5A | 4F | vertical bar | exclamation |
| BA | 4A | cent | left bracket |
| BB | 5A | exclamation | right bracket |
| 5F | BA | left bracket | logical NOT |
| 4F | BB | right bracket | vertical bar |

All five agree with CCSID 500. Carry the display-layout CCSID in the
screen snapshot and use it in clipboard decoding. The colour 3477
layout selects 500; the 3486/3487 layout and untested monochrome 3477
retain 37. This is a working model of the tested primary font, not yet
an exhaustive mapping of every glyph or national font. No rendering,
controller translation or terminal key behavior changes. Verify other
variants before extending the assumption. Hidden cells and alternate
fonts remain masked.

### Review-fix validation (2026-12-08)

Intel macOS native release build at 03d96e5 passed all nine non-slow
CTest suites, including the wire-code and display-copy regressions.
Live Cocoa tests on OS/400 V3R2 using the original firmware and US
122-key layout: both 3477-FC and 3487-HC passed an exact copied-text
comparison of the 62-character punctuation test (31 supported ASCII
punctuation characters with letter markers; caret omitted). The
3477-FC displayed the reviewer's `if [ x != y ]` correctly. Pasting
`ABC^DEF` was refused with a validation dialog and left the existing
command field unchanged. These tests validate the tested clipboard
round trip; they do not establish every national font or keyboard ID.
The monochrome 3477, Enhanced keyboard and final Win32 runtime
behavior remain unverified. No diagnostic experiment code is included
in the review-fix branch.
