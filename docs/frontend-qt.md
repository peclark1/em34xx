# em34xx-qt: the Qt front end

`em34xx-qt` is the end-user build for Linux and FreeBSD: a Qt 6 Widgets
window with menus, a toolbar and a status bar, connection profiles, a ROM
manager, a keymap editor, the TLS trust prompts and screen burn-in. It has
the functions and the layout of [em34xxw](frontend-win32.md), which is its
specification; this document describes where Linux differs and what has
been tested. Like `em34xxw` and `em34xx.app` it links `em34xx_runtime`
only (no monitor, no GDB stub; use `em34xx` / `em34xx-headless` for those).

One process is one terminal, as on Windows: a second session is a second
`em34xx-qt`.

Sources: `src/main_qt.cpp`, `src/frontend/qt/`:

| File | What |
| --- | --- |
| `qt_frontend.*` | launch (command line, display check, user folder, settings, first-start ROM check), the main window, picture, keyboard, profiles and connections, the TLS trust queue, signals and the end of the desktop session |
| `qt_dialogs.*` | ROM images, Settings, profile manager and editor, TLS Settings, Printer Settings, the trust prompt, the invalid-certificate prompt, Keymap and Key Mapping, About, the file association |
| `qt_util.*` | UTF-8/QString, message boxes, the exception guard for menu commands, the user folder, the glyphs, opening files and folders |
| `qt_keys.*` | native scan code to USB HID usage |
| `res/` | the icon (`hicolor/`), em34xxw's toolbar and status glyphs as PNGs (`glyphs/`), the document icon, `em34xx.desktop`, the `.em34xx` file type (`em34xx-mime.xml`) and the third-party notices (`notices.txt`) |

## Build and install

`EM34XX_FRONTEND_QT` = `AUTO` (default: built on Linux and the BSDs when Qt
6.4 or later is found), `ON` or `OFF`. Qt is the system's (`qt6-qtbase-devel`
on Fedora, `qt6-base-dev` on Debian and Ubuntu), found with
`find_package(Qt6 COMPONENTS Widgets PrintSupport)` (PrintSupport for the
output tray's printing; part of the same packages); it is not a vcpkg
dependency.

There is no moc or uic step: the front end declares no signals or slots
(no `Q_OBJECT`), connects to lambdas and overrides event virtuals. rcc
embeds the files under `res/` in the front-end library, so the window
icon, the glyphs, About's notices and the file association work without an
installed icon theme or data files.

`cmake --install` puts `em34xx-qt` in `bin`, `em34xx.desktop` in
`share/applications`, the file type in `share/mime/packages/em34xx.xml`
and the icons (application, `apps/em34xx.png`; profile document,
`mimetypes/application-x-em34xx-profile.png`) in `share/icons/hicolor`. The
desktop entry is what a Wayland desktop takes the window's icon from.

The artwork is em34xxw's (original): `tools/gen_linux_assets.py` writes the
application icon (16 to 64 px its own drawings, 96 to 512 px whole-number
enlargements, so no size is smoothed), the toolbar and status glyphs at 16,
24, 32 and 48 px, and the document icon.

Each glyph but the session orbs also has a dark drawing,
`glyphs/<name>-dark-<n>.png`: its neutral colours (outline, paper, grey
fill) turned over in lightness, so the outlines are light; green, red, amber
and blue stay. `glyph()` (`qt_util.cpp`) draws the dark one while the
application palette's window colour is dark, choosing at each paint, so a
desktop switched between light and dark while em34xx runs is followed; the
status bar's glyphs are pixmaps, drawn again on the window's palette change.
The orbs are lamps, one drawing on either background. em34xxw uses the same
dark drawings in Windows' dark app mode (docs/frontend-win32.md, "Dark
mode"); em34xx.app's are SF Symbols and system colours, which follow the
appearance themselves.

## Start-up

As em34xxw's ("Start-up" in [frontend-win32.md](frontend-win32.md)):

1. The command line: `em34xx-qt [PROFILE.em34xx]`, plus `--help`,
   `--version`; the
   emulator's other options are not taken: they belong to the developer
   build, `em34xx`. Anything else is an error, exit code 2.
   Qt gets the program name only: its own options (`-platform`, `-style`)
   are set through the environment (`QT_QPA_PLATFORM`, `QT_STYLE_OVERRIDE`).
2. **The display.** Without a usable platform plugin (a display that
   cannot be reached, a bad `QT_QPA_PLATFORM`, no X11 display and no
   Wayland socket) the `QApplication` constructor does not return an error:
   it calls `qFatal`, which ends the process with `abort()` (documented:
   QGuiApplication, qFatal). An unset `WAYLAND_DISPLAY` is not enough for
   that: Qt's wayland plugin then connects to the default socket,
   `wayland-0` in `XDG_RUNTIME_DIR` (observed). Qt has no call that asks
   first, so while the constructor runs a message handler collects Qt's
   messages (passing the others on, a theme warning say) and on the fatal
   one writes them, with the three environment variables, to standard error
   and leaves with `_exit(2)`: nothing aborts and nothing dumps core.
   Nothing needs cleaning up at that point: no emulator runs and no file is
   open for writing. The platform starts once per run (the first slice
   tried it in a forked child first, which connected to the compositor
   twice on every start).
3. The user folder (below) is created if needed and `settings.toml` read.
4. The terminal starts as the profile that will be opened describes it,
   else as the first model whose ROM images are there; a profile for a
   model without its images is named with the missing files and the ROM
   dialog offered; with no model that can run, the ROM dialog opens before
   the window and closing it with none ends the program (exit code 1).
5. The global keymap (`keymap.toml`) is checked; a broken file is reported
   and the built-in PCOMM map is used.
6. The `Application` starts with em34xxw's command line (`--model`,
   `--rom-dir`, `--keymap`, `--nvram`, `--eeprom`, `--unmapped
   log`, `--log info --log-file <folder>/em34xx-qt.log`, `--no-crt`,
   `--phosphor`). `EM34XX_LOG` replaces `info` with any `--log` spec.
