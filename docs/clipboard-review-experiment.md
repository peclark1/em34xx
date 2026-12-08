# Clipboard review: controlled pacing experiment (development branch only)

Compare the same original IBM ROM, keyboard ID, terminal profile, host
screen and emulator speed using these modes (environment set before launch):

- EM34XX_PASTE_EXPERIMENT=idle: keyboard-interface idle only, normal polling.
- EM34XX_PASTE_EXPERIMENT=ack: acceptance feedback and modifier drain, normal polling.
- EM34XX_PASTE_EXPERIMENT=fast: acceptance feedback and modifier drain, accelerated polling (current behavior).

Use a single online TN5250 display. Use a non-sensitive, large editable
field and no Enter. Avoid password fields, Caps/Shift Lock and terminal
dim state. Use the same 77-character mixed-case letters/digits/spaces
test string in each mode; punctuation mapping remains a separate issue.
Repeat at least 10 times per mode, clearing the field between trials.
Compare the entire resulting field, not just the length or the paste
status. Record elapsed time and any drops, duplicates, ordering errors,
timeouts or field errors. The idle-only mode can complete before the
last character appears; allow the screen to settle before copying it.
Use EM34XX_LOG="info,paste=debug,time" for start/end status only.
The experiment must not be interpreted as a correctness guarantee.

## Keyboard mapping evidence

IBM SC41-5605-00 (V4R3, chapter 7, tables 2, 9, 22 and 23) describes
controller-side scan-code/character translation and the retrieval command.
The US basic language USB uses CCSID 37; USI uses CCSID 500. Retrieve
the USB tables for both keyboard types from a real OS/400 installation:

    RTVWSCST DEVTYPE(3477) KBDTYPE(USB) KBD(*TYPE122) SRCFILE(QTEMP/QTXTSRC) SRCMBR(K3477T)
    RTVWSCST DEVTYPE(3477) KBDTYPE(USB) KBD(*ENHANCED) SRCFILE(QTEMP/QTXTSRC) SRCMBR(K3477E)
    DSPPFM FILE(QTEMP/QTXTSRC) MBR(K3477T)
    DSPPFM FILE(QTEMP/QTXTSRC) MBR(K3477E)

Use a persistent scratch library instead of QTEMP if exporting across jobs
or through FTP. Do not create a customizing object or change a device
description. The tables are read from system-supplied data. If a release
rejects the command, record the release and message ID.

The TKSTATE data is indexed by 7-bit wire scan code; graphic entries
have category bytes 09h through 10h and the EBCDIC character in the second
byte. Do not confuse controller-side scan codes with physical set-3
positions. Cross-check physical legends in GA18-2923-00 figures 4-1 and
4-2 and firmware behavior. The manual's example in appendix B is USI
rather than USB and is not a substitute for a USB table.
