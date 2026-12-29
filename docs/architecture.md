# Architecture

```
   Frontend (main thread)            AppTooling: monitor (replxx thread / rc / stdin)
   SDL3, Win32, Cocoa or Qt window        |          ^
        |  frame-ready, render, keys      v          | qRcmd
        v                                                       GDB stub
   Application (config, HostLink, power, settings)              (thread)
        |                                                        |
        v                                                        v
              +-------------------- Emulator --------------------+
              |  run control, pacing, stop events, machine lock, |
              |  display generation                              |
              +--------------------------+----------------------+
                                         | emulation thread, 2000-instruction slices
                                         v
            Machine: I86 CPU  <->  Bus  <->  devices (model-specific)
                                    |             |
                              RAM / ROM      Twinax link engine  <->  TwinaxHost
                                                                     (none / script / wsc / tn5250 / twx1)
                                             coax adapter (3483, 3472) <-> CoaxHost
                                                                     (CUT controller + TN3270)
```

## Libraries

Each directory belongs to one CMake library, and a library links only the
layers below it. `cmake/check_layers.cmake` (the `layering` test) fails when
an `#include` crosses the layering.

```
em34xx_emu        util, cpu, bus, rom, machine   (Machine, Emulator, Cpu, interfaces)
  ^-- em34xx_machines   hw, models, input        terminal hardware, model registry
  ^-- em34xx_host       host (minus the bridge)  Twinax hosts, workstation controller
  |     ^-- em34xx_telnet   telnet, ebcdic, tn5250, tn3270   every host session (below)
  |     ^-- em34xx_bridge   host/twinax/wsc/tn5250_bridge  controller + TN5250 sessions
  |                         host/remote                    a controller reached over TCP (TWX1)
  |     ^-- em34xx_coax     host/coax            CUT controller + TN3270 session
  ^-- em34xx_present    present                  CRT rendering, display profiles
em34xx_runtime    config, app                    Application, HostLink, printer  (-> machines, host, bridge, coax, present, pcl, tray)
  ^-- em34xx_devtools   monitor, gdb, devtools   monitor, replxx console, GDB stub, probes
  ^-- em34xx_frontend_sdl  frontend/sdl          SDL3 front end
  ^-- em34xx_frontend_win32 frontend/win32       Win32 front end (WIN32 only)
  ^-- em34xx_frontend_cocoa frontend/cocoa       Cocoa front end (APPLE only)
  ^-- em34xx_frontend_qt   frontend/qt           Qt 6 front end (Linux, BSD)
em34xx_pcl        pcl                            PCL 5 printer (LaserJet III), standalone
  ^-- em34xx_tray       tray (+ emu)             output tray: stored printer jobs, previews ([output-tray.md](output-tray.md))
```

`em34xx_pcl` depends on nothing else in the tree, only the C++17 standard
library, so it can be lifted into another project; the `layering` test
keeps it that way and its tests link it alone ([pcl.md](pcl.md)).