7. The window opens. A profile on the command line connects (asked about
   first when it is not in the profiles folder); otherwise the startup
   profile does when Settings asks for one; otherwise **Connect to
   Profile** opens, modal over the window.

Errors before the window (a broken settings file, missing ROM images)
appear in message boxes and on standard error.

## The user folder

`$XDG_DATA_HOME/em34xx` (`~/.local/share/em34xx` by default;
`QStandardPaths::GenericDataLocation`), or the folder named by
`EM34XX_USER_DIR` (portable use and tests). The layout is
`config/user_dirs.hpp`, shared with em34xxw and em34xx.app: profiles and
keymaps can be copied between them unchanged.

```
~/.local/share/em34xx/
  settings.toml        application settings (the same file as em34xxw's)
  keymap.toml          the global keymap (only once edited; else PCOMM)
  roms/                ROM images
  profiles/*.em34xx    connection profiles
  output/              output trays: profiles/<name>/, unsaved/ (docs/output-tray.md)
  3477.nvram           battery-backed RAM of the terminal (its setup)
  tube.burn            the wear of the tube (docs/burn-in.md)
  em34xx-qt.log        the log of the last run
```

`settings.toml`'s `[window]` placement is the window's position and its
size without the frame. Wayland does not let a client place its window, so
there only the size and the maximised state are restored.

## Menus, toolbar and status bar

em34xxw's, item for item ("Menus and toolbar" in
[frontend-win32.md](frontend-win32.md)): File (New Connection, Connect to
Profile, Save, Save As, Disconnect / Reconnect, Exit), Edit (Connection
Settings, Keymap, Settings), View (Zoom 1x / 1.5x / 2x, Zoom In, Zoom Out;
Output Tray (Ctrl+Shift+T); Burn-in Off / Slow / Fast / Hyper, Replace CRT), Terminal (Attn, SysRq,
Reset, Setup, Reboot), Help (Show Log File, Open User Folder, About). The
accelerators are em34xxw's Ctrl+Shift chords (N, O, S, D, E); every other
key belongs to the terminal.

- **Toolbar**: em34xxw's buttons and glyphs (New Connection, Connect to
  Profile, Save; Disconnect / Reconnect, whose picture and tooltip follow
  the state, Reboot; Settings, Keymap; Attn, SysRq, Reset and Setup as text
  buttons). The buttons take no keyboard focus.
