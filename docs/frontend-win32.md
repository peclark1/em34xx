# em34xxw: the Win32 front end

`em34xxw.exe` is the end-user build for Windows 7 and later (x86 and x64):
a GUI-subsystem program with menus, a toolbar and a status bar, connection
profiles, a ROM manager and a keymap editor. It links `em34xx_runtime` and
`em34xx_frontend_win32` only; the monitor, the GDB stub and the other
developer tools are not part of it (use `em34xx.exe` / `em34xx-headless.exe`
for those).

Sources: `src/main_win32.cpp`, `src/frontend/win32/`:

| File | What |
| --- | --- |
| `win32_frontend.*` | launch (user folder, settings, first-start ROM check, command line), the main window, picture, keyboard, profiles and connections, the TLS trust queue |
| `win32_dialogs.*` | ROM images, Settings, profile manager and editor, TLS Settings, Printer Settings, the trust prompt, the invalid-certificate prompt, Keymap, About, file association |
| `win32_dark.*` | dark mode: the app mode, the colours, the title bar, the pop-up menus, the dialog boxes |
| `win32_util.*` | UTF-8/UTF-16, DPI helpers (newer APIs loaded at run time), scan code -> HID table, message boxes, the open-file dialog, the exception guard for window and dialog procedures |
| `res/notices.txt` | third-party licence notices, embedded as RCDATA and shown in Help > About (no separate notices file ships) |
| `version.h.in` | generated `em34xxw_version.h`: version (from `project(VERSION)`) and project page (`EM34XX_HOMEPAGE_URL`, empty = "to be announced") for VERSIONINFO and About |
| `em34xxw.rc`, `resource.h` | menu, accelerators, dialog templates (`DIALOGEX`), string table, icons, toolbar bitmaps, version information, manifest; compiled by windres (MinGW) or rc.exe (MSVC), so a quote inside a string is written `""`, which both accept |
| `em34xxw.manifest` | Common Controls 6 (visual styles), DPI awareness, `supportedOS`, `asInvoker` |
| `res/` | icons and toolbar strips, drawn by `tools/gen_win32_assets.py` (original artwork); the application icon is a 3477 behind its 122-key keyboard as Windows 9x pixel art (black outline, short palette, no anti-aliasing), drawn per size (16 to 64 px; from 64 px the keyboard is drawn key by key) after photographs of the terminal, with a 256 px entry (the 64 px drawing four times over) for Explorer's large views |

Unicode (W) APIs only (`UNICODE`/`_UNICODE`); nothing newer than Windows 7
is linked: `GetDpiForWindow`, `AdjustWindowRectExForDpi`,
`SystemParametersInfoForDpi` and `EnableNonClientDpiScaling` are looked up
with `GetProcAddress` and fall back to the system DPI.

`WinMain` first takes the current directory out of the DLL search path
(`SetDllDirectoryW(L"")`), restricts later loads by name to the system
folder where the system can (`SetDefaultDllDirectories`, Windows 7 with
KB2533623 and later; looked up at run time) and ends the process on heap
corruption. No C++ exception crosses a system callback: `WinMain`, the
window procedure and every dialog procedure catch them (`win32::guarded`)
and report them in a message box; the operation is abandoned, the program
keeps running (from `WinMain`: exit code 3).

## Start-up

1. The user folder (below) is created if needed and `settings.toml` read.
2. The command line: `em34xxw [PROFILE.em34xx]`. A profile path opens and
   connects that profile once the window is up, so a file association can
   start it; a file outside the user's `profiles\` folder is confirmed
   first ("Profiles from outside", below). Anything else is reported in a
   message box.
3. The terminal starts as the profile that will be opened describes it
   (the command-line profile, else the startup profile: its model, CRT type
   and scan lines); without one, as a new profile would: the first model
   whose ROM images are in the ROM folder (`choose_start_model()`), green,
   with scan lines. The runnable models (`runnable_models()`: buildable, a
   complete ROM dump known) are the IBM 3477, 3486 and 3487; the last two
   share one image.
4. **ROM images**: one complete set is enough to start. The images of the
   other models may be missing; those models stay in the terminal type
   list, greyed, until their images are imported.
   - A profile for a model without its images: a warning names the profile,
     the model and each missing file (`54g0010.bin - system ROM ...:
     missing`) and offers to import them (the ROM dialog). Declined, the
     program starts as another model that can run, without the profile.
   - **First start** (no model can run): the ROM dialog opens before the
     main window and says that one model's images are needed; closing it
     with none ends the program.
5. The global keymap (`keymap.toml`) is checked; a broken file is reported
   and the built-in PCOMM map is used.
6. The `Application` starts with a command line built from all this
   (`--model`, `--rom-dir`, `--phosphor`, `--keymap`, `--nvram`,
   `--unmapped log`, `--log info --log-file <folder>\em34xxw.log`,
   `--no-crt`). `--unmapped log`: an access the model does not decode is
   logged and the terminal keeps running (the emulator's default, `stop`,
   is for the debugger and would leave the terminal dead). Errors from the
   start go to a message box (`Application::last_error()`).
   The environment variable `EM34XX_LOG` replaces `info` with any `--log`
   spec, e.g. `info,wsc=debug,tn5250=debug,input=debug` to see each key,
   the scan code the controller decodes and each record sent to the host
   (docs/keyboard.md, "Diagnosing input").
