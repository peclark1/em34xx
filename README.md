# em34xx

IBM 34xx Display Station Emulator: em34xx emulates IBM InfoWindow
terminals and runs the terminal's own firmware:

- **5250 Twinax** terminals (3477, 3486, 3487) connect to an IBM i host over
  TN5250.
- **3270 coax** terminals (3472, 3483) connect to a mainframe or any TN3270
  server over TN3270 or TN3270E. A built-in coax controller stands in for
  the 3174. The status line reads `TN3270`, or `TN3270E` and the LU name
  when TN3270E is negotiated.

The 3270 models are new in v0.4 and still in bring-up: they boot, save
their setup, connect, and take keyboard input, but have no printer session
yet (tentatively planned for v0.6; v0.5 prints from the 5250 terminals). What is known and what is
still a hypothesis for each model is in `docs/bringup-*.md`;
[docs/models.md](docs/models.md) lists the models and variants.

![em34xxw showing an IBM i sign-on screen](docs/images/em34xxw.png)

## Download

Windows builds (`em34xxw.exe`, Windows 7 and later) and macOS builds
(`em34xx.app`, macOS 11 and later, Apple silicon and Intel) are on the
[releases page](https://github.com/cyberdotgent/em34xx/releases). On Linux
and FreeBSD, build em34xx-qt, the Qt 6 GUI, from source (see
[Building](#building)).

## ROMs

ROM images are not included. Dump them from your own terminal. On first
start, em34xxw, em34xx.app or em34xx-qt asks for them and checks them by
SHA-256; the expected files are listed in [roms/ROMS.md](roms/ROMS.md). The
emulator contains no code or data from the ROMs.

## Using em34xxw

- **File > New Connection** connects to a host. **File > Connect to
  Profile** opens a saved profile.
- A profile holds the terminal type, the CRT type and one session per
  session of the terminal (two on the 3477, three on the 3486/3487, one on
  a 3270 terminal), each with or without TLS. The terminal list puts the 3270 models first, then the 5250 ones.
  **Edit > Connection Settings** changes the running profile.
- A session's **device name** is sent as the TN5250 device name (DEVNAME)
  or, on a 3270 terminal, as the LU name requested with TN3270E. Without
  one, the server assigns it.
- The toolbar has Disconnect/Reconnect, Reboot, Attn, SysRq, Reset and Setup.
- The status bar shows each session's state and TLS lock.
- **View > Output Tray** keeps what a printer session printed, per
  profile: a preview, and printing through the system's print dialog
  (which can also save a PDF). **Printer Settings** in the connection
  settings sets a printer session's paper (plain, green bar or blue bar
  listing paper under Proprinter output) and fonts.

Settings, ROMs, profiles and the keymap live in `%APPDATA%\em34xx`. More in
[docs/frontend-win32.md](docs/frontend-win32.md).

On macOS, em34xx.app works the same with Mac conventions: Command
shortcuts, Settings in the app menu, and a window per terminal (every
profile you open gets its own window; several run side by side). Its
files live in `~/Library/Application Support/em34xx`; Mac keyboards have
no Right Ctrl (PCOMM's Enter), so Return is the 5250 Enter and fn+Return
(keypad Enter) is Field Exit. More in
[docs/frontend-cocoa.md](docs/frontend-cocoa.md).

On Linux and FreeBSD, em34xx-qt is the Qt 6 GUI, with em34xxw's functions
and layout: connection profiles, the ROM manager, the keymap editor, the TLS
trust prompts, screen burn-in and the session status. Its files live in
`~/.local/share/em34xx` (`$XDG_DATA_HOME/em34xx`); `em34xx-qt PROFILE.em34xx`
opens a profile at start. More in [docs/frontend-qt.md](docs/frontend-qt.md).

## Building

You need CMake 3.21 or later, Ninja, a C++17 compiler and
[vcpkg](https://vcpkg.io). TLS uses the system OpenSSL on Linux, SChannel
on Windows and Network.framework on macOS.

On Linux SDL is built against the system X11 and Wayland development
packages, and needs libdecor's (`libdecor-devel` on Fedora, `libdecor-0-dev`
on Debian and Ubuntu) to give the window a title bar and border on GNOME
Wayland; CI's package list in `.github/workflows/ci.yml` is the full set.

On Linux and FreeBSD, em34xx-qt is built when the system's Qt 6 development
package is present (`qt6-qtbase-devel` on Fedora, `qt6-base-dev` on Debian
and Ubuntu).

```sh
export VCPKG_ROOT=~/vcpkg
cmake --preset release && cmake --build --preset release
```

Windows binaries are cross-built on Linux with MinGW-w64:

```sh
cmake --preset mingw-x64-release && cmake --build --preset mingw-x64-release
```

Use `mingw-x86-release` for 32-bit.

Visual Studio 2026 builds with the same `debug` and `release` presets: open
the folder in Visual Studio, or run them from a developer shell, with
`VCPKG_ROOT` set. CI builds the `release` preset this way, warnings as
errors, and runs the fast tests. The Windows 7 release builds are the
MinGW-w64 ones.

On a Mac, `macos-release` builds everything, em34xx.app included, as
universal binaries (arm64 + x86_64); `release` builds for the Mac's own
architecture only:

```sh
cmake --preset macos-release && cmake --build --preset macos-release
```

Programs:

| Program | What it is |
| --- | --- |
| `em34xxw` | the Windows GUI |
| `em34xx.app` | the macOS GUI |
| `em34xx-qt` | the Linux and FreeBSD GUI (Qt 6) |
| `em34xx` | SDL3 window with a debug monitor and GDB stub |
| `em34xx-headless` | the same without a window |
| `tn5250-probe` | stand-alone TN5250 client for testing |

Run the tests with `ctest --preset release -LE slow`. The full CPU test
suite needs `tools/fetch-test-vectors.sh`.

## Developer tools

`em34xx` and `em34xx-headless` have a monitor (breakpoints, stepping,
memory, scripts) and a GDB stub. See [docs/monitor.md](docs/monitor.md),
[docs/architecture.md](docs/architecture.md),
[docs/twinax-bridge.md](docs/twinax-bridge.md),
[docs/tn5250.md](docs/tn5250.md), and for the coax terminals and their
controller [docs/bringup-3483.md](docs/bringup-3483.md) and
[docs/bringup-3472.md](docs/bringup-3472.md).

## Roadmap

- **v0.5, 5250 printing.** The terminal's printer port
  drives a built-in printer: one type, a LaserJet III that also takes IBM
  Proprinter commands, with the host's fonts. 5250 printer sessions over
  TN5250 print on the 3477, 3486 and 3487. The terminals' other printer
  types and the 3486/3487 Two-Display-Printer mode are not supported.
  Status: [docs/printing.md](docs/printing.md).
- **v0.5.1, mouse and clipboard.** A mouse on the 3486 and 3487
  (a per-connection setting), text selection with copy and paste
  (multiline paste included), Copy Screen as Image, printer status
  reported to the 5250 host, TN3270 screen sizes negotiated from the
  terminal, the terminal's piezo on the host's audio output, a Unicomp
  PC/5250 keymap, and builds with Visual Studio.
- **v0.5.2, TWX1.** A 5250 terminal connected to a simulated or bridged
  twinax controller over TCP
  ([docs/twinax-link.md](docs/twinax-link.md)), and TLS settings per
  session.
- **v0.6, graphics.** Graphics on the 5250 terminals, together with test
  programs on IBM i that produce known graphics, so that the emulator's
  output can be checked against them.
- **v0.6, 3270 printing (tentative).** Printer sessions (TN3270E) on the
  3270 terminals, into the same built-in printer. It may be dropped: there
  is no easy way to test it yet.

## Contributing

Pull requests are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) first: it
sets what a pull request must contain, how front-end changes are validated,
and the rules for code written with AI tools.

## Licence

GPL-3.0-or-later; see [LICENSE](LICENSE). Third-party notices are shown in
em34xxw's Help > About and in em34xx.app's About em34xx.