- **Title**: `<profile>[*] - IBM 3477 - em34xx`.
- **Status bar**: `Profile: <name>[*]` on the left; on the right an orb and
  a lock per session of the terminal (`ModelInfo::sessions`: one on the
  3483 and 3472, two on the 3477, three on the 3486/3487; more while a
  session past them is used), with em34xxw's colours, states and tooltips.
  A printer session has a dot like a display session's, and "(printer)"
  in its tooltip. "3 new printouts" (a flat button) when the output tray has unread jobs; it
  opens the tray.
- **Output tray** ([output-tray.md](output-tray.md)): the printer on the
  terminal's port keeps its jobs in the open profile's tray (an unsaved
  session's, until it is saved: its printouts move along). View > Output
  Tray is a window beside the terminal: the jobs, newest first and unread
  in bold, several selectable; the selected job's pages (rendered on a
  worker thread; a job is read once shown); Print (the system's print
  dialog, which also prints to PDF; each page fitted to the paper), Save
  Raw (the job's bytes), Mark Read / Unread, Delete (Delete key; asked),
  Clear Tray (asked). It follows the open profile. The printer draws with
  the host's Liberation Mono / Serif / Sans and DejaVu Sans Mono
  ([output-tray.md](output-tray.md), "Fonts"); a missing one is named once
  on stderr with what was used instead.
- **Zoom** sizes the picture area to the presented frame times the zoom in
  logical pixels (the desktop's scale factor applies, as DPI/96 does on
  Windows), shrunk to the screen when it does not fit.
- **Text from files** (profile names, host names, paths) is shown as
  plain text: labels and message boxes use `Qt::PlainText`, and the session
  tooltips are escaped, so a name containing markup shows as written.
- **Help > Show Log File** opens the log in the desktop's text viewer
  (em34xxw selects it in Explorer); **Open User Folder** opens the file
  manager.

## Dialogs

The dialogs are em34xxw's, laid out with Qt layouts, modal and centred on
their owner by Qt: ROM Images (with Show Folder), Settings (with Open User
Folder; OK and Cancel), Connect to Profile, the profile editor (the
terminal types in em34xxw's order, 3270 before 5250 and monochrome before
colour within each, each naming its protocol, "IBM 3483-V (3270,
colour)"; a model without its ROM images is grey and says so; one tab per
session of the selected terminal over one set of fields, and the tabs
follow the terminal type; **Protocol** above the tabs, as
em34xxw's, docs/frontend-win32.md "The profile editor"), with the session's own TLS
Settings and Printer Settings buttons under its fields, TLS Settings (Fetch on a
worker thread; the dialog may close first), Printer Settings (the selected
session's paper and fonts, docs/output-tray.md "Fonts"), the name prompt, Untrusted
Certificate (Stop is the default), Certificate Not Valid (Cancel is the
default; Connect Anyway only after "I understand the risk..."), Keymap and
Key Mapping (click the capture box, then press the key; Tab is captured
too), About (version, user folder, TLS backend, Qt version and platform,
project page, notices).

The trust prompts never open over another dialog
(`QApplication::activeModalWidget()`): the request waits with the orb
orange until it has closed. Disconnect, a new connection and Exit answer a
waiting request with Stop; while sessions are closed a new request is
refused (the trust queue drains, as in em34xxw). A session waits ten
minutes for an answer and is then refused; an answer given after that
changes nothing (Trust Permanently does not pin the certificate, and a
message says the connection was refused; read, not run: no test waits the
ten minutes). em34xxw's queue has the same
structure and still records such a late Trust Permanently in the profile
(read, not run).

Protocol above the session tabs was validated by hand by the maintainer on
WSLg (2026-12-28). The TLS Settings and Printer Settings buttons moved onto
the session tab after that; the GUI test covers them, not yet a hand check.

**File association**: Settings > "Open .em34xx files with em34xx-qt..."
asks first, then writes, for the user only, the file type
(`$XDG_DATA_HOME/mime/packages/em34xx.xml`, `application/x-em34xx-profile`,
glob `*.em34xx`) and a desktop entry (`$XDG_DATA_HOME/applications/
em34xx.desktop`) whose `Exec` is this executable, then runs
`update-mime-database`, `update-desktop-database` and `xdg-mime default`
when they are installed. An installed em34xx-qt registers the type through
its packaged files without this.

## Picture

`Emulator::set_display_callback()` (emulation thread) queues one call to the
UI thread at a time (`QMetaObject::invokeMethod`, queued). The callback
does not hold the widget: it holds a shared `ScreenLink` (a mutex and the
widget pointer) and uses the pointer only under the mutex. Before the
window is destroyed the UI thread clears the callback and then, under the
mutex, the pointer; that waits for a call the emulation thread is in the
middle of making, and a call already queued finds no widget. The screen
widget fetches the raster at most every 15 ms (`render_presented` under the
machine lock) and has `CrtRenderer` draw the tube, with the wear of
screen burn-in, at the widget's size in device pixels (logical size times
`devicePixelRatioF()`), so the scan-line structure is computed at the
output resolution. Only the rows that changed are repainted.

## Keyboard

Positions, not characters: `QKeyEvent::nativeScanCode()` is mapped to a USB
HID usage by `qt_keys.cpp`. On Qt's `xcb` and `wayland` platforms the native
scan code is an XKB keycode, which with the evdev keycode set is the
kernel's input event code plus 8 (documented: xkeyboard-config `evdev`
keycodes); the table is keyed by event code. Auto-repeat events are dropped.

