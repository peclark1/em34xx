# em34xx.app: the macOS front end

`em34xx.app` is the end-user build for macOS 11 (Big Sur) and later, one
universal binary for Apple silicon (arm64) and Intel (x86_64). It has the
functions of [em34xxw](frontend-win32.md): connection profiles, the
ROM manager, the keymap editor, the TLS trust prompts, the terminal's own
keys and the session status. It follows macOS conventions where they
differ from Windows (below). It links `em34xx_runtime` and
`em34xx_frontend_cocoa` only; the monitor, the GDB stub and the other
developer tools are not part of it.

Sources: `src/main_cocoa.mm`, `src/frontend/cocoa/` (Objective-C++ with
ARC, AppKit, everything built in code: no nib or storyboard):

| File | What |
| --- | --- |
| `cocoa_frontend.*` | the app delegate (menus, launch, Finder's open requests, the Dock, quitting), one window controller per terminal (picture, keyboard, toolbar, status bar, profiles and connections, the TLS trust queue) |
| `cocoa_output_tray.*` | View > Output Tray: the printouts of the terminal's printer, preview, printing, Save Raw, read/unread, delete (written without a Mac; validated by hand on a Mac before 2026-12-22, as reported by the maintainer) |
| `cocoa_dialogs.*` | ROM images, Settings, profile manager and editor, TLS Settings, Printer Settings, the trust prompt, the invalid-certificate prompt, Keymap, About |
| `cocoa_util.*` | UTF-8/NSString, sheets run to completion, alerts, Auto Layout helpers, the key code -> HID table, folders, the exception guard |
| `Info.plist.in` | bundle identity `gent.cyber.em34xx`, the `.em34xx` document type, the local-network usage text, minimum macOS |
| `res/em34xx.iconset/`, `res/profile.png` | icons drawn by `tools/gen_macos_assets.py` from the em34xxw glyphs (original artwork). The application icon is a ready iconset: 16, 32 and 64 px are em34xxw's own pixel drawings without a plate, 128 px and up its 64 px drawing on the macOS plate. The document icon is a 1024 px master that `sips` scales. `make_icns.cmake` packs both into `.icns` files with `iconutil` |
| `notices.txt` | third-party notices (toml++ only: the C++ runtime and the frameworks are part of macOS), shown in About |
| `finish_bundle.cmake` | after linking: checks that the executable has every architecture in `CMAKE_OSX_ARCHITECTURES`, signs the bundle ad hoc |

TLS uses the system's own frameworks: Network.framework for the connection
and Security.framework for trust and certificate details
(`src/telnet/tls_apple.mm`, [tn5250.md](tn5250.md)). The app imports
system libraries and frameworks only (`otool -L`).

## Building

```sh
export VCPKG_ROOT=~/vcpkg
cmake --preset macos-release && cmake --build --preset macos-release
# build/macos-release/em34xx.app, arm64 + x86_64
```

`macos-release` and `macos-debug` build everything universal: the
`universal-osx` overlay triplet builds the vcpkg ports for both
architectures and macOS 11. toml++ builds with Meson, which cannot compile
for two architectures at once, so that port is built for one and a
universal build uses toml++ header-only (`TOML_HEADER_ONLY=1`). The
ordinary `debug` and `release` presets build for the Mac's own
architecture (faster, for development); their `arm64-osx`/`x64-osx`
overlays also target macOS 11. `EM34XX_FRONTEND_COCOA` (AUTO, ON, OFF)
switches the app off; it is never built elsewhere. The target is
`em34xx_app` (the SDL program already owns the name `em34xx`).

The build signs the app ad hoc so that it runs from the build folder. A
release is signed with a Developer ID by `tools/macos-release.sh`
([releasing.md](releasing.md)).

## One app, a window per terminal

On Windows a second session is a second `em34xxw.exe`. A Mac app runs
once and opens more windows, so here every window is a terminal of its
own: its own `Application` (machine, emulation thread, TN5250 bridge) and
its own profile. Several terminals run side by side in one process.

- **File > New Connection** (⌘N) and **File > Connect to Profile** (⌘O)
  ask on the window in front. The profile then opens in that window when
  it has none yet (the first window at start), otherwise in a new window,
  cascaded from the one in front. Opening a profile never replaces the
  profile of a running terminal (Windows did, after asking to save).
- A `.em34xx` file double-clicked in Finder or dropped on the Dock icon
  opens the same way, each file in its own window; several files open
  several windows. A file from outside the profiles folder is asked about
  first (below).
- A profile that is already open in a window: **Show Window** brings that
  window forward; **Open Another Session** opens a second terminal with
  the same profile (another device on the same systems).
- **File > Close** (⌘W; Close Tab in a window with tabs) or the close
  button ends that terminal only,
  after asking about its edited profile: the sessions close and its
  battery-backed RAM is written. The app keeps running without windows,
  as Mac apps do; the Dock icon, the Dock menu (New Connection, Connect to
  Profile) or the File menu opens a terminal again.
- **Quit** (⌘Q), log-out and shutdown ask about every edited profile (its
  window comes forward for the question), then end every terminal as
  Close does. A quit from outside (the Dock menu, log-out, another
  program) brings the program forward for that question; when macOS
  refuses to activate it, the Dock icon bounces. AppKit drops such a quit
  while a dialog or sheet is open (observed on macOS 26), so em34xx takes
  the quit Apple event itself: the dialog comes forward and the quit
  happens once it is closed, without throwing away what is in it. A
  log-out or shutdown is told the program has not quit yet.
- Windows can be merged into tabs (**Window > Merge All Windows**, or
  "Prefer tabs" in System Settings > Desktop & Dock); the Window menu
  lists the terminals.
- Settings and the keymap are global and apply to every terminal
  at once, as they would to every em34xxw on Windows after a restart.

Observed (2026-11-23, macOS 26.6.2, arm64, debug build): started with two
profiles on the command line, the first opened in the first window
(pub400.com:992, TLS 1.3, verified) and the second in a new window
(pub400.com:23); both reached "session connected" and showed their
sign-on screens. SIGTERM then ended both terminals and the app with exit
code 0, the NVRAM written. Checked by hand the same day: opening a profile
that is already open offers Show Window / Open Another Session, closing
with an edited profile asks to save, and Merge All Windows turns the
terminals into tabs.

Shared between the terminals of one app:

- the **battery-backed RAM file** of the model (`3477.nvram`): each
  terminal reads it when it starts and writes it when it ends, so the
  setup saved last wins, as with several em34xxw instances (hypothesis
  for a later change: a RAM file per profile);
- the **log** (`em34xx.log`), opened by the first terminal: the lines of
  all terminals go to it.

## Start-up

1. The user folder is created if needed and `settings.toml` read.
2. Profiles to open: those Finder or the Dock passes at launch, else the
   non-option arguments of the executable
   (`em34xx.app/Contents/MacOS/em34xx PROFILE.em34xx ...`; options starting
   with `-` are left to AppKit).
3. The first terminal starts as the profile that will be opened first
   describes it (from Finder or the command line, else the startup profile:
   model, CRT type, scan lines), else as a new profile would: the first
   model whose ROM images are in the ROM folder (`choose_start_model()`).
4. **ROM images**: one complete set is enough to start. The images of the
   other runnable models (IBM 3477, 3486, 3487; the last two share one
   image) may be missing: those models stay in the terminal type list of
   the profile editor, disabled (grey) and marked "(ROM images needed)",
   with **Import ROM Images…** below them.
   - A profile for a model without its images, at launch or later: an alert
     names the profile, the model and each missing file and offers
     **Import…** (the ROM dialog). Declined, the profile is not opened; at
     launch the app starts as another model that can run.
   - **First start** (no model can run): the ROM dialog opens (app-modal,
     before any window) and says that one model's images are needed;
     closing it with none ends the program.
   - Each terminal window has its own model: a profile opened in a new
     window starts that model; opened in an idle window, or with the
     terminal type changed in Connection Settings (after a confirmation),
     the emulator in that window restarts as the other model
     (`Application::set_model()`) with its own `<model>.nvram` (`<variant>.nvram` for a variant with its own firmware, e.g. `3477-FC.nvram`; docs/models.md).
   - Not verified on a Mac yet: this behaviour was written against the
     Win32 front end's (docs/frontend-win32.md, observed under Wine) and
     has only been compiled for macOS.
   - A colour 3486/3487 has its monitor alignment marked done by the model
     (a temporary stand-in, docs/bringup-3486.md); a new unit runs its self
     test twice at the first start. The setup EEPROM is kept per model
     (`<model>.eeprom` next to `<model>.nvram`).
5. The global keymap (`keymap.toml`) is checked; a broken file is reported
   and the built-in **mac** map is used ([keyboard.md](keyboard.md)).
6. The first window opens (its last frame, else the zoom size centred).
   Then: the profiles from step 2 open (the first in this window, the
   others in new windows); else the startup profile (Settings) when set
   and present; else **Connect to Profile** as a sheet on the window.
   Cancel leaves the terminal idle and not connected.

Each terminal's `Application` gets the command line em34xxw builds
(`--model`, `--rom-dir`, `--phosphor`, `--keymap`, `--nvram`,
`--unmapped log`, `--log info`, `--no-crt`), and the first one
`--log-file`. `EM34XX_LOG` replaces `info` (e.g.
`info,tn5250=debug,ui=debug`; `ui=debug` logs where each profile opens).
`EM34XX_USER_DIR` names another user folder (tests, portable use).

Connecting, Reconnect, Reboot and the CRT type changes work as in
em34xxw ("Connecting: power cycle first" and "Applying a profile's
terminal settings" in [frontend-win32.md](frontend-win32.md)).

## The user folder

```
~/Library/Application Support/em34xx/
  settings.toml        application settings (the same file as em34xxw's)
  keymap.toml          the global keymap (only once edited; else "mac")
  roms/                ROM images
  profiles/*.em34xx    connection profiles (the same format as em34xxw's)
  3477.nvram           battery-backed RAM of the terminal
  tube.burn            the wear of the tube (docs/burn-in.md)
  output/              output trays: profiles/<name>/, unsaved/ (docs/output-tray.md)
~/Library/Logs/em34xx.log   the log of the last run (Console shows it)
```

With `EM34XX_USER_DIR` the log is in that folder. Profiles and keymaps
can be copied between em34xxw and em34xx.app unchanged. `settings.toml`'s
`[window]` placement is em34xxw's; the Mac keeps each first window's frame
in its own defaults (`NSWindow` frame autosave), and `zoom` is shared.

## Menus

The menu bar has the Mac layout; Command shortcuts replace em34xxw's
Ctrl+Shift accelerators. Command never reaches the terminal, so every
other key, Control and Option included, does.

| Menu | Item | What (em34xxw equivalent) |
| --- | --- | --- |
| em34xx | About em34xx | the standard About panel: version, user folder, TLS backend, project page, notices (Help > About) |
| em34xx | Settings… (⌘,) | "Preferences…" before macOS 13; the Settings window (Edit > Settings) |
| em34xx | Keymap… | the keymap editor (Edit > Keymap) |
| em34xx | Hide, Hide Others, Show All, Services, Quit (⌘Q) | standard |
| File | New Connection… (⌘N) | (File > New Connection) |
| File | Connect to Profile… (⌘O) | the profile manager (File > Connect to Profile) |
| File | Open Recent | profiles opened or saved lately, from the system's recent documents (also in the Dock menu); one outside the profiles folder is asked about, as from the Finder; Clear Menu (none) |
| File | Close (⌘W) | ends the terminal in front; AppKit titles it Close Tab in a window with tabs (File > Exit for its window) |
| File | Save (⌘S), Save As… (⇧⌘S) | (File > Save, Save As) |
| File | Connection Settings… (⌘I) | the running profile in the editor (Edit > Connection Settings): the HIG puts document settings in File, and the Edit menu is for editing content |
| Edit | Undo, Redo, Cut, Copy, Paste, Select All | standard editing for dialog text fields; Copy, Paste and Select All also act on the terminal view; Copy Screen copies the full main display |
| View | Actual Size (⌘0), Zoom 1.5×, Zoom 2×, Zoom In (⌘+), Zoom Out (⌘-) | (View > Zoom) |
| View | Output Tray… (⇧⌘T) | the terminal's printouts (below); em34xx-qt's View > Output Tray |
| View | Burn-in > Off, Slow, Fast, Hyper, Replace CRT… | screen burn-in (docs/burn-in.md); the application's, so they work with no window open (View > Burn-in) |
| View | Show Toolbar, Customize Toolbar…, Enter Full Screen (⌃⌘F) | standard; in full screen the picture is letterboxed in black |
| Terminal | Disconnect / Reconnect (⌘D) | the session, so not in File, which the HIG keeps for documents (File > Disconnect / Reconnect) |
| Terminal | Attn, SysRq, Reset, Setup, Reboot (Power Cycle) | (Terminal menu) |
| Window | Minimize, Zoom, the terminals, Bring All to Front | standard |
| Help | em34xx Project Page (when set), Show Log in Finder | |

Commands are disabled while a sheet or dialog is up.

## Window, toolbar and status bar

- **Title**: the profile name ("em34xx" without one); **subtitle**: the
  model ("IBM 3477") and the front end's status note. An edited profile
  shows the dot in the close button instead of em34xxw's `*`; a saved
  profile is the title's proxy icon (⌘-click shows its folder).
- **Toolbar**: unified, customisable (View > Customize Toolbar), SF
  Symbols. Default items: New Connection, Profiles, Save, Disconnect /
  Reconnect (a toggle: picture, label and tooltip follow the state),
  Reboot, the terminal keys Attn, SysRq, Reset and Setup as a group of
  text buttons, Keymap. Settings is in the palette; on the Mac it lives in
  the app menu (⌘,).
- **Status bar**: "Profile: name" (with "— Edited") on the left; per
  session of the terminal an orb and a lock on the right, with the same colours, states
  and tooltips as em34xxw's (green connected, orange connecting or waiting
  on a certificate prompt, red disconnected or failed, grey not
  configured; closed lock TLS, dimmed closed lock TLS without verification,
  open lock plain telnet). Left of them, "3 new printouts" (a link-coloured
  button, hidden when nothing is unread) opens the output tray.
- **Light and dark**: the toolbar's SF Symbols are templates and the
  status bar draws its orbs and locks in system colours at paint time
  (`systemGreenColor`, `secondaryLabelColor`...), so both follow the
  appearance, switched while running included, without glyphs of their
  own (em34xxw and em34xx-qt have light and dark PNG/BMP glyphs).

## Output tray

**Status: written without a Mac (2026-12-01); compiled by CI (macos-15,
universal, no warnings). Validated by hand on a Mac before 2026-12-22
(reported by the maintainer; no details recorded).** It mirrors em34xx-qt's window (`src/frontend/qt/qt_output_tray.cpp`)
over the shared core in `src/tray` ([output-tray.md](output-tray.md)).

- Each terminal's `Application` gets `enable_output_tray()` before
  `start()`: the printer is on the port and its jobs go to the open
  profile's tray, `output/profiles/<name>/`, or `output/unsaved/` for a
  window without a saved profile (`followTray`: at the start, when a
  profile opens in the window, on Save / Save As). A session saved for the
  first time takes its printouts along (`OutputTray::move_all_to`).
- **View > Output Tray…** (⇧⌘T) or the status bar's "N new printouts"
  opens the window of the terminal in front (one per terminal, brought
  forward when open; its title names the profile, its subtitle and proxy
  icon the folder). It follows the terminal's tray when the profile
  changes, polling `OutputTray::generation()` and the preview's every
  0.25 s.
- Left, the jobs (Printed, Title, Pages, Source), newest first, unread in
  bold, several selectable; the title's tooltip adds the size. Right, the
  selected job's page, rendered on `TrayPreview`'s worker ("Rendering…",
  or "Cannot show this job: …"), scaled by `scale_page()` to the width of
  the view in device pixels and drawn 1:1 (sharp on Retina), with
  Previous / Next and "Page x of n". A job is marked read once shown.
- **Print…**: one `NSPrintOperation` for the selected jobs, oldest first,
  one sheet per page, each 300 dpi page fitted into the paper's imageable
  area (aspect kept), through the macOS print panel (preview, paper size,
  orientation, Save as PDF). The pages are held 1 bit per pixel meanwhile
  (the printer only makes toner or paper). App-modal, not a sheet.
- **Save Raw…**: a save panel named `<job id>.prn` with the job's own
  bytes (`read_job_bytes`). **Mark Read**, **Mark Unread**, **Delete**
  (also the Delete and Backspace keys in the list) and **Clear Tray…**;
  deleting asks ("Delete the selected printout?" / "Delete the N selected
  printouts?"; Cancel is the default), as does clearing. **Close** (Esc,
  ⌘W) closes the window; the terminal keeps collecting printouts.
- Fonts: preview and printing draw the LaserJet III's fonts with Courier
  New, Menlo, Times New Roman and Arial (`cocoa_printer_fonts.h`, Core
  Text; docs/output-tray.md, "Fonts"). Compiled by CI, not yet run on a
  Mac.
- Two windows on the same profile ("Open Another Session"), or two
  unsaved windows, each keep an `OutputTray` on the same folder; each
  window's list shows the other's jobs only after its own next change
  (hypothesis: the same as two em34xxw instances; not tried).

To check on the Mac (with the `output-tray` scenario of em34xx-qt's GUI
test as the model): two jobs in the unsaved tray show "2 new printouts";
the window lists them newest first in bold; selecting one previews it
("Page 1 of 1") and makes it plain; Print… shows the panel and Save as PDF
gives one page per sheet; Save Raw… writes the bytes; Delete on both asks
and empties the folder; saving the session as a profile moves the jobs to
`output/profiles/<name>/`.

## Dialogs

Dialogs that belong to a terminal are **sheets** on its window (stacked on
each other where one opens another: the profile manager's editor, the
editor's TLS Settings). The code runs each to completion
(`run_sheet()`, `run_alert()`) so it reads like em34xxw's; picture updates
and timers keep running meanwhile.

- **Connect to Profile**: the list (double-click connects); `+` (new
  profile: name, then the editor), `−` and an action menu (also the
  list's context menu): Edit…, Rename…, Duplicate (em34xxw: Copy), Move to
  Trash, Show in Finder. **Move to Trash** is not asked about: the profile
  can be put back from the Trash (em34xxw deletes, after asking).
- **Profile editor**, **TLS Settings** (Fetch runs off the main thread;
  the sheet may close first), **Printer Settings** (the selected session's
  paper and font choices, docs/output-tray.md "Fonts"; enabled for a
  session that can be the printer), **name prompt**: as em34xxw's, laid out with
  Auto Layout. The sessions are a segmented control (Session 1 ...
  Session N, one per session of the terminal) over one set of fields,
  where em34xxw has tabs. **Protocol** is a pop-up above them
  and behaves as em34xxw's (docs/frontend-win32.md, "The profile
  editor"); the segments are hidden for TWX1. **TLS Settings…** and
  **Printer Settings…** below the fields are the selected session's. This layout is untested by
  hand. An earlier one, with the pop-up among the session's fields, was
  validated on a Mac (December 2026): TWX1 chosen in the pop-up and the profile
  connected to a TWX1 controller (the 2661 card in the Local Testing Harness, docs/twinax-link.md).
- **Settings** is a window of its own, not a sheet: startup profile,
  default TLS minimum, screen burn-in, ROM Images…, the user
  folder (Show in Finder). Changes apply and are saved at once, with no OK or Cancel, as
  Mac settings windows do. There is no file association button: the
  bundle declares the `.em34xx` type (`gent.cyber.em34xx.profile`,
  conforming to plain text) and macOS registers it when the app is first
  seen.
- **ROM Images**: as em34xxw's, plus files dropped on the list are
  imported; Show in Finder for the ROM folder.
- **Keymap** and **Key Mapping**: as em34xxw's (a Layout pop-up and your
  changes); Mac key names in the capture box (Control, Option), Command is
  never captured. The default layout, and the one **Restore Defaults**
  sets, is IBM Personal Communications for Mac keyboards (`mac`: Return
  Enter, fn+Return Field Exit).
  Observed (2026-12-21, by hand, macOS 27.3 on arm64, debug build of the
  `keymap-templates` branch, a separate `EM34XX_USER_DIR`):
  - a `keymap.toml` in the earlier editors' full form (`base =
    "positional"` and the 41 rules of `mac`) opens as the Mac layout with no
    changes, and Cancel leaves the file as it was; choosing Unicomp PC/5250
    changes the line under the pop-up,
    and OK writes `base = "unicomp"` alone;
  - Restore Defaults asks first, then shows the Mac layout with no changes,
    and OK writes `base = "mac"` alone;
  - a full copy with one rule edited (Shift+Escape to Attn), one removed
    (Alt+Pause, Test) and one added (Ctrl+F1, Help) opens as the Mac layout
    with exactly those three changes, the removed key as `positional`;
    choosing Unicomp keeps them, and OK writes `base = "unicomp"` and the
    three rules, the `positional` one first.
- **Untrusted Certificate**: an alert with the certificate details and
  Stop (the default), Connect, Trust Permanently.
- **Certificate Not Valid**: a critical alert listing every error and the
  certificate, with Cancel (the default) and Connect Anyway, enabled only
  by "I understand the risk and want to connect to this server anyway".
  Never remembered.
- **Profiles from outside** the profiles folder (Finder, the Dock, the
  command line): a warning with the file, each session's host:port and
  how its certificate is checked; Cancel is the default.

The trust prompts never open over another sheet or dialog: the request
waits (orange orb) until it is gone, as in em34xxw. Disconnect, a new
connection, Close and Quit answer a waiting request with Stop.

## Picture

The emulator's display callback dispatches to the main queue (one block
in flight); the raster is fetched at most every 15 ms (a one-shot timer in
the common run-loop modes, so it also runs while a sheet is up), turned
into the tube image by `CrtRenderer` at the view's **backing pixel size**
(twice the points on a Retina screen, so the scan lines stay sharp) and
only the changed rows are redrawn. The view draws the 0xAARRGGBB buffer in
place as an sRGB `CGImage` without interpolation, black around it.
Moving to a screen with another scale re-renders.

View > Zoom sizes the window so the picture is the presented frame times
the zoom in **points** (the Windows build multiplies by DPI/96 instead),
shrunk to the screen when it does not fit; the top-left corner stays.
Manual resizing letterboxes.

## Keyboard

`keyDown:`/`keyUp:` give `NSEvent.keyCode` (`kVK_*`), turned into USB HID
usages by position (`hid_from_keycode()`); modifiers come from
`flagsChanged:` with the device-dependent bits telling left from right.

- macOS swaps the codes of the key left of 1 and the key left of Z on ISO
  keyboards; the table swaps them back (`KBGetLayoutType`).
- The Help key of Apple's extended keyboards is Insert (same position);
  keypad Clear is Num Lock; F13–F20 are F13–F20.
- Caps Lock reports each toggle once: it is sent as one press.
- Auto-repeats are dropped (the terminal does its own typematic).
- Command is never sent. Keys pressed with Command go to the menus, and
  when Command goes down every key the terminal thinks is held is
  released (macOS sends no key-up for keys released while Command is
  held). Losing the window's focus or the app's activation releases them
  too.
- No text input system: keys reach the terminal as keys, dead keys and
  input methods do not apply.
- Mac keyboards have no Right Ctrl (PCOMM's Enter, where the terminal's
  Enter key is): the default keymap is **mac**, where **Return is Enter**
  (the key used most) and the key labelled *enter* (keypad Enter,
  fn+Return on laptops) is **Field Exit**; Shift+Return is New Line.
  Observed (2026-11-23, by hand, against pub400.com): Return submits the
  sign-on screen as Enter. Keys the system keeps (Mission Control's
  Control+arrows, F11 Show Desktop when set so) do not reach the terminal;
  change them in System Settings > Keyboard or map other keys.

**Edit > Copy (Command+C), Paste (Command+V), Select All (Command+A)**
and Copy Screen reach the terminal view through the
normal responder chain. Copy Screen as Image (also in the view's contextual
menu) puts the picture as drawn on the pasteboard as PNG and TIFF: the status
row and cursor included, at the window's size, with the CRT rendering if it is
on and without the selection's highlight. Text fields keep their ordinary Paste behavior.
Forced key releases do not invoke tap actions. See
[keyboard.md](keyboard.md#clipboard-paste) for supported text, pacing and
limitations.
Observed (2026-12-22, by hand, macOS 26.6.2 on arm64, universal release
build of `b79923c`, a 3477-FC on line to OS/400 over TN5250): a copy
of the OfficeVision menu comes out as its text, and pasting into the terminal
completes in the adaptive mode, multiline paste included.

## Ending

Quit, log-out, shutdown and closing the last windows go through
`Application::request_quit()` and `finish()` for each terminal, so the
battery-backed RAM is written, with the settings and the tube's wear
(docs/burn-in.md); sudden and automatic termination are off.
SIGTERM ends the app as a quit without questions. A terminal that asks to
end (the emulator's quit request) closes its window without questions,
once any sheet or dialog on it has gone.
Observed (2026-12-22, by hand, macOS 26.6.2 on arm64): Quit with a
dialog open waits for it ("quit requested while a
dialog is open"), then ends with the NVRAM, `settings.toml` and
`tube.burn` written.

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
implemented). The terminal view forwards the host's
mouse to the terminal's. While the host's pointer is over the picture (the
raster, not the tube's border or the black around it) the terminal's
pointer follows it to the cell underneath (`PointerSink::pointer_at`; the
emulated mouse still sends only relative movement, worked out from where
the terminal's pointer is). When the host's pointer leaves the picture the
terminal's is parked in the bottom right cell of the main window, and
comes straight back from there (docs/bringup-3486.md). Left, right and
middle are passed on; a press outside the picture is not, a release always
is. A double click goes on as two presses: the terminal times its own. The
host's pointer is neither hidden nor confined.

Cocoa specifics: event locations are converted to view points and mapped
through the picture's rectangle (`_imgRect`, y up), so window size and
Retina scaling follow; a tracking area reports movement and leaving the
view (in the key window only); the middle button is `otherMouseDown` with
button number 2. A click still makes the view first responder.

Observed (2026-12-22, by hand, macOS 26.6.2 on arm64, universal release
build of `b79923c`, a 3487-HC on line to OS/400 over TN5250): with the mouse
on, the terminal reports a 348x with a pointing device and pointer button
events enabled, and Shift+drag selects text that Copy puts on the
pasteboard. Not yet tried on macOS: the pointer following the host's,
and clicks reaching the host.

## Not done / known gaps

- Written without a Mac, compiled by CI only, and not yet run by hand:
  New Connection taking the model,
  variant and tube of the terminal in front, the profile manager after
  declined ROM images at launch, and
  the exception guards on quitting, drawing and menu validation.
- Screen burn-in (docs/burn-in.md) was written without a Mac: compiled by
  CI, not yet run by hand.
- Sound: the terminal's alarm and clicker play on the default output
  through Core Audio, as the terminal's piezo (sound.md), with no sound
  code in the front end. Settings > Sound turns it off and on in every
  open terminal (`[sound] enabled` in `settings.toml`). Written without a
  Mac; observed (2026-12-22, by hand, macOS 26.6.2 on arm64, universal
  release build): the power-on alarm, the host's alarms and the Settings
  switch are all heard as expected.
- Signing with a Developer ID and notarisation are release steps
  (`tools/macos-release.sh`); CI builds are signed ad hoc only, and
  Gatekeeper refuses them on another Mac until allowed in System Settings
  > Privacy & Security.
- Not sandboxed (no Mac App Store build).
- Not yet tested by hand on macOS 11–15 or on an Intel Mac. The x86_64
  slice was run under Rosetta on macOS 26.6.2 (observed, 2026-12-22,
  universal release build of `b79923c`): the app starts, a 3487-HC goes
  on line to OS/400 over TN5250 with the mouse on, and Quit and SIGTERM
  both end it with its NVRAM and settings written.