7. The main window opens. With a profile on the command line, that
   profile connects (below); otherwise the startup profile does when
   Settings > Startup has "Open session on startup" checked and names a
   profile that still exists (a name only: a `startup.profile` in
   settings.toml that is not a valid profile name, such as a path, is
   ignored); otherwise **Connect to Profile** (the profile
   manager) opens at once, modal over the main window and centred on it.
   Close/Cancel leaves the terminal idle and not connected.

## Connecting: power cycle first

Every way of opening a profile (New Connection..., Connect to Profile, a
profile on the command line) first applies the profile's terminal settings
(CRT type, scan lines; a CRT type the firmware or host can see rebuilds the
machine, which then powers on by itself) and then goes through
`Application::connect_after_power_cycle()`: the TN5250 sessions that run
are closed (any waiting trust request is answered Stop), the terminal is
reset as at power-on and runs its POST, and the bridge is put on the line.
While POST runs the terminal does not answer polls: the controller keeps
the station absent and probes it (`docs/twinax-bridge.md`); once the
terminal answers, it is identified and the session's screen is written, so
the sign-on screen follows POST with no manual step (observed with the
3477 ROMs against pub400.com:23, below).

Reconnecting (the Disconnect toolbar button when off line, or File >
Reconnect) and connection changes made in Edit > Connection Settings plug
the bridge back in without a power cycle: the terminal keeps running, as
when a cable is plugged back in.

**Terminal > Reboot** (and its toolbar button) power-cycles the terminal
(`Application::power_on()`). Its sessions end, as on a real host: the
controller is told, closes them and opens new ones, and the terminal comes
back on line to a new sign-on (docs/twinax-bridge.md, "Session and
terminal lifecycle"). After File > Disconnect, a reboot also dials the host
again. The controller keeps its own clock across the terminal's reset
(`TwinaxEngine` hands the host a time that never goes back).

## Dialogs

Every dialog and message box is centred on its owner (the main window, or
the dialog that opened it), kept inside that monitor's work area: a
thread-local `WH_CBT` hook (`install_dialog_centring()`) moves each
`#32770` window once, when it is first activated. The first-start ROM
dialog has no owner and stays centred on the screen (`DS_CENTER`).

## The user folder

`%APPDATA%\em34xx` (`SHGetFolderPathW(CSIDL_APPDATA)`, available on
Windows 7), or the folder named by the environment variable
`EM34XX_USER_DIR` (portable use and tests). The layout is
`config/user_dirs.hpp`, platform independent and tested with an injected
root:

```
%APPDATA%\em34xx\
  settings.toml        application settings
  keymap.toml          the global keymap (only once edited; else PCOMM)
  roms\                ROM images (the emulator's rom-dir)
  profiles\*.em34xx    connection profiles
  3477.nvram           battery-backed RAM of the terminal (its setup)
  tube.burn            the wear of the tube (docs/burn-in.md)
  output\              output trays: profiles\<name>\, unsaved\ (docs/output-tray.md)
  em34xxw.log          the log of the last run
```

The emulator core opens files by narrow name; for a user folder with
characters outside ASCII, the paths handed to it are converted to their
8.3 short form (or the ANSI code page), and ROM files are opened by UTF-8
name. The front end's own files use wide paths.

## settings.toml

Application-wide (`config/settings.hpp`); the terminal model and its
display belong to the profile. em34xx 0.1 kept `model` and `[display]`
here; they are now ignored.

```toml
[startup]
open_profile = false     # open `profile` at start (Settings > Startup)
profile = ""
[tls]
min_version = "1.2"      # default minimum for profiles that set none
[display]
burn_in = "slow"         # View > Burn-in: off, slow, fast or hyper
[sound]
enabled = true           # Settings > Sound: the terminal's alarm and clicker play
[window]
zoom = 1.0               # View > Zoom: 1.0, 1.5 or 2.0
x = 0                    # last placement (restored at start)
y = 0
width = 1099
height = 925
maximized = false
```

The TLS minimum applies at the next connect. The front ends always run the
terminal at its own speed: above 100% its timing (blink, typematic) runs
faster than the real device. An `[emulator] speed` left by an older version
is ignored and dropped at the next save; `--speed` and the monitor's `speed`
command remain for development.

Unknown keys are ignored and missing ones take defaults. Files are written
to a temporary name and renamed over the old one.

### Applying a profile's terminal settings

| Setting | Applies |
| --- | --- |
| CRT type (the phosphor of a monochrome unit) | at once, picture only (`Application::set_phosphor()`); no reset, the sessions stay up. Paper-white too: it is a tube, not another unit |
| scan lines | at once |
| terminal type (model or variant, e.g. 3487-HG -> 3487-HC) | the emulator restarts as the other unit (`Application::set_model()`): its ROM images are read, a model gets its own battery-backed RAM file (`<model>.nvram`, shared by its variants; a variant with its own firmware has `<variant>.nvram`, e.g. `3477-FC.nvram`, docs/models.md), the sessions close and new ones announce its terminal type, and the title changes. Opening a profile does it without asking; Connection Settings asks first. Without the model's ROM images the user is told which files are missing and may import them; otherwise nothing changes |

The terminal type list shows every variant of every model (docs/models.md);
the CRT type list shows the phosphors of the selected variant and is
disabled ("Colour") for a colour unit.

## Profiles (`.em34xx`)

TOML, read and written by `config/profile.*`. A profile never contains a
password.

```toml
format = 3                      # 4 when a session names a protocol other
                                # than the line's default, 5 when sessions
                                # check certificates differently (below)
model = "3477-FG"               # terminal type: a model's variant (docs/models.md)
pointing_device = "mouse"       # optional: a mouse on a 3486/3487's port ("Mouse")

[display]
phosphor = "green"              # CRT type of a monochrome variant
crt = true                      # scan-line rendering

[tls]                           # for the sessions with tls = true that
                                # do not name their own settings
verify = "fingerprint"          # "system" (verify normally), "none" (accept
                                # all certificates) or "fingerprint"
cert_sha256 = "93:71:D2:...:31:95"   # with "fingerprint"
min_version = "1.2"             # optional; absent = the settings' default

[[session]]                     # session 1: Twinax station 0 (required)
protocol = "tn5250"             # optional: how it reaches its host, an
                                # attachment id; absent = the line's
                                # default, "tn5250" or "tn3270"
host = "pub400.com"
port = 992
tls = true                      # each session with or without TLS
device_name = "QPADEV0001"      # optional DEVNAME

[[session]]                     # session 2: station 1 (optional), and so
host = "other.example"          # on, one per session of the terminal
port = 992
tls = true
cert_sha256 = "AB:CD:..."       # optional: accept only this certificate
                                # for this session
tls_verify = "fingerprint"      # optional: this session's own check, as
                                # tls.verify; cert_sha256 then goes with it
tls_min_version = "1.2"         # optional, with tls_verify; "" = the
                                # settings' default
```

Session N is the Nth `[[session]]` and Twinax station N - 1. An unused
session before a used one is written as `host = ""`. How many sessions a
profile can use, and what each can be, comes from the terminal model
(`ModelInfo::sessions`): one on the 3483 and 3472, two on the 3477, three
on the 3486/3487, five on the 3489. A used session past them is an error
("the IBM 3483 has one session: clear session 2"). Whether a session that
can be a display or the printer is one or the other is the terminal's own
setup; the profile does not say (`auto` stations, docs/twinax-bridge.md).

The TLS settings (certificate check, pinned certificate, minimum version)
belong to each session. `[tls]` holds those of the first session with TLS;
the others name theirs only where they differ. A different certificate alone
is `cert_sha256`, which every version knows. Any other difference is written
with `tls_verify` as format 5, which an older em34xx refuses: it would
connect that session with `[tls]`'s check. In an older file `[tls]` applies
to every TLS session, as it did. A session without TLS starts from the
defaults when TLS is turned on.

Every used session has the same `protocol`, one of the kinds
`profile_attachments()` offers for the terminal's line (docs/architecture.md,
"Attachments"). A kind that carries the whole cable (`twx1`) is session 1's
alone: no other session may be used, its `tls` is false, and session 1's
host and port are the controller's ("TWX1 carries the whole cable over
session 1's connection: clear session 2"). A profile written before there
were protocols has none and connects as before.