While the screen has the focus every key goes to the terminal: the widget
accepts `ShortcutOverride` for everything but the window's Ctrl+Shift
accelerators, so Alt does not open the menus, and it handles key events
before `QWidget::event` so Tab does not move the focus. Keys that are down
are released when the screen or the window loses the focus and before a
menu command runs. Forced releases do not invoke tap actions such as Enter
or Reset.

**Edit > Copy (Ctrl+Shift+C), Paste (Ctrl+Shift+V), Select All (Ctrl+Shift+A)**
and Copy Screen provide native terminal clipboard operations. Copy Screen
as Image (also in the screen's context menu) puts the picture as drawn on the
clipboard: the status row and cursor included, at the window's size, with the
CRT rendering if it is on and without the selection's highlight.
See [keyboard.md](keyboard.md#clipboard-paste) for the supported text,
pacing and limitations.

## Sound

The terminal's alarm and clicker play on the default audio output
(PulseAudio or ALSA), as the terminal's piezo (sound.md); the front end
has no sound code of its own. Settings > "Enable sound" turns it off and
on at once (`[sound] enabled` in `settings.toml`, `--no-sound`
to the Application at start). Validated by hand by the maintainer on
WSLg ("RDP Sink", a 3477 on line to an IBM i): the alarm, the clicker and
Setup's volumes sound as on em34xxw, and the Settings check box works.
With no audio server the terminal is silent and says so in the log.

## Ending

Closing the window asks about an unsaved or changed profile; then the
tube's wear, the window placement and the settings are written, and
`Application` writes the battery-backed RAM.

**Signals.** SIGINT (Ctrl+C in the terminal it was started from) and
SIGTERM (kill) set a flag; a timer sees it within 100 ms and closes the
window without questions, also from inside a dialog. The previous handlers
are restored when the window has gone.

**End of the desktop session** (`QGuiApplication::commitDataRequest`, X11
session management): an unsaved or changed profile is asked about when
the session manager allows it, and Cancel asks the session to stay; then
the battery-backed RAM, the setup EEPROM, the tube's wear and the settings
are written at once (`Application::flush_persistent_state()`), as em34xxw
does on `WM_ENDSESSION`.

Exceptions do not cross Qt's event handlers: menu commands and the
dialogs' buttons catch them (`qt::guarded`) and report them in a message
box; the operation is abandoned and the program keeps running.

## Testing

`tests/qt_gui_test.cpp` runs the real launch, `Application` and window on
Qt's `offscreen` platform in a temporary user folder (and temporary
`XDG_DATA_HOME` and `XDG_CONFIG_HOME`), and plays a script from a timer
that also runs inside modal dialogs: each step waits for a window or
dialog, checks it, and clicks or fills it as a user would. `ctest -L qt`
runs the scenarios; they need the 3477 ROM images in `roms/` (`tn3270` also
the 3483's `06g5525.bin`, and skips without it), like the ROM smoke tests, so CI (which has no ROM images) builds the test but does not
run it. Debug builds compile the front end with `_GLIBCXX_ASSERTIONS`, as
distributions' package builds do, so a violated standard-library
precondition aborts the test instead of passing unseen. `em34xx_qt_gui_test SCENARIO roms/ SHOT_DIR` also saves a
screenshot of each screen.

| Scenario | What |
| --- | --- |
| `first-start` | no ROM images: the ROM dialog before any window says one model's images are needed; closed, the error box, exit code 1 |
| `profiles` | Connect to Profile at start; New (name prompt, editor), Copy, Delete (asked); Connect (title, status bar; the Save and lock glyphs light, dark under a dark palette, light again; POST); Connection Settings marks the profile modified, Save clears it; Settings, Keymap and Key Mapping (Ctrl+F5 captured from a synthetic key event with its XKB keycode), About and its notices, ROM Images; the file association (desktop entry and file type written); Zoom; Disconnect turns the button into Reconnect; Exit writes the profile, NVRAM, keymap and window placement |
| `keymap` | the keymap editor's Layout choice: an unchanged PCOMM copy saved in full by an earlier version opens as IBM Personal Communications with no changes, and Cancel leaves the file; a copy with a rule edited, one removed and one added opens as PCOMM with those three changes; choosing Unicomp keeps them, and OK writes `base = "unicomp"` and three rules; reopened as saved, Restore Defaults (asked) leaves PCOMM with no changes, written on OK |
| `foreign` | a profile from outside the profiles folder: the question names the host and "TLS, certificate NOT VERIFIED", No is the default and leaves the terminal idle |
| `trust` | two local `openssl s_server`s: a self-signed certificate brings Untrusted Certificate (the orb orange meanwhile), Trust Permanently pins it in the saved profile; an expired one brings Certificate Not Valid with Connect Anyway disabled, and Cancel holds the session (no second prompt). Skipped without the `openssl` command |
| `placement` | a saved window exactly as wide as the screen's available area is restored at its size, at the screen's edge (an inverted `std::clamp` range aborted every start under `_GLIBCXX_ASSERTIONS`) |
| `burn-in` | hyper burn-in for some seconds, Replace CRT (asked), Burn-in Off saved; `tube.burn` written |
| `output-tray` | two jobs in the unsaved tray: "2 new printouts" in the status bar; View > Output Tray lists them newest first, unread bold; the selected one is previewed ("Page 1 of 1") and turns read; Delete on both (asked) empties the tray and its folder |
| `tn3270` | the 3483 against a TN3270 host in the test (TERMINAL-TYPE, BINARY, EOR; an Erase/Write with one unprotected field): one session orb, green, "TLS off (plain telnet)"; the first boot's POST stops at its setup check and the toolbar's Reset continues; "a" and Right Ctrl (Enter under `pcomm3270`) send the field and the Enter AID; Attn and SysRq from the toolbar send `IAC IP` and `IAC AO`; the host closes the session and the terminal reconnects; Connection Settings shows one session tab and the terminal types with their protocols, 3270 and monochrome first |

Facts and their standing:

- observed (2026-11-25 and 26, Fedora 45, Qt 6.11.2, `offscreen` platform):
  the first six scenarios above pass, and their screenshots were looked at.
- observed (2026-11-28, same system): all seven pass, `tn3270` among
  them, and its screenshots were looked at (the host's screen on the 3483,
  the editor with one session tab).
- observed (2026-12-18, Fedora 45, Qt 6.12.1, `offscreen` platform): the
  `keymap` scenario passes and its screenshots were looked at (the edited
  old copy as PCOMM with three changes, the same changes under Unicomp,
  the Restore Defaults question, PCOMM with no changes).
- observed (2026-11-26, same system): with `QT_QPA_PLATFORM=bogus`, with
  `xcb` and `DISPLAY=:97`, with `wayland` and no socket, and with no display
  variables and an empty `XDG_RUNTIME_DIR`, the program writes Qt's reason
  on one line and ends with exit code 2, without `abort()` or a core dump.
- observed (earlier slice, Fedora 45, GNOME, Qt 6.11.2): the window, menus,
  picture and status bar on the `wayland` and `xcb` platforms; the style is
  Fusion and, on Wayland, the frame is drawn by Qt's Adwaita decoration
  plugin. SIGINT and SIGTERM end the program with exit code 0 and the
  NVRAM written.
- observed (2026-11-29, Fedora 45, GNOME, `wayland` platform, Qt 6.11.2):
  the hand test on a real desktop is done. The project owner used this
  version with the 3483 (`06g5525.bin`) against a TK4- (MVS 3.8j under
  Hercules) TN3270 host at 127.0.0.1:3270. The session negotiated
  TERMINAL-TYPE, BINARY and EOR, and the host's screen arrived.
- not tested: the 3472 in em34xx-qt. Only the first, incomplete reads of
  its ROM chips (64 KiB each, without the code and the reset vector) were
  at hand, and the model needs the complete 128 KiB images
  (roms/ROMS.md). Also not tested: the end of the desktop session
  (`commitDataRequest`); a session against a real IBM i host in this
  version (the tests use local servers); FreeBSD.
- hypothesis, not yet tested: the key table against every real keyboard;
  a non-evdev X server (keycodes would differ).
- open: the compositor keeps its own shortcuts (Super, Alt+Tab, Alt+F4...).
  Whether Qt can ask a Wayland compositor to give them up has not been
  established.

## Mouse (experimental)

A connection profile can plug a PS/2 mouse into a 3486/3487's
pointing-device port: Connection Settings, "Enable mouse support"
(`pointing_device = "mouse"` in the profile; docs/bringup-3486.md).
Only a terminal type that has the port offers it. Plugging the mouse in or
out restarts the terminal, as another terminal type does (Connection
Settings asks first), and its sessions reconnect. A profile that names a
mouse for a model without the port is refused (`Profile::validate`).

Without the mouse, the host's mouse selects text and the right button opens
the Copy and Paste menu. With it, the buttons are the
terminal's: Shift+drag selects text and Shift+right click opens the menu
(the 5494's own shifted button events, copy and paste, are not
implemented). The screen forwards the host's mouse to
the terminal's. While the host's pointer is over the picture (the
raster, not the tube's border or the black around it) the terminal's
pointer follows it to the cell underneath (`PointerSink::pointer_at`; the
emulated mouse still sends only relative movement, worked out from where
the terminal's pointer is). When the host's pointer leaves the picture
(onto the border, or out of the window) the terminal's is parked in the
bottom right cell of the main window, and comes straight back from there:
the firmware always draws it, so it cannot be hidden. The mapping goes
through the letterboxing, the device pixel ratio and the tube's border, so
it is meant to hold at any window size, zoom and scale factor. The left,
right and middle buttons are passed on; a press
outside the picture is not, a release always is. A double click is passed
on as two presses: the terminal times its own double click. The host's
pointer is neither hidden nor confined.

Not yet tried: touch screens and tablets (Qt turns a touch into mouse
events, so they should take the same path), HiDPI scale factors other
than 1.

## Known gaps

As em34xxw's: no printer sessions, one global keymap. The colour
3486/3487's monitor alignment is marked done by the model
(docs/bringup-3486.md).

## Experimental QCMD command queue

The queue supports a single TN5250 display running English 24x80 OS/400
V2R3 QCMD. Copy one CL command per line (up to 73 characters each).
Enter QCMD partial display with detailed messages, history at Bottom and
a blank command field. Select **Terminal > Run Commands from Clipboard…**
(Ctrl+Shift+R, also in the screen context menu), review the read-only
clipboard snapshot and confirm Run. Normal Paste (Ctrl+Shift+V) only types
or navigates.

The status bar shows queue progress and offers Cancel. The queue pauses
for errors, ambiguous results and operator interaction. Return to the
original empty QCMD field to enable Resume, which advances to the next
command. A pause notice shows visible messages when they can be matched
to the current command. Manual input or window deactivation stops active
dispatch. A paused queue remains available for manual recovery. Session
replacement or reset stops the queue. An already submitted command
continues on the host.

See [QCMD development and validation notes](qcmd-command-queue-plan.md)
for the observed screen layout and history rules.