Front ends may include everything the runtime links (models, input, the
TN5250 client's headers) but never the tooling.

### `em34xx_telnet`

Every host session goes through one library, because the protocols meet
(a 3270 terminal's printer session, a 5250 display and printer on one
line) and share all of their plumbing. TLS is part of it: it is a property
of the telnet connection and nothing else in the tree uses it; so are the
sockets (the GDB stub borrows `telnet::TcpSocket`). Inside, the
directories are walled by the `layering` test:

| Directory | Holds | May include |
| --- | --- | --- |
| `telnet/` | sockets, `Transport` and the TLS backends, certificate policy and trust hook, `TelnetCodec` (option negotiation), `TelnetConfig` (a session's settings), `Connection` (the I/O thread and record queues every session runs on) | util |
| `ebcdic/` | EBCDIC code pages (CCSIDs) | util |
| `tn5250/` | 5250 data stream, display and printer sessions | telnet, ebcdic |
| `tn3270/` | 3270 data stream and its session | telnet, ebcdic |

`tn5250/` and `tn3270/` never include each other: what both need belongs
in `telnet/` or `ebcdic/`. A session kind is a `telnet::Connection` plus
its data stream; it differs from the others only in two hooks on the I/O
thread (negotiation done: Ready now, or after the host's own startup
record; a record arrived: handle it there, or queue it for the owner).
`em34xx_telnet_tests` links the library alone.

### `hw/` and `models/`

Both are in `em34xx_machines`; `models/` may include `hw/`, never the
reverse. What goes where is decided by what a file *is*, not by which
terminal it serves:

- **`src/hw/`: device implementations.** Classes that decode registers and
  behave (`Device`s, interrupt controllers, the link engine), parameterised
  by layout structs so more than one model can build them:
  `system_gate_array`, `display_controller`, `twinax_engine`,
  `i2c_eeprom`, ... for the Twinax family, and `board_3483` /
  `board_3483_coax` (`Board3483`, configured by `CoaxBoardLayout`) for the
  coax family. The coax board is one gate array whose display, coax and
  system blocks are modelled together, so it is one device file rather
  than several; the 3483 and the 3472 both build it, at their own
  addresses. Its name is the board it was first modelled from.
- **`src/models/`: model assemblies and model-specific data.** The
  `Model` classes that map memory and instantiate the `hw/` devices
  (`model_*.cpp`, `coax_terminal.cpp`, `parts.cpp`), and the headers that
  hold one family's parameters for those devices: `board_3477.hpp` and
  `board_3486.hpp` (straps, `DisplayLayout`, `TwinaxEngineLayout`; constants
  only, no device code) and `alignment_shim_3486.hpp` (a setup stand-in of
  the 3486 colour units, built on `hw/i2c_eeprom`). The coax family's
  equivalent of those parameter headers is `layout_3472()` in
  `model_3472.cpp` (the 3483 uses `CoaxBoardLayout`'s defaults).

So `hw/board_3483.hpp` and `models/board_3477.hpp` share a prefix but not
a kind: the first is a device model, the second a table of one board's
settings for the shared Twinax devices.

Executables, one per front end (names are CMake variables `EM34XX_EXE_*`):

| Executable | Links | Notes |
| --- | --- | --- |
| `em34xx` | frontend_sdl, devtools, runtime | only when SDL3 is found (`EM34XX_FRONTEND_SDL`) |
| `em34xx-headless` | devtools, runtime | always built; no SDL |
| `em34xxw` | frontend_win32, runtime | WIN32 only, GUI subsystem, end-user build; see [frontend-win32.md](frontend-win32.md) |
| `em34xx.app` | frontend_cocoa, runtime | APPLE only (target `em34xx_app`), MACOSX_BUNDLE, universal arm64 + x86_64 with the macos-* presets, end-user build; see [frontend-cocoa.md](frontend-cocoa.md) |
| `em34xx-qt` | frontend_qt, runtime | Linux and the BSDs, when the system's Qt 6 is found (`EM34XX_FRONTEND_QT`), end-user build; see [frontend-qt.md](frontend-qt.md) |

Beside them, `tn5250-probe` (`src/tools`, links `em34xx_telnet` only) is a
stand-alone TN5250 client for testing ([tn5250.md](tn5250.md)).

End-user GUI builds expose only the emulator (display, keyboard, sound,
settings) and connect/disconnect to a TN5250 or TN3270 host. Their user interface
offers no monitor console, GDB stub, probes, memory tools or screenshots.
They **may** still link `em34xx_devtools` (for example to enable a GDB stub
from the command line or a config file when diagnosing a problem); the
requirement is only that the GUI does not surface it. The runtime libraries
must not *need* the dev tooling: the `runtime_only` test links a minimal
application against `em34xx_runtime` alone to keep that true.
The core keeps its debug hooks generic and optional (breakpoints,
watchpoints, `Machine::trace_hook`, the unmapped-access log); nothing in
`em34xx_emu`..`em34xx_runtime` refers to the monitor or the GDB stub.

## Application

`src/app/application.hpp` wires configuration -> ROMs -> machine -> the
attachment's controller (below) -> run loop -> shutdown and exit code; each `main()`
is three lines. Developer tooling plugs in as an `AppTooling`
(`src/devtools/dev_tools.hpp`): it starts the GDB stub, runs the `--rc`
script, decides whether the CPU starts (`-S`, `--gdb-wait`), owns the main
thread when headless and runs the console thread beside a window. Without
it, tooling options are refused.

The control API a GUI calls directly: `host_link()` (`HostLink`:
connect/disconnect, per-station disconnect, controller status as text and
per session (`sessions()`), the TLS trust handler; the monitor's
`connect`/`disconnect` are wrappers over it), `power_on()`,
`power_off()`, `reset()`, `set_speed_percent()`, `set_crt()`, `config()`;
`connect_after_power_cycle()` (close the sessions, reset, connect: the
terminal runs its POST while the controller probes the line) and
`set_phosphor()` (the tube of a monochrome variant: picture only) and
`set_model()` / `rebuild_machine()` (another model or variant,
docs/models.md: a new `Machine` built from the ROM files
with the new `TerminalOptions`, swapped in with `Emulator::replace_machine()`,
battery RAM written first so the new machine reads it back).
`last_error()` holds the reason `start()` failed, for front ends without a
console. Front ends that must own the process run loop (Cocoa) call `start()`,
drive the emulator from their loop, then `request_quit()` and `finish()`
instead of `main()`.

## Attachments

An attachment is how the terminal's line reaches a host: what sits at the
other end of the cable. Every kind this build has is one entry in
`attachments()` (`src/app/attachments.hpp`), and nothing else in the tree
names a kind:

| id | Line | Scope | Settings | What it is |
| --- | --- | --- | --- | --- |
| `tn5250` | Twinax | session | host, port, TLS, device name | the workstation controller with a TN5250 session per station ([twinax-bridge.md](twinax-bridge.md)); the Twinax default |
| `twx1` | Twinax | cable | host, port | the cable carried over TCP to a controller elsewhere ([twinax-link.md](twinax-link.md)) |
| `tn3270` | coax | session | host, port, TLS, LU name | the CUT controller with a TN3270 session; the coax default |
| `none`, `script`, `wsc` | Twinax | cable | none | nothing on the line, frames from the monitor, the local controller: developer kinds, not in profiles |

An entry holds the id (the name on the command line, in the configuration
file and in profiles), the label the Protocol drop-downs show, the line, the
scope, the settings it uses (`AttachmentField`), the conventional ports,
whether profiles offer it, and the factory that
builds its `LineHost` from an `AppConfig`, the terminal's `ModelInfo` and an
`AttachmentContext` (the unit's variant, the front end's TLS trust broker,
the printer's end-of-job callback).

Who reads the list:

- `--attachment KIND` (and its old name `--twinax-host`) and the
  configuration file's `attachment` (or `twinax.host`) take the ids, and
  `--help` lists them (`config/config.cpp`).
- A profile session's `protocol` is an id; absent, the line's default
  (`default_attachment()`), so every profile saved before there were kinds
  opens as TN5250 or TN3270 (`config/profile.cpp`).
- `Application::build_machine()` and `HostLink::connect()` resolve the id
  for the terminal's line (`resolve_attachment()`) and call the factory.
- The profile editors fill their Protocol drop-down from
  `profile_attachments(line)` and show the fields the chosen kind uses.

**Scope.** A per-session kind sets the terminal's sessions up one by one,
each with its own host. A cable kind carries the whole line over one
connection: every station address goes to the controller at the other end,
which decides what each session shows. One cable cannot be both, so a
profile has one protocol for all its used sessions, and with a cable kind
only session 1 is used (`Profile::validate()`; the editors have one
Protocol above the sessions, and show no session tabs for a cable kind).
The cable's printer settings are session 1's in the profile.

### Adding an attachment

1. **The controller.** Implement the line's host interface: `TwinaxHost`
   (`machine/twinax_port.hpp`) or `CoaxHost` (`machine/coax_port.hpp`).
   Put it under `src/host/` in a library of its own if it needs one (sockets,
   a driver), give its directory a layer in `cmake/check_layers.cmake`, and
   link it into `em34xx_runtime`. The emulation thread calls the host on
   every poll: it must never wait on a network or a device there; do that
   work on a thread of its own (as `host/remote` and the telnet sessions
   do). Return `true` from `bridges_sessions()` when the user should be able
   to Disconnect it and the terminal should come back to it after a reset.
2. **The entry.** Add one line to `attachments()` with its id, label,
   line, scope, fields, ports and factory. The factory checks what
   the kind needs (`error` says what is missing) and builds the host.
3. **Its settings.** A kind uses the fields of a profile session it
   declares (`kFieldHost`, `kFieldPort`, `kFieldTls`, `kFieldDeviceName`);
   the editors show only those. Per-session kinds read the session
   endpoint from `AppConfig::tn5250` and the stations from
   `AppConfig::twinax` (`profile_connect_config()` builds both from a
   profile); cable kinds read session 1's host and port from
   `TwinaxConfig::remote_host` and `remote_port`. A kind that needs a
   setting none of these hold adds a field to the profile, `AttachmentField`
   and the three editors.
4. **Offer it.** `in_profiles = true` puts it in the profile editors'
   Protocol drop-down for its line, with no change to the dialogs; the
   command line and configuration file know it from step 2. Tests:
   `tests/test_attachments.cpp`.

## Front ends

A front end implements `Frontend` (`src/frontend/frontend.hpp`):

- `run(Application&, FrontendOptions, error)`: the UI loop on the main
  thread; return when the window closes, `Emulator::quit_requested()` or
  `request_quit()`. Return false with an error if the window system cannot
  start.
- `request_quit()`, `set_title()`, `set_status()`: safe from any thread.

What it uses:

- **Picture.** Do not poll. `Emulator::display_generation()` moves when the
  picture may have changed; `wait_display_change(seen, ms)` blocks on it,
  and `set_display_callback()` is called (emulation thread, no machine lock)
  each time it moves: post a message to the UI thread (`PostMessage` /
  `InvalidateRect` on Win32, `dispatch_async` + `setNeedsDisplay:` on Cocoa,
  a user event on SDL). Then, under `Emulator::with_machine`,
  `render_presented()` (`present/display_profile.hpp`) gives the raw frame
  as its tube shows it (colour, or a phosphor); `crt_fit()` and a `CrtRenderer`
  (`present/crt_render.hpp`; it recomputes only the rows a changed raster
  line reaches) turn it into the tube image at the window's pixel size.
  Redraw also on resize/expose. The generation moves after almost every
  slice (display register writes count), so fetch the raster at most once
  per refresh (the SDL front end: every 15 ms) and present only when the
  tube image changed.
- **Keyboard.** `Machine::key_event(HostKeyEvent)` under `with_machine`,
  with the key's **USB HID usage** (Keyboard/Keypad page 0x07; SDL
  scancodes are these values), `pressed` true/false, no host auto-repeat
  (drop repeats: the terminal does its own typematic). A native front end
  maps its key codes to HID usages with a table: Win32 from the scan code
  in `lParam` bits 16-23 plus the extended bit 24 (set 1 make codes, e.g.
  0x1E -> 0x04 `A`, 0x1C -> 0x28 Enter, E0 1C -> 0x58 keypad Enter);
  Cocoa from `NSEvent.keyCode` (kVK_* virtual key codes, e.g. kVK_ANSI_A
  0x00 -> 0x04, kVK_Return 0x24 -> 0x28), with modifier keys from
  `flagsChanged:`; Qt from `QKeyEvent::nativeScanCode()` (an XKB keycode:
  the kernel's input event code plus 8, e.g. 38 -> 0x04 `A`). Positions, not characters: the host keymap
  (`src/input/host_keymap.hpp`) maps HID usages to the terminal's keys.
- **Terminal keys.** `Machine::terminal_key("attn", pressed)` presses the
  terminal's own key for a function (set-3 position plus the terminal
  Shift/Alt its legend needs), bypassing the host keymap: toolbar buttons
  for Attn, SysRq, Reset, Setup. `Machine::set_keymap(spec)` replaces the host
  keymap at run time.
- **TLS trust.** `HostLink::set_tls_trust_handler()`: when TLS is on and
  the configuration refuses the server certificate (verification failed,
  or not the pinned one), the handler gets a `telnet::TlsTrustRequest`
  (host, port, station, certificate details, reason) on the session's I/O
  thread and returns Reject, AcceptOnce or AcceptPermanently; it may block
  while the UI asks. The front end records a permanent decision itself
  (em34xxw pins the fingerprint in the profile). It must answer pending
  requests before it disconnects (the session threads are joined). The
  layers: `telnet/tls_trust.hpp` (types), `Transport::set_trust_handler()`
  and `tls_accept_peer()` (every backend), `tn5250::Client`,
  `wsc::BridgeOptions::tls_trust`, `TlsTrustBroker` in `app/host_link.hpp`
  (per-bridge memory of accepted certificates). Without a handler (SDL,
  monitor) the configured behaviour is unchanged. Details in
  [tn5250.md](tn5250.md).
- **Sound.** Devices report the alarm and clicks with their levels
  (`AudioSink`, `machine/peripherals.hpp`); the machine stamps them with
  the emulated time and hands them to its `SoundOutput`
  (`Machine::set_sound_output`), on the emulation thread under the machine
  lock. The Application gives every machine it builds, when it has a front
  end, one `PiezoSynth` played by an `AudioOutput` (`em34xx_sound`,
  `src/sound`): the terminal's piezo on the host's default output, in
  every front end alike, with no front-end code. `--no-sound`
  (`[sound] enabled = false`) and `Application::set_sound()` switch it
  off; the GUIs keep the choice in `settings.toml` and show it in
  Settings. Details in [sound.md](sound.md).
- **Control.** The Application API above.

A new front end (as `em34xxw` and `em34xx.app` were added): an
`em34xx_frontend_<name>` library linking `em34xx_runtime`, a `main` that
constructs the front end and `Application(frontend, nullptr)`, and an
executable target guarded by its platform. End-user data (settings,
profiles, the user folder, ROM status, keymap files as text) is platform
independent in `config/` (`profile.hpp`, `settings.hpp`, `user_dirs.hpp`)
and `input/host_keymap.hpp`, shared by all the GUIs.

`em34xx.app` runs several `Application`s in one process, one per window
([frontend-cocoa.md](frontend-cocoa.md)). Nothing in the runtime is a
per-process singleton except the log (`util/log.hpp`: levels and the log
file are global, so only the first `start()` passes `--log-file`).

## Principles

- **Models describe hardware, not firmware.** A model maps memory and
  devices. Every fact it encodes is either observed (board, datasheet,
  documentation) or marked as a hypothesis in `ModelInfo::notes`.
- **No ROM patches, no ROM-derived code.** Firmware runs unmodified; the
  emulator contains nothing copied from it.
- **Fail loudly on the unknown.** Accesses the model does not decode stop the
  machine by default, so each unknown piece of hardware becomes a concrete
  task. The `unmapped` report aggregates them; probe devices stand in while
  the behaviour is worked out.
- **One CPU interface, several levels.** `CpuLevel` selects 8086/8088
  quirks and 80186 instructions in the I86 core; 80286 protected mode will
  be a core of its own behind the same `Cpu` interface.

## CPU

`src/cpu/i86.cpp` is an instruction-level interpreter. It is validated
against SingleStepTests 8088 V2. Cycle counts are approximate: deterministic,
and good enough for pacing and timers, but they do not model the prefetch
queue. A REP string instruction is restartable: if an interrupt is pending
between iterations, IP rewinds to the prefix.

### Extension points for the 80286 (3489)

Nothing of the 286 is implemented (no ROM dump to bring it up against).
What is in place so a protected-mode core slots in:

- `cpu/cpu.hpp`: the `Cpu` interface the Machine, monitor and GDB stub use
  instead of the concrete `I86`; `make_cpu()` picks the core per
  `CpuLevel` (the place to return the 286 core for `I80286`).
- Debugger address translation: `Cpu::translate(seg, off, linear)` is
  segment:offset in real mode and selector:offset through the descriptor
  tables in protected mode; the monitor's `seg:off` expressions, its
  disassembly and the GDB stub's `eip` writes go through it
  (`debug_linear()` falls back to real-mode arithmetic for display).
- `SystemRegs` (MSW, GDTR, IDTR, LDTR, TR and the segment descriptor
  caches) via `Cpu::system_regs()` / `protected_mode()`. The monitor's
  `regs` prints them when present; the GDB stub then appends an
  `org.em34xx.i286.system` feature (msw, gdtr/idtr base and limit, ldtr,
  tr as registers 32..38, read-only).
- 24-bit addressing: `ModelInfo::address_bits` sizes the Bus page table
  (65536 pages for 16 MiB), the breakpoint bitmap (2 MiB) and the CPU's
  address mask; breakpoints and watchpoints are on linear addresses, which
  are physical before the 80386.
- Still to do with the core: the monitor's register assignment (`r msw`),
  breakpoints given as selector:offset, and an expression syntax for
  protected-mode addresses.

## Bus

`Bus` decodes memory in 256-byte pages. The CPU uses byte accesses; word
accesses are split by the CPU according to its bus width. Debugger access
(`peek8`/`poke8`) has no side effects and ignores policy and watchpoints.
The monitor can write RAM only, never ROM.

## Threads

The machine itself is single-threaded. The Emulator runs it in slices on its
own thread and releases the machine lock between slices. The monitor, GDB
stub and front end take the lock briefly through `Emulator::with_machine`.

Display change notification: the model tells the bus which pages hold its
picture (`Bus::observe_writes`: the 3477's cell windows, character
generator and display registers), and the display device reports an
`animation_phase()` (the blink phase). After every slice, single step and
`with_machine` call the Emulator asks `Machine::take_display_change()` and,
if anything changed, bumps `display_generation()`, wakes
`wait_display_change()` and calls the display callback.

Pacing: after each slice the emulation thread compares the CPU cycles run
since the start of the run with the wall clock (`steady_clock`) and sleeps
until the machine is back on its nominal clock, in steps of at most 20 ms,
skipping sleeps under 1 ms (sleep granularity, coarse under WSL; the
absolute target absorbs oversleep). More than 250 ms behind (a debugger
pause, a slow build) it resynchronises instead of racing. Device time
(timers, keyboard typematic, display frames) is derived from CPU cycles, so
the terminal's own timing holds whatever the host speed. `--log perf=debug`
reports the achieved clock, the sleeps, and in the SDL front end the
display changes, raster fetches and CRT render cost.

## Twinax / TN5250

`src/host/twinax/twinax_link.hpp` fixes the unit both sides exchange: the 16-bit
5250 workstation frame (sync, data LSB-first, 3-bit station address with 7 as
end-of-message, even parity, fill). The terminal's link engine
(`src/hw/twinax_engine.hpp`) turns the firmware's programs and descriptors
into frames. A `TwinaxHost` plays the controller. The TN5250 client (`src/tn5250`, see `docs/tn5250.md`) keeps
the 5250 shadow screen and does the operator field editing; the virtual
workstation controller (`src/host/twinax/wsc`) drives the station from it through
`tn5250::DisplaySession`.