A profile becomes the connection configuration through
`profile_connect_config()`. With `twx1`, the attachment and the
controller's host and port; with the default, the TN5250 bridge on the line, one station
per used session, `[tn5250]` from session 1 and its TLS settings, and for
each further session a station with its own `host`/`port` when it differs,
its own `tls` on or off, `tls_verify`, `tls_cert_sha256` and TLS versions
(`StationConfig`
overrides, also accepted in `[[twinax.station]]` of the TOML
configuration; `tls = false` there also drops `[tn5250]`'s pinned
certificate and CA file for that station, and a station's `tls_verify` its
pinned certificate).

Format 1 (em34xx 0.1) had one `tls.enabled` for both sessions and no
`[display]`; such files still load (each session takes `tls.enabled`, the
display its defaults) and are saved as format 2. em34xx 0.1 refuses
format 2 ("written by a newer em34xx").

Names are file names in `profiles\` (characters Windows forbids and
reserved device names are refused). A newer `format` is refused with a
message.

### Profiles from outside

A profile carries its own TLS settings, so a file from someone else can
turn verification off or pin its sender's certificate. When the profile
named on the command line (a double-clicked `.em34xx` file) is not in the
user's own `profiles\` folder (`win32::file_in_folder()`: the same
directory on disk, whatever the spelling of the path), em34xxw asks before
it connects: the file, each session's host:port and how its certificate is
checked ("TLS off", "TLS, verified", "TLS, only the certificate with
SHA-256 ...", "TLS, certificate NOT VERIFIED"), default button No. No
leaves the terminal idle and not connected. The profile manager and the
startup profile only open files in `profiles\` and do not ask.

## Menus and toolbar

| Menu | Item | Toolbar | What |
| --- | --- | --- | --- |
| File | New Connection... (Ctrl+Shift+N) | yes | the profile editor for a new, unsaved profile; connecting makes the title "Untitled Profile*" |
| File | Connect to Profile... (Ctrl+Shift+O) | yes | the profile manager: the profiles in `profiles\` with Connect, New..., Edit..., Rename..., Copy, Delete; also shown at start without a command-line profile |
| File | Save (Ctrl+Shift+S) | yes | save the current profile; on an untitled one, Save As |
| File | Save As... | | save under a new name in `profiles\` |
| File | Disconnect / Reconnect (Ctrl+Shift+D) | yes (a toggle) | on line: take the TN5250 bridge off the line; off line: reconnect the current profile without a power cycle. The button's picture and tooltip follow the state |
| File | Exit | | asks to save an unsaved or changed profile |
| Edit | Copy (Ctrl+Shift+C) | | copy selection, or the full main display if none |
| Edit | Paste (Ctrl+Shift+V) | | type clipboard text at the terminal cursor |
| Edit | Copy Screen | | copy the full main display |
| Edit | Copy Screen as Image | | the picture as drawn, as a bitmap (`CF_DIB`): status row and cursor included, at the window's size, with the CRT rendering if it is on, without the selection's highlight. Also in the screen's context menu |
| Edit | Select All (Ctrl+Shift+A) | | select all main display cells |
| Edit | Connection Settings... (Ctrl+Shift+E) | | the running profile in the editor (OK, Cancel). A change marks the profile modified (`*`; saved with Save, asked about on exit or when another profile is opened) and applies at once: the CRT type and scan lines as in "Applying a profile's terminal settings", connection changes (hosts, ports, devices, TLS) by reconnecting with the terminal running. Without a profile it is New Connection |
| Edit | Keymap... | yes | the keymap editor |
| Edit | Settings... | yes | startup profile, default TLS minimum, screen burn-in, the terminal's sound, ROM images, file association |
| View | Zoom > 1x / 1.5x / 2x, Zoom In, Zoom Out | | radio items, and the next level up or down; the picture area becomes the presented frame times the zoom times the DPI scale (shrunk to the work area if it does not fit); manual resizing stays possible and choosing a zoom snaps back. Saved in settings.toml |
| View | Output Tray... (Ctrl+Shift+T) | | the Output Tray window (below) |
| View | Burn-in > Off / Slow / Fast / Hyper, Replace CRT... | | screen burn-in (docs/burn-in.md): radio items for the speed, saved in settings.toml; Replace CRT asks, then starts a new tube |
| Terminal | Attn, SysRq, Reset, Setup | yes (text buttons) | press the terminal's own key through the keyboard model (`Machine::terminal_key()`, set-3 position with the Shift/Alt its legend needs), so the firmware and the controller see the real key |
| Terminal | Reboot (Power Cycle) | yes | switch the terminal off and on; its sessions end and it comes back to a new sign-on (see "Connecting") |
| Help | Show Log File, Open User Folder | | Explorer on the user folder, with `em34xxw.log` selected for the first |
| Help | About... | | version, user folder, TLS backend, project page, third-party notices |

The window title is `<profile>[*] - IBM 3477 - em34xx`; `*` marks a
profile that differs from its file (or was never saved).

The status bar shows `Profile: <name>[*]` on the left; "3 new printouts"
when the output tray has unread jobs (a click opens the tray; its width
is the text's, none without it); and, on the right, per session of the terminal (the profile's model, or the running one
without a profile) an orb and a lock (glyphs from `tools/gen_win32_assets.py`,
`res/status*.bmp`, sized for the DPI):

| Orb | Session |
| --- | --- |
| green | connected |
| orange | connecting or negotiating, or waiting on the certificate prompt |
| red | disconnected, closed or failed (the bridge retries unless the user stopped it) |
| grey | not configured in the profile |

The lock is closed for a session with TLS, a dimmed closed lock for TLS
with "Accept all certificates" (encrypted, the server not verified) and
open for plain telnet (dimmed for a session that is not configured).
Hovering an orb or lock
shows the host:port, the state with the last error, and the TLS state
(verified, trusted certificate, not verified, accepted once, or
"certificate NOT VALID (accepted for this connection)" for a session the
user let through the invalid-certificate prompt).

Accelerators use Ctrl+Shift only; every other key belongs to the terminal.

## Output tray

[output-tray.md](output-tray.md): em34xxw puts the printer on the
terminal's port (`Application::enable_output_tray()` before `start()`)
and keeps its jobs in the open profile's tray, or the unsaved session's
(`output\unsaved\`) until it is saved: the first save moves its printouts
along (`OutputTray::move_all_to`). The tray follows the profile at start,
New Connection, opening a profile and Save / Save As.

View > Output Tray (`win32_output_tray.cpp`, template `IDD_OUTPUT_TRAY`)
is a modeless, resizable window beside the terminal (on its right when
the monitor has room, else on its left; one instance, raised when open;
its own window class, so the dialog centring hook leaves it alone). The
message loop runs `IsDialogMessage` for it (Tab, mnemonics, Escape
closes). It polls `OutputTray::generation()` and
`TrayPreview::generation()` every 250 ms and follows
`Application::output_tray()` when the profile changes (the title names
the tray's folder).

- The list (report view, several selectable, Ctrl+A): Printed, Title,
  Pages, Source, newest first; unread jobs in bold (`NM_CUSTOMDRAW`,
  `CDRF_NEWFONT`); a tooltip with the title and size.
- The preview: the selected job's page, rendered by `TrayPreview` on its
  worker thread ("Rendering...", or "Cannot show this job: ..."), scaled
  to the pane's width (`scale_page`) and drawn as an 8-bit grey DIB;
  taller pages scroll (scroll bar, wheel, arrow and page keys after a
  click). < Previous / Next > and "Page x of n". A job is marked read once
  shown.
- Print... (`PrintDlgW`; the last printer choice is kept while the window
  is open): the selected jobs, oldest first, in one document; each 300 dpi
  page is drawn with `StretchDIBits` (halftone) to fit the printable area
  (`HORZRES` x `VERTRES`), aspect kept. Save Raw... (`GetSaveFileNameW`,
  `<id>.prn`): the job's bytes without the setup. Mark Read, Mark Unread,
  Delete (also the Delete key; asks "Delete the selected printout?" /
  "Delete the N selected printouts?"), Clear Tray... (asks), Close.
- Fonts: preview and printing draw the LaserJet III's fonts with Courier
  New, Lucida Console, Times New Roman and Arial
  (`win32_printer_fonts.hpp`, GDI; docs/output-tray.md, "Fonts").

## The profile editor and TLS Settings

The editor has the terminal type (a combo box filled from
`runnable_models()`; a model whose ROM images are not in the ROM folder is
drawn grey and reads "IBM 3477 (ROM images needed)", and choosing it names
the missing files and offers to import them, going back to the previous
choice when they are still missing), one tab per session of the terminal
(Session 1 ... Session N; host, port, optional device name and
**Use TLS**, which also swaps the session's conventional port, 23 and 992; every
session but the first may stay empty; choosing another terminal type
changes the tabs, and a used session past the terminal's keeps its tab so
that it can be cleared), the
CRT type and scan lines. Each session tab has its own **TLS Settings...**,
enabled while its **Use TLS** is ticked, and **Printer Settings...**,
enabled when the session can be the printer (the listing paper and
the host fonts, docs/output-tray.md "Fonts"; the LaserJet faces' rows are
hidden on a unit without a LaserJet and the dialog shrinks).

**Protocol** stands above the session tabs, since the whole terminal has one.
It lists the attachment kinds for the terminal's line
(`profile_attachments()`: TN5250 and TWX1 on a 5250, TN3270 on a 3270), the
line's default first. The fields are the ones the kind uses. TWX1 carries
the whole cable, so it has no session tabs: one host and port, and one set
of printer settings. A terminal type of the other line puts the profile
back on that line's default.

Validated by hand by the maintainer on Windows 11 (2026-12-28, MinGW x64
build): the layout with TN5250 and TWX1, and a TWX1 profile made in the
editor. Two TLS sessions with different settings were not tried against hosts.

The TLS Settings choices, for the one session:

- *Verify normally*: the Windows certificate store and the host name.
- *Accept all certificates* (insecure).
- *Accept only the certificate with this SHA-256 hash*, with **Fetch**:
  it connects to the session's host and port on a worker thread
  (`tls_fetch_certificate()`), shows subject, issuer, validity, the
  fingerprint, whether it verifies, a `NOT VALID:` line per validity error
  (expired, not yet valid, revoked) and the revocation status, and fills in
  the hash. A hash does not settle a validity error: connecting to such a
  certificate still asks every time (below). The dialog
  can close while a fetch runs; the result is then dropped.
- *Minimum version*: Default (the settings' value) or SSL 3.0 ... TLS 1.3
  (SChannel offers up to TLS 1.2).

## The TLS trust prompt

When TLS is on and a certificate is refused (not trusted, wrong name,
or not the pinned one), the session's I/O thread asks the front
end through the trust hook (`docs/tn5250.md`, "Asking the user"). The
request is queued and the thread waits; the window shows **Untrusted
Certificate** with the reason and the certificate (subject, issuer, valid
from/until, SHA-256), and three answers:

- **Stop**: the connection is refused and that station's session is held
  (no reconnect loop into the same question).
- **Connect**: this connection only; the profile is unchanged. Reconnects
  of the same connection do not ask again; a new Connect does.
- **Trust Permanently**: the fingerprint goes into the profile
  (`profile_trust_certificate()`: fingerprint mode for that session and
  the other TLS sessions on the same host and port). A saved profile
  is saved at once; an untitled one keeps it in memory and is marked `*`.

The prompt never opens over another dialog or message box: while one is up
the request stays queued (the session's orb stays orange) and the prompt
follows once it has closed.

Disconnect, a new connection and Exit answer any waiting request with Stop
first, and while the old sessions are being closed a new request is
refused at once (`TrustQueue::begin_drain()`), so no session thread is
blocked on a prompt when it is joined.

## The invalid-certificate prompt

A certificate that is expired, not yet valid or revoked
(`TlsTrustProblem::Invalid`; `docs/tn5250.md`, "Validity and revocation")
gets a different dialog, **Certificate Not Valid** (`IDD_CERT_INVALID`,
`certificate_invalid_dialog()`), instead of the trust prompt, whether or
not the certificate is trusted or pinned:

- a warning icon and the headline: the certificate of host:port (session
  n) is not valid;
- *What is wrong with the certificate*: every error, one per line, as the
  TLS backend worded it (with Windows' code), followed by the trust or pin
  failure when there is one as well;
- *The certificate the server sent*: subject, issuer, valid from/until,
  SHA-256, verification, validity and revocation lines;
- an unticked **I understand the risk and want to connect to this server
  anyway**, which enables **Connect Anyway**; **Cancel** is the default
  button. Esc and closing the dialog are Cancel.

There is no "trust permanently" here, and nothing is written to the
profile. Every connection attempt of every session asks again, the
bridge's automatic reconnects included (`TlsTrustBroker` does not remember
these answers). Cancel holds the session, like Stop. The prompt goes
through the same queue as the trust prompt, so the deferral behind another
dialog, the orange orb ("the certificate is not valid: waiting for your
answer"), the ten-minute limit and the drain on disconnect apply
unchanged. A session connected this way says so in its tooltip until the
next Connect; a certificate renewed during an automatic reconnect does not
clear that text (known gap).

## End of the Windows session

On `WM_QUERYENDSESSION` an unsaved or changed profile is asked about, as on
exit, and Cancel refuses the end of the session; on `WM_ENDSESSION` the terminal's
battery-backed RAM and setup EEPROM are written at once
(`Application::flush_persistent_state()`) with the tube's wear
(docs/burn-in.md), the window placement and the settings, since
the process may be ended without a clean exit.

## Picture

The emulator's display callback posts `WM_APP` to the window (one message
in flight); the raster is fetched under the machine lock at most every
15 ms (a one-shot timer covers the rest), turned into the tube image by the
shared `CrtRenderer` at the picture area's pixel size, and only the rows
that changed are invalidated. `WM_PAINT` copies it with `SetDIBitsToDevice`
(top-down 32-bit DIB) and paints the borders black. The toolbar's
transparent background is painted by the main window.

## Keyboard

`WM_KEYDOWN`/`WM_KEYUP`/`WM_SYSKEYDOWN`/`WM_SYSKEYUP` become USB HID usages
from the scan code (lParam bits 16-23) and the extended bit 24
(`hid_from_key_message()`; Pause and Num Lock, which share scan code 45,
by virtual key). Auto-repeats (bit 30) are dropped: the terminal does its
own typematic. AltGr's fake Left Ctrl (same time stamp as the Right Alt)
is dropped. Keys go to the main window without `TranslateMessage`, so Alt
and F10 reach the terminal and do not open the menu; the menu stays
available by mouse, and Alt+F4 still closes the window. Losing the focus
releases every key the terminal thinks is held without invoking tap
actions such as Enter or Reset.

**Edit > Paste (Ctrl+Shift+V)** is handled only by the terminal window,
not by the desktop or the application's other text controls. See
[keyboard.md](keyboard.md#clipboard-paste) for supported text, pacing and
limitations.

## Keymap editor

Edit > Keymap shows the global keymap from `keymap.toml`: a **Layout**
choice and, under it, **your changes**. The layout is the file's `base`,
one of the built-in keymaps (`keymap_layout_choices()`: IBM Personal
Communications, its Mac keyboard version, Unicomp PC/5250, tn5250,
Positional; docs/keyboard.md); the line under it says what that layout does
(`keymap_base_text()`). Without `keymap.toml` the layout is IBM Personal
Communications with no changes. The list holds only the file's own rules,
which take precedence over the layout's: changing the layout keeps them.
Add/Edit open the mapping dialog: click the capture box and press the key
with its modifiers, or pick the key from the list; the terminal key is a
name from `terminal_function_names()` (or `0x5A`, `none`, `positional`);
keyboard type and tap are optional. Remove, and **Restore Defaults** (IBM
Personal Communications, no changes; after a question). OK writes
`keymap.toml` (`keymap_file_to_toml()`) and applies it at once
(`Machine::set_keymap()`).

A `keymap.toml` that spells out a built-in keymap in full, as the editor
wrote it before layouts (base `positional` and every rule of the map,
perhaps with some edited, added or removed), is shown as that layout plus
the rules that differ from it (`simplify_keymap_file()`). It is converted
only where every key does the same as before, and only if fewer rules are
left; OK writes it in the short form.

Observed (2026-12-18, Windows 11 IoT in a VM, x64 MinGW release build, a
separate `EM34XX_USER_DIR`): a full PCOMM copy as the earlier editor wrote it
opens as IBM Personal Communications with no changes, and Cancel leaves the
file as it was; a copy with one rule edited, one removed and one added opens
as PCOMM with those three changes (the removed key as `positional`);
choosing Unicomp PC/5250 keeps them and changes the line under the layout,
and OK writes `base = "unicomp"` and the three rules; reopened, the editor
shows them as saved; Restore Defaults asks, then shows PCOMM with no
changes, and OK writes `base = "pcomm"` alone.

## DPI

The manifest declares `dpiAware` `true/pm` and `dpiAwareness`
`PerMonitorV2, PerMonitor`: Windows 7/8 run system aware, 8.1 per monitor,
Windows 10 1703+ per monitor v2 (dialogs and the non-client area scale
automatically). The toolbar strip is picked by DPI (16 px below 120 dpi,
24 px below 168, else 32 px), the bars get a font for the DPI, zoom sizes
are multiplied by DPI/96, and `WM_DPICHANGED` applies the suggested
rectangle and rebuilds the toolbar images.

## Dark mode

em34xxw follows Windows' app mode (Settings > Personalization > Colors,
"Choose your default app mode"; the `AppsUseLightTheme` value under
`HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize`),
at start and when it changes (`WM_SETTINGCHANGE` "ImmersiveColorSet",
`WM_THEMECHANGED`, `WM_SYSCOLORCHANGE`). The helpers, the colours and
the dialogs' part are in `win32_dark.*`. Dark, with documented calls:

- the title bar dark (`DwmSetWindowAttribute`,
  `DWMWA_USE_IMMERSIVE_DARK_MODE`, 20 from Windows 10 20H1; looked up at
  run time; on 1903 to 1909, which refuse 20, the same switch is the
  undocumented attribute 19);
- the toolbar on the bars' dark grey, its hot and pressed buttons and its
  text custom-drawn (`NM_CUSTOMDRAW`: the background filled at
  `CDDS_PREERASE` and `CDDS_PREPAINT`, the items with
  `TBCDRF_USECDCOLORS`), and the dark glyph strips
  (`res/toolbar<n>-dark.bmp`: light outlines; tools/gen_win32_assets.py
  `for_dark`). The main window clips its children (`WS_CLIPCHILDREN`), so
  its own `WM_ERASEBKGND` never paints under the bar: the toolbar's
  background has to be filled in the toolbar's own drawing;
- the status bar painted whole by em34xxw (a subclass, `SetWindowSubclass`,
  takes `WM_PAINT` and `WM_ERASEBKGND` while dark): the dark background,
  the parts' texts in a light colour, the dividers after the profile name
  and the printout note, the dark lock glyphs (`res/status<n>-dark.bmp`;
  the orbs are the same drawings) and a size grip of dots. The control
  stays themed and keeps its texts (a screen reader finds them, light or
  dark) and its size grip's hit test. Neither kind of status bar can be
  made dark by its own means: a themed one ignores `SB_SETBKCOLOR`, and an
  unthemed one draws its size grip on a light square;
- the toolbar without its etched top line (`CCS_NODIVIDER`), which would
  draw light; and on a switch while shown, a frame change so the caption
  is drawn again.

Windows documents no dark mode for menus and dialog boxes. em34xxw makes
them dark as Windows' own programs and other Win32 programs (Notepad++
among them) do, with undocumented means, each looked up or used only
where it exists, so that a Windows without it is left as it was:

- the pop-up menus (the menu bar's and context menus): `uxtheme.dll`
  ordinals 135 (`SetPreferredAppMode`, ForceDark or Default) and 136
  (`FlushMenuThemes`), looked up only from Windows 10 1903 (build 18362):
  on 1809, 135 is `AllowDarkModeForApp`, and before it the ordinals may be
  other functions;
- the menu bar drawn by the main window: `WM_UAHDRAWMENU` (0x91, the bar's
  background) and `WM_UAHDRAWMENUITEM` (0x92, an item: its text with the
  theme's menu font, `DrawThemeTextEx`), which `DefWindowProc` sends
  before drawing the bar itself; and the light line Windows draws under
  the bar, outside both bar and client area, painted over after
  `WM_NCPAINT` and `WM_NCACTIVATE`;
- every dialog box (all of them run through `guarded_dialog`, which calls
  `dark_dialog_before` and `dark_dialog_after` around the dialog's own
  procedure), and a dialog inside one (the profile editor's session page):
  the dark title bar; the background and the fields' colours from
  `WM_CTLCOLOR*`; push buttons, list boxes and list views with the
  `DarkMode_Explorer` theme, edit and combo boxes with `DarkMode_CFD` (a
  combo box's drop-down list, a window of the desktop rather than of the
  dialog, found through `GetComboBoxInfo`, with `DarkMode_Explorer`), a
  list view's header with `DarkMode_ItemsView` and its text made light
  through the header's `NM_CUSTOMDRAW`. What those themes leave
  light is drawn by em34xxw: check boxes, radio buttons and group boxes
  (subclassed; a themed button draws its text black whatever
  `WM_CTLCOLORSTATIC` says), the tab control (subclassed; no dark theme
  has tabs; these and the check boxes drawn in a buffer, `BeginBufferedPaint`,
  and again only when their state changes), a disabled push button (`NM_CUSTOMDRAW`: the theme dims its
  text so little that it reads as enabled), the sunken border of a list
  box or list view (after `WM_NCPAINT`), and the owner-drawn terminal
  list of the profile editor. A tab's page loses the tab texture
  (`EnableThemeDialogTexture`) while dark. A dialog follows a switch of
  the app mode while it is open.

The toolbar's and the status bar's tooltips take the tooltip's dark
theme (`DarkMode_Explorer`). Message boxes, the system's own dialogs
(open file, print) and the output tray's preview of the paper stay light. High contrast is
never dark here: its own colours apply. Its bars take the glyphs drawn
for dark bars when its face colour (`COLOR_BTNFACE`) is dark (Aquatic,
Dusk, Night sky), the light ones otherwise (Desert), on any Windows. Before Windows 10 1903 (build
18362) em34xxw does not read the setting at all. 1607 brought the app mode
and 1809 the controls' dark themes, but on 1809 ordinal 135 is
`AllowDarkModeForApp`, which is thought to need undocumented calls per
window as well before a pop-up menu turns dark (hypothesis, from review;
not tried, as there is no 1809 test machine). Rather than dark bars and
dialogs among light menus, em34xxw stays light before 1903, Windows 10
LTSC 2019 (1809) included (`VerifyVersionInfoW`; the manifest
declares Windows 10, so the real version is seen), whatever the registry
holds.

## File association

Settings > "Open .em34xx files with em34xxw..." asks first, then writes
per-user keys (never automatically, never for all users):

```
HKCU\Software\Classes\.em34xx                         = em34xx.Profile
HKCU\Software\Classes\em34xx.Profile                  = em34xx connection profile
HKCU\Software\Classes\em34xx.Profile\DefaultIcon      = "<exe>",-2
HKCU\Software\Classes\em34xx.Profile\shell\open\command = "<exe>" "%1"
```

## Testing (wine)

Tests never touch the user's desktop or `~/.wine`: a private `Xvfb`, a
`WINEPREFIX` in a scratch folder, `wine explorer /desktop=...` for window
decorations. In that virtual desktop wine stacks popups below the main
window in X, so screenshots capture each em34xxw window (`xwd -id`) and
composite them. Observed (November 2026, wine 9.0, x86 and x64 builds):

- Models and ROMs (November 2026, wine 9.0, x86): with only `54g0010.bin`
  the program starts as an IBM 3486 and the editor greys "IBM 3477 (ROM
  images needed)"; choosing it names both 3477 files and, declined, goes
  back; with no ROMs the ROM dialog asks for one model's images; a 3487
  profile on the command line without its image is named with the file;
  connecting a 3487 profile from a running 3477 restarts as the 3487
  (terminal type `IBM-5251-11`).
- First start without ROMs: the ROM dialog; importing renamed dumps stores
  them under the expected names (recognised by SHA-256); the 3477 then
  boots (Offline Setup with a blank NVRAM, the on-line screen with a
  configured one).
- Ad-hoc Connect to pub400.com:23: "Untitled Profile*", sign-on screen,
  typing reaches the field; Save As writes `profiles\PUB400.em34xx`; the
  profile manager's Copy, Rename and Delete; a profile path on the command
  line connects at start; closing asks to save an untitled profile.
- TLS: pub400.com:992 verifies (no prompt). A local self-signed
  `openssl s_server`: Fetch shows the certificate and fills the hash; the
  trust prompt shows the SChannel reason (`CERT_E_UNTRUSTEDROOT`); Trust
  Permanently writes fingerprint mode; the pinned profile then connects
  without asking; Stop holds the session.
- Keymap: key capture (Ctrl+F5), saved `keymap.toml`.
- View > Zoom at 96 dpi: picture 1091x818, 1637x1227, 2182x1636; at
  144 dpi, 1x gives 1637x1227 and the 24 px toolbar; dialogs scale.
- The file association, in the wine prefix's registry only.
- Start-up (x64, wine 9.0, Xvfb 1280x1000, main window at 180,60): without
  a profile, Connect to Profile opens centred on the main window (dialog
  centre = window centre) and the main window is disabled (its menu does
  not open); Connect on PUB400 (pub400.com:23) shows the POST test
  pattern, then the sign-on screen. A profile on the command line skips
  the dialog and connects (POST, then sign-on).
- Settings, green -> amber: the picture turns amber at once, the same
  session (same QPADEVxxxx) stays. Amber -> colour: the question (centred
  on the main window); Yes rebuilds (POST in colour), reconnects as
  `IBM-3477-FC` and shows the sign-on screen in colour.

- Output tray (December 2026, wine 9.0, x86, two jobs seeded in
  `output\unsaved\`): "2 new printouts" in the status bar, a click opens
  the window beside the terminal, as does Ctrl+Shift+T; the list newest
  first; selecting a job previews it ("Page 1 of 2", Next shows page 2,
  the wheel scrolls the page) and marks it read ("1 new printout", `unread
  = false` in job.toml); Save Raw writes the job's bytes; Shift+click both
  and Delete asks "Delete the 2 selected printouts?", Yes empties the list
  and the folder. New Connection, then Save As moves the unsaved tray's
  job to `output\profiles\<name>\` and the open window follows (its title
  names the new folder). Observed: wine's list view does not draw the
  unread rows bold (it sends the custom-draw notification and ignores
  `CDRF_NEWFONT`); not tested: bold rows on Windows, printing (no printer
  in the wine prefix).

Not tested: the invalid-certificate prompt (built for x86 and x64, not yet
run; its decision path is covered by `tests/test_tn5250_tls.cpp` and the
SChannel classification by `tn5250-probe.exe` under wine), real Windows 7/10/11, `WM_DPICHANGED` between monitors, a
non-ASCII user folder. Clipboard: Copy and Paste were tried by hand on
Windows before paste pacing waited for the controller's acceptance and
before copy from 3270 sessions; neither of those is tested here.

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
implemented). The window forwards the host's mouse to
the terminal's. While the host's pointer is over the picture (the
raster, not the tube's border or the black around it) the terminal's
pointer follows it to the cell underneath (`PointerSink::pointer_at`; the
emulated mouse still sends only relative movement, worked out from where
the terminal's pointer is). When the host's pointer leaves the picture the
terminal's is parked in the bottom right cell of the main window, and
comes straight back from there (docs/bringup-3486.md). Left, right and
middle are passed on; a press outside the picture is not, a release always
is. A double click goes on as two presses: the terminal times its own. The
host's pointer is neither hidden nor confined.

Win32 specifics: positions are client-area pixels mapped through the
picture's rectangle (`img_rect_`), so window size and DPI scaling follow;
`TrackMouseEvent` reports leaving the window, and the window captures the
mouse while a button is down so the release arrives (a lost capture
releases the buttons). The window class has no `CS_DBLCLKS`.

Not yet tried: any of it on Windows (written on Linux, not compiled there).

## Sound

The terminal's alarm and clicker play on the default audio output
(WASAPI, or DirectSound or WinMM where it is missing), as the terminal's
piezo (sound.md); the front end has no sound code of its own. Settings >
Sound > "Enable sound" turns it off and on at once; it is kept in
`settings.toml` (`[sound] enabled`) and passed to the Application as
`--no-sound` at start. Validated by hand by the maintainer on Windows 11
(x64 MinGW release, 3477 on line to an IBM i): the POST chirp, the alarm,
the clicker, Setup's alarm and clicker volumes Off to High, and the
switch.

## Known gaps

- A colour 3486/3487 has its monitor alignment marked done by the model
  (a temporary stand-in, docs/bringup-3486.md); a new unit runs its self
  test twice at the first start. The setup EEPROM is kept per model
  (`<model>.eeprom` next to `<model>.nvram`).
- Printer sessions are not offered (the bridge has only a placeholder).
- No per-profile keymap (by design: one global keymap).

## Version and notices

The version comes from `project(em34xx VERSION ...)` in CMakeLists.txt and
appears in the VERSIONINFO resource and Help > About (major.minor). Set the
project page with `-DEM34XX_HOMEPAGE_URL=https://...`; About then shows it as
a link, which opens in the default browser.

`res/notices.txt` holds the licence notices of the third-party code linked
into em34xxw (toml++, the mingw-w64 runtime, winpthreads, the GCC runtime).
No separate notices file is shipped; the About dialog is where they are
displayed. Update the file when a dependency is added to the Win32 build
(`x86_64-w64-mingw32-objdump -p` lists the DLLs; static libraries come from
`vcpkg_installed/<triplet>/share/<port>/copyright`).
