# The Twinax line over TCP (TWX1)

The `twx1` attachment puts the emulated terminal on a controller that runs
somewhere else, at the level of the cable: whole messages of 5250
workstation frames go out and the station's answer comes back. Nothing of
the 5250 data stream is interpreted on the way. The other end can be a
workstation controller simulated in another program, so that a real
controller's code can drive the terminal's real firmware, or a gateway to a
real cable (below).

Selecting it:

- in a profile, **Protocol: TWX1**, with the controller's host
  and port (5251 unless given, the port in Solstice's documentation); TWX1 carries the whole cable, so the terminal's other sessions
  go over that connection and are not set up in the profile
  (docs/architecture.md, "Attachments");
- on the command line, `--attachment twx1 --twinax-remote HOST:PORT`
  (`[IPV6]:PORT` for an IPv6 address);
- in a configuration file, `attachment = "twx1"` and `remote = "HOST:PORT"`
  in `[twinax]`.

Status: `src/host/remote/` (the terminal's end) and
`src/host/twinax/twx1.hpp` (the records, without sockets). Tested against a
stand-in controller in the tests and against the 2661 workstation controller card in the Local Testing Harness, running IBM's
controller code (see "With a real controller's code" below). Solstice
speaks TWX1 since v0.6.1 (24 December 2026): `link = "twinax"` on a
`[twinax_station]` [doc].

## Protocol

The controller listens; the terminal connects and reconnects once a second
while the controller is away. Each side first sends the five bytes
`TWX1\n`. After that the two alternate strictly:

| direction | record |
| --- | --- |
| controller -> terminal | `M`, frame count (2 bytes, big-endian, 1..8192), then per frame the station address (0..7) and the data byte |
| terminal -> controller | `R`, frame count (2 bytes, big-endian), then per frame the address and the data byte |

- A message is everything the controller sends in one transmission: the
  first frame carries the station's address, the last one address 7 when the
  message has more than one frame.
- Every `M` gets exactly one `R`. An `R` with no frames means that no
  station answered within the turnaround time, or that the message takes no
  answer (an Activate Write's data, a queued command). A message the
  terminal was reset or switched off in the middle of gets an empty `R` too.
- The terminal answers when its own emulated line has carried the message
  and the response, so the controller must wait for the `R`; the wait is
  short in real time but not zero.
- One connection carries a cable's messages. The terminal answers on the
  station addresses its setup gives it and stays silent on the others.

Timing is the terminal's: the controller does not learn how long a message
took on the emulated line.

The terminal's end does all its network work on a thread of its own: name
lookup, connecting (and retrying once a second while the controller is
away) and sending. The emulation thread takes whole messages from a queue
and leaves its answers in another, so a controller that is down, slow or
unreachable never holds up the terminal. The one wait it keeps is a
wait on that queue: for the controller's next message, up to 3 ms after a
command, and up to 20 ms after an Activate Write and the first poll that
follows it
(below, "Busy seen by the next poll" and the item after it).

## The other end: a simulator or a gateway

TWX1 does not say what plays the controller. Besides a controller simulated
in another program, the other end can be a **gateway**: a program on a
machine with a Twinax adapter that listens for TWX1 and puts the emulated
terminal on a real cable, to a real system's workstation controller. The
IBM PCI Twinax adapters are candidates (the installers of Personal
Communications 6.x carry a Windows driver for them). em34xx needs no change
for that: to the terminal a gateway is a controller like any other. The
gateway itself is not part of em34xx yet.

What a gateway does:

- listens on a TCP port; the terminal connects (Protocol TWX1 in a profile,
  or `--attachment twx1 --twinax-remote gateway:PORT`) and reconnects when
  the gateway restarts;
- sends each message the real controller puts on the cable as an `M`, and
  puts the frames of the terminal's `R` back on the cable;
- takes the records from `src/host/twinax/twx1.hpp`: `twx1::encode('M',
  ...)` writes a message and a `twx1::Reader('R')` reads the answers. That
  file and `machine/twinax_port.hpp` (the frame) are all it needs of
  em34xx; neither uses sockets, threads or the emulator.

What it has to deal with [hypothesis: no adapter has been tried]:

- **Turnaround.** On the cable a station answers within the line's
  response time. An `R` comes a network round trip later, plus the time the
  terminal's emulated line takes. How the adapter and its driver handle the
  response window decides how the gateway meets it: an adapter that answers
  polls itself from status the driver keeps up to date needs only the
  messages that carry data, one that waits for the driver needs the round
  trip to be short (the same machine, or a LAN). TWX1 leaves this to the
  gateway.
- **The adapter's end of the cable.** An adapter that makes a PC a
  workstation sits at the station's end of the cable, where the terminal's
  answers must go out: the gateway answers for the emulated terminal at the
  addresses the terminal answers on, and leaves the other addresses alone.
- **Several terminals on one cable.** A connection carries every address's
  messages, and the terminal answers only on its own. A gateway that puts
  several emulated terminals on one cable sends each message to every
  connection and puts back the answer that has frames; at most one station
  answers an address.

## With a real controller's code

Observed with the emulated 3487 linked to the 2661 card in the Local Testing Harness, which runs
IBM's own controller code (station address 0):

- The controller finds the station (power-on status), sends Set Mode and
  identifies it: device ID `C2`, model `24`, and the terminal's own
  "3487HA0". It then loads about 12 KiB into the terminal in 1 KiB Activate
  Writes (the data contains printer escape sequences: a printer definition
  table), identifies the station again, and paints the sign-on display as
  two Activate Writes of 1024 and 976 bytes with the cursor at row 6,
  column 53.
- The sign-on display appears on the terminal, with the cursor in the User
  field.
- The 12 KiB the controller loads first is a firmware patch block: it
  starts with a name ("Justification pbm fix") and holds 8086 code and jump
  tables, goes to the terminal's patch area at `469E0` and satisfies the
  firmware's check there (word sum `619A`). The terminal then restarts by
  itself (it answers with power-on status) and the controller identifies it
  a second time. No service-table entry points into RAM afterwards, so
  whether and how this patch takes effect on this firmware level is not
  known.
- A terminal that runs unthrottled gets through many minutes of its own time
  before the controller first writes to it, and its auto-dim blanks the
  picture; a key (not a
  shift key) brings it back. This looked like a failed screen write until
  the session was replayed.

## Capturing and replaying a session

`EM34XX_TWX_CAPTURE=FILE` makes the remote host write every exchange that is
not an idle poll, one line each: `M` and the frames sent (`address:data`,
hexadecimal), `R` and the frames answered. The file is appended to, and each
connection the terminal makes starts with a line `# TWX1 HOST:PORT`, so a
reconnect (a profile connected again) adds to it rather than overwriting
it. A stand-in controller can replay
such a file to the terminal without the real controller (polling by itself
and waiting out "busy" after each command). Captures contain what the real
controller sent, IBM's patch block included: they are research inputs and
do not belong in the repository.

What the real controller needed from the model:

- **Poll status bit 5.** The engine alternated it on every poll response,
  which the firmware's loop-back self-test requires. The controller's code
  takes a changed status as news and identified the station over and over.
  The bit now alternates in loop-back only (hypothesis); see the 21 December
  run below for what the 2661 does when it alternates on the line.
- **Busy seen by the next poll.** The controller polls right after a
  command and expects "busy" until the terminal is done. Between two TCP
  messages the terminal used to run on for milliseconds of its own time and
  looked idle too soon, so after answering a command or a write the remote
  host waits for the controller's next message, up to 3 ms after a command
  and 20 ms after an Activate Write; the wait ends when the message is there.
  It was 3 ms for both at first. With IBM's 5362 code in
  SIM/36 on a loaded PC the poll after an Activate Write came 4.5 to 12.5 ms
  later, found the terminal not busy, and the controller sent the write
  again, which the terminal rejects [observed]. 20 ms after every command is
  wrong: the 5362 polls some 25 ms after its first Set Mode and queue load,
  the terminal had stood still for most of that, sometimes answered with
  power-on status and busy (`8E`), and was given up for 3 s [observed].
- **A queue load right after an Activate Write.** The controller may send it
  without waiting for "not busy" (PAI 2.7), and the 5362 does, normally some
  170 us after the data. The firmware then finds it when it ends the write
  and executes it [observed]. If the controller's process is held up for a
  moment while the terminal's clock runs on, the load comes later, after the
  firmware has served "activate done" but before it drops busy. The
  firmware's queue reset then throws it away: the next Activate Write is
  rejected and its text is missing [observed, 3487 and 3477].
  So the lateness is this link's, not the controller's: on a cable the load
  comes on time. The 5362 sends exactly one poll between the write and the
  load [observed, 123 of 124 writes], so the remote host also waits, up to
  20 ms, after the first poll that follows an Activate Write, and the
  terminal's clock stands still meanwhile. With a test controller that sent
  the load up to 3 ms late, 15 of 6000 loads were lost without this wait and
  none of 6000 with it [observed].
  **Temporary**, for a load that comes later than that: with this kind of
  host the engine holds such a message back until busy is dropped and the
  queue program is back in place, 20 ms of terminal time at most
  (`TwinaxEngine::hold_late_command()`). It goes by the request bits, the
  busy latch and the channel program, not by firmware addresses.
  `EM34XX_TWX_NO_HOLD=1` switches it off. What the real line hardware does
  with a command in that window is not known.

## A 2661 that skips the patch download (21 December run)

Against the same Local Testing Harness, system disk and configuration that painted
Sign On on 8 December, a 3487 on TWX1 is identified and set up but never
gets the code-patch download or a screen. The current branch and commit
`3413e32` behave the same, byte for byte, with the 8 December NVRAM
[obs]. The 2661's side was followed from its cable frames and its traffic
with the system only, without reading its code.

The loop [obs; command names from the PAI tables in `device_commands.hpp`]:

| Controller sends | Command | Terminal |
| --- | --- | --- |
| `9C` | device 100, Read Registers (`1C`) | no answer; the next poll shows exception `08`, invalid command |
| `05 04 62` | Write Control Data, Reset Exception, End of Queue | clears the exception |

The controller then polls until busy clears (bit 5 alternates meanwhile and
is ignored), sends `9C` again, and every ~0.5 s drops and re-finds the
station (Set Mode, then `0C`, `8C`, `2C`). It never sends an Activate Read
after `9C`, and it reports nothing to the system. On 8 December it never
sent `9C` at all.

Where the runs part [obs, from the Local Testing Harness's traces of both runs]:

- 8 December: after the system's workstation-locate request the 2661 asks
  for buffers, writes ten blocks of about 1025 frames (the patch), drops
  the session until the terminal restarts unpolled (`70 -> 0F`), and only
  then completes the session request and writes the screen.
- 21 December: the 2661 completes the session request at once, with no
  download, and the loop follows.
- The only terminal-side difference before the fork is the first poll
  answers: `2E`, `0E`, then `30 -> AE` against `0E`, `0E`, `30 -> 8E`. That
  is poll status bit 5, which the model alternates only during the loop-back
  self-test. So the first poll probably caught the terminal still in its
  self-test [hyp].

The cause was poll status bit 5 [obs]. The bullet above ("alternates in
loop-back only") was fixed on the 8 December test branches, but the fix
never reached the engine: `src/hw/twinax_engine.cpp` alternated the bit
on every poll on the line. With it shown in loop-back only, the first
answers are `0E`, `0E`, `8E`, the 2661 goes straight from setup to
`09 09 01 62` / `AB 80` and sends the patch, as on 8 December. Running
the Local Testing Harness at the 8 December speed (about 17M steps a second, against about
85M on this Mac) changed nothing by itself. So the 2661's timers are not
what made it skip the download.

After the fix, at full speed and paced alike, the 2661 sends all ten patch
blocks and then only discovery polls (`70`), answered `00 00` and `01 00`
by turns; the terminal never starts over, and no screen follows (the stall
under "Still open on the cable") [obs]. The 8 December run got past it by
chance: its log shows one 3.42 s gap in the 2661's polling (before message
364) among gaps of about 1.4 s. A power cycle does the same job: the patch
sits in battery-backed RAM and takes effect at power-on. Quitting after the
download (which saves the RAM) and starting again from it, the 2661 reads
the address-5 record with byte 6 = `08`, skips the download, ends the
session request with status 01 and writes Sign On (system S1000001,
DSP02), frame for frame as on 8 December [obs, 21 December]. In the app
that is Reboot (Power Cycle) once the download is over.

The gap can also come from the controller's side. The 2661's tick in the Local Testing Harness is
counted in machine steps, so a fast host shortens its poll gaps. A
change to the Local Testing Harness under test (not merged) holds each tick to at least 50 ms
of host time for 20 s after a long write (256 frames or more) to a linked
station. With it, the terminal starts over 17.7 s after the last patch
block, and the 2661 writes Sign On frame for frame as in the power-cycle
run. The screen shows the full panel with the cursor at 6/53, and it held
for about 288,000 exchanges [obs, 21 December]. (A screenshot taken while
its BMP file was still being written shows only the bottom rows, because
BMP stores those first. That briefly looked like missing text.)

On a later version of the Local Testing Harness, without that change, the same happens. Its machine
time follows the host clock, and the card runs on a clock of its own with
a 50 ms tick. The terminal starts over by itself 15.1 s after the last
patch block, the 2661 takes the patched path (`09 09 02`), and Sign On is
drawn in full [obs, 21 December]. The polls now
come about 5 ms apart, and about one a second is answered busy. The 2661
takes such an answer and polls again; it logged nothing about them.

### Poll status bit 0 after the patch [obs, 3487 firmware 54g0010]

After the download, the terminal's answers to the `70` probes flip the
response level about every 180 ms. Reproduced without the Local Testing Harness by
replaying the controller's side of the download, then probing with `70`:

- Every flip is a post of byte 2 = `00` (control bit 4), made by the
  firmware's tick (E000:027D for station 0): when the station's 9-tick
  counter (`[00D8:1516]`) runs out, it writes the channel's control copy
  with bit 4 clear, posts `00`, and sets bit 7 of `[1515]`.
- That bit makes the station's Twinax interrupt handler (E000:0860) run
  its dispatcher on the next poll. With no command received (`[1509]` zero)
  and no other work, the dispatcher clears bit 7 and re-arms the counter
  to 9 (E000:0A02). So the post repeats until the controller sends the
  station a command; before the patch the station never entered this loop.
- The engine flips the level for every post (at the next poll with ACK, which
  a `70` probe is), as it does for the `00` that
  clears a keystroke about 100 ms after it. So bit 0 is the firmware's own
  doing under the engine's existing rule, not a stray bit like bit 5 was.
  Whether real line hardware flips the level for a post of `00` is not
  known [hyp].
- It does not decide the stall: the 2661 ignores the level of a station it
  has not found (the Local Testing Harness's board notes), and the terminal waits for a
  command while the controller waits for it to start over. On 8 December
  the 3.42 s gap ended that; a power cycle does too.

## Busy after an Activate Read

The link engine used to leave the station busy after every Activate Read
until the next command arrived. The firmware drops busy (control bit 7) once
it has taken received data, but writes nothing after a read has been sent
[observed], so busy must end with the transmission. The built-in controller
and the TN5250 bridge never wait after a read and did not show this; the
2661's code polls for not-busy before its next command and waited out its
limit after each read [observed]. The engine now sets busy only for received
data.

## Pointer events on the cable (3487 firmware, observed)

- The first button press after the screen is up sets outstanding status
  (poll status bit 4). It stays set until the controller reads the feature
  at device address 5 (`A8`, Read Data, then Activate Read).
- That read returns 16 zero bytes and switches the firmware's pointer
  reporting on; a read of device 4 (`98`) returns zeros as well.
- Once enabled, later button events arrive like key strokes, in the second
  frame of the poll response (a right press gave `68`).

With the 2661's code on the other end [observed]: at the first press
it reads `A8` and `98`, sends `05 20 92 62`, and a little later resets the
station (`13 00 62`) and identifies and paints it again. A later right press
arrives as `68` and is taken as a key the keyboard does not have: input
inhibited, the operator-error X in the status line. Ordinary keys typed after
that arrive once each. Whether a controller level that knows the pointer
answers differently has not been tried.

## A key byte goes out until it is acknowledged

The firmware posts a key (or a pointer button code) by loading the response
byte and writing control bit 4; the level flips at the next poll. It clears
the byte itself only some 100 ms after the acknowledging poll [observed]. The
2661's code takes every non-zero second byte its line device hands it as a
keystroke, and its line device (as the Local Testing Harness models it) polls much faster than
that: one key was taken some thirty times [observed]. The engine now sends
the byte only until a poll with ACK that the station answered not busy; after
that it answers 00 at the same level until the next byte is posted
[hypothesis]. Loop-back is not
affected.

## With Solstice's released code (28 December 2026)

A 3487 and a 3477 on a V3R2 system in Solstice (its `main` of 28 December, after
v0.6.1), as display 3.0.0 beside the console, all on one WSL2 machine [obs]:

- Both get Sign On in full, sign on, and take 52 of 52 characters typed
  0.12 s apart. The 3487 takes the patch download and starts over by itself.
- The controller waits for each answer, and the system waits with it. em34xx
  takes about one message per pacing slice (`kSliceInstructions`, 2000
  instructions, about 3.7 ms at 100% speed), so it answers about 270 messages
  a second. The 3487 then gets Sign On about 190 s after it connects, and
  a system started with the terminal connected had not finished its IPL
  after 10 minutes (about 3 minutes without it). Connect after the IPL.
- A trial build with slices of 250 instructions (not in `main`) answers about
  1000 a second: Sign On about 30 s after the 3487 connects, and the IPL with
  the terminal connected done in 208 s. The 3477 was run on this build only.
- The answers do not depend on it: at 400% speed the same traffic, frame for
  frame, up to Sign On takes about 16 s.
- A terminal idle for 10 minutes has dimmed its screen, and the first key only
  wakes it (docs/bringup-3477.md): not a lost key.

## Still open on the cable

- The stall after the patch download. What is established [observed]:
  - Before the download the terminal answers `AB 80` with `04 00 00 18 00 00
    00`; after it has started over, with `04 00 00 18 00 00 08`, and the
    controller then skips the download and goes on to Sign On. So the
    terminal takes the patch, and the controller counts on a fresh
    identification to see it.
  - With the last block's status read the controller's code ends the
    request (status 01, reply `91B3`), frees the session's blocks and goes
    back to discovery polls (`70`). It sends no reset.
  - The terminal stays in its session: it answers those polls with two
    frames and no exception, and the controller starts nothing.
  - The firmware starts its link over (one-frame answer, power-on exception)
    only when it has not been polled for somewhere between 2 and 4 s.
  - Paced to real time, the controller is never silent for even 0.5 s of
    the terminal's time after the download (the link now logs such
    pauses). A controller timer tick 2.6 times longer changed nothing.
  - The unthrottled runs got through only because the terminal's clock ran
    ahead of the controller's and the 4 s passed between two polls.
  Not known: whether a real terminal starts over by itself once the patch is
  in, whether the real controller's line hardware stops polling a station
  whose session has just ended, or whether `91B3` reports a failure.
- In the run paced to real time the first Sign On was painted (cursor at 6/53) but its
  text was not visible until a later repaint; a replay of the same traffic
  shows it.


## Timing against the Local Testing Harness

The terminal keeps its own clock; the controller program keeps another. How
the two relate decides two things, and in the runs of 9 December 2026 no
pacing of the controller got both right [observed]:

- With the controller free-running, keys typed 30 ms apart arrive. But its
  quiet gap after the patch download is only about 1.3 s of the terminal's
  time, under the 2 to 4 s after which the firmware starts its link over, so
  a terminal restarted while the controller runs never gets its screen back.
- With the controller paced to real time, a restarted terminal comes back (Sign On about 90 s after the restart).
  But keys 0.2 s apart are lost: the controller polls with ACK too rarely,
  and the firmware posts the next key over one that only `10` polls carried.

Also seen with the 2661's code, and different from the TN5250 bridge:
Erase Input (cable `67`) is ignored, and `6F 67` gives an error; a second
Insert leaves insert mode on; Field Minus shows the operator-error X with no
code. Whether these are the 2661's behaviour or the link's is not known.
