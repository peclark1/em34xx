# Clipboard navigation and QCMD command queue — development plan

The native clipboard support was merged upstream as PR #13. Keep changes small and reviewable, retain the original terminal ROM and set-3 keyboard path, and do not require AS/400-side software.

## Milestone 1: multiline clipboard navigation

Implemented on the development branch: parse CRLF/CR/LF and tabs, resolve New Line for 122-key and Enhanced keyboards, and wait for the controller to confirm each navigation action. Use only a single TN5250 display for navigation. Preserve existing single-line behavior. No synthesized Enter. Live V2R3/3487-HC testing showed native New Line entered SEU line-command fields. The follow-up makes block paste the default for multiline text without tabs: align to the initial column with confirmed cursor keys and validate the actual input span before typing each line. Single-line tab-separated text retains native field movement. Explicit Paste Fields is available in all three desktop frontends; mixed tabs/newlines require that explicit choice. No SEU row insertion or automatic scrolling. Stop on rejected input or backward/wrapping navigation. Test on Linux/Qt, macOS/Cocoa, Win32 and both keyboard models, then submit separately upstream.

## Milestone 2: QCMD command queue

Require the user to enter CALL QCMD manually. Initially support English-language, single-display TN5250 QCMD on explicitly validated screen layouts. Do not assume other menus are command-entry screens.

Before implementing a screen recognizer, capture sanitized screens and protocol observations on 24x80 and 27x132 QCMD at different request levels and OS/400 releases. Capture empty command-entry state, successful command, failing command, a slow synchronous command, an interactive command (e.g. WRKACTJOB), an inquiry message, and return to QCMD. Do not save credentials or real user data. Distinguish display messages from 5250 operator errors.

Architecture:
- Shared clipboard action scheduler with explicit, model-correct navigation/Enter actions and controller acknowledgment. Enter is allowed only by the separately invoked command runner, not regular paste.
- Extend feedback with a host-only response/read-request epoch, separate from local screen-generation changes. Verify fresh host readiness after the accepted Enter; do not infer completion from an unlocked keyboard or from elapsed time.
- QCMD-specific recognizer using title, stable labels, actual input-field metadata and request level. A command field must be blank and safely sized before typing; verify the text typed and cursor/field context before submitting. Reject ambiguous layouts, unsupported characters, or a command too long for the supported field. Do not truncate or execute partially pasted commands.
- Parse one nonempty command per logical clipboard line. Preview/edit the entire list and require an explicit Run action. No implicit commands from ordinary paste. Do not automatically join continuation lines or infer command boundaries.
- State machine: validate QCMD -> type and verify command -> send exactly one Enter -> await fresh host response -> inspect returned QCMD/messages -> continue or pause. Track sent/returned/failed/unknown independently. Never retry an unconfirmed submission. Stop if session changes, host disconnects, screen changes, an inquiry occurs, timeout expires, or the result is ambiguous. Pause on detected failure by default; require explicit resume after interactive screens. A queued command is not yet sent; cancellation does not cancel a command already running on the AS/400.
- Keyboard unlock is not proof of CL success; SBMJOB returns before its batch job completes. QCMD messages are release/language dependent. If necessary offer explicit per-command confirmation on ambiguous outcomes; do not claim reliable error classification until independently validated.
- Use a queue UI with progress, Pause/Resume/Cancel and command timeout. No background submission after loss of session or user cancellation. Avoid logging sensitive clipboard/command content by default.

## Acceptance tests

Unit tests for normalization, full validation, keyboard mappings, action acknowledgement, cancellation, wrong action, timeouts, host response freshness, session changes and screen recognition. Simulated TN5250 bridge tests for normal and delayed replies, immediate lock/unlock, duplicate events, interactive screens, error/inquiry messages, no automatic retries and no Enter in regular paste. Live testing on original IBM ROMs with Solstice V2R3/V3R1/V3R2/V5R2 where available, native OS/400 and modern IBM i as available. Exercise 24x80 and 27x132, three desktop frontends, and confirm the legacy 3270/timed-paste behavior is unchanged.

No custom host-side program is planned for this milestone. A QCMDEXC wrapper or generic macro engine is a separate future design, not a prerequisite.

Live V2R3 CRTLIB testing exposed redundant Tab after exact-width fields and stale suffix text. Field paste now predicts actual field advance, consumes already-satisfied separators, validates capacity before typing, and uses native Field Exit to remove a stale suffix. A final Field Exit may wrap the cursor with no further writes. Special field completion modes are deliberately unsupported until tested.

## QCMD foundation branch (2026-12-11)

Separate branch from the clipboard validation branch at a2e837a. The initial implementation exposes a host input-read epoch (increments when a new input read is armed, not on mere screen updates or unlocks) and accepted-Enter feedback. The pure command queue parses and validates the entire list, requests typing only on a validated blank QCMD field, verifies the exact typed text and acknowledged action count before requesting Enter, and requires a newer host record and input read before handling a response. It pauses on interactive screens, errors and unclassified outcomes; explicit resume advances to the next command, never repeats the previous one. An uncertain submission or disconnect stops the queue. Strict comparison intentionally refuses to submit if terminal monocase conversion changes the supplied text. Commands must initially fit with one spare field cell. Limits: 128 commands, 64 KiB input, 4096 characters per command; timeout defaults to five minutes.

This is an isolated, testable foundation. No production caller or UI can yet dispatch its actions. Next: collect sanitized actual QCMD screens and field/host-event observations, implement the validated recognizer and safe scheduler integration, then wire preview/run/pause/cancel into the frontends. Until a release-specific message classifier is validated, an unknown outcome must require operator review; keyboard readiness alone cannot justify unattended continuation.

## V2R3 live visual discovery (2026-12-11)

Solstice OS/400 V2R3, em34xx Qt IBM 3487-HC, English 24x80. Sanitized transcription from the live screenshots; no system identifier, user ID or job number is needed. These are visual fixtures, not captured TN5250 data streams.

- CALL QCMD entered request level 4; full display had its command prompt on row 4. F11 toggled to partial display, with history above four command-entry rows. F10 included detailed messages and prefixed historical commands with their request level (including earlier level 3 commands).
- Detailed partial display: title Command Entry (row 1, column 34); Request level: (row 2, column 60); All previous commands and messages: (row 3, column 2); visible history rows 4–15; Bottom (row 16, column 74); Type command, press Enter. (row 17, column 2); ===> (row 18, column 2), initial cursor column 7; function keys on rows 22–23. Coordinates are 1-based estimates from screenshots.
- CHKOBJ OBJ(PASTETEST/TEST) OBJTYPE(*PGM) and DLYJOB DLY(5) returned to a blank field without a completion message. CHKOBJ OBJ(PASTETEST/ZZQCMDTEST) OBJTYPE(*PGM) retained the command with Object ZZQCMDTEST in library PASTETEST not found.
- CRTLIB LIB(QCMDTEST) TEXT('Command queue test library') first returned a blank input and Library QCMDTEST created. Repeating the identical command appended a distinct history entry with Library QCMDTEST already exists. and retained the input. The visible history scrolled while remaining at Bottom.
- SNDUSRMSG used directly at command entry was rejected (not allowed in this setting) with two messages and retained input.
- WRKACTJOB displayed Work with Active Jobs; F3 returned to QCMD at the same request level. The active jobs screen also had a command field, so a generic command prompt is not sufficient.
- CALL PGM(PASTETEST/INQTEST) displayed Display Program Messages, Type reply, press Enter., Reply . . ., F3=Exit and F12=Cancel. Manual reply Y returned to QCMD with history entries COMMAND QUEUE INQUIRY TEST and ? y. A reply screen is never eligible for command input.
- INQTEST is only a regression fixture, not a required host extension. It is a CL program with DCL VAR(&REPLY) TYPE(*CHAR) LEN(1) and SNDUSRMSG MSG('Command queue inquiry test') MSGTYPE(*INQ) TOMSGQ(*EXT) VALUES(Y N) DFT(N) MSGRPY(&REPLY). Compile as CLP using CRTCLPGM.

### Recognizer and history comparison

The initial recognizer is deliberately limited to English detailed partial mode at Bottom on 24x80. It combines the observed text and locations with safe visible field geometry from TN5250, and rejects nonblank continuation rows. Limit commands to the first physical input row with one spare cell (at most 73 characters). The underlying field length and host-read behavior still require live verification. Other releases, resolutions, layouts, scrolling positions and ambiguous or hidden content are unsupported until tested. No automatic F10/F11 or inquiry response.

Compare the previous visible history suffix against the new prefix. Require a unique overlap (or an initially empty history), a newly appended exact command at the same request level and no additional command entries. Repeated identical commands may be distinguished only when history changes unambiguously; an unchanged or ambiguous page cannot prove execution. Retained matching input plus new diagnostic messages is classified as failure; the queue requires the operator to clear the field before explicit resume. Known successful patterns are narrowly provisional (observed CHKOBJ/DLYJOB forms with no messages, exact matching simple CRTLIB completion text). Unknown messages or history and inquiry replies require review. No general CL success or message severity guarantee.

The queue can consume the recognizer output through qcmd_observation(), but no runtime scheduler/UI calls it yet. Synthetic fixtures cover the screenshot layout, inquiry rejection, history scrolling, duplicate commands, unknown outcomes and retained-command failure. Live wire metadata and automated build results remain outstanding. Do not submit upstream.

### Live protocol diagnostic (opt-in)

Linux build of 600c64e and its unit/TN5250 tests reported successful by the operator. The next commit adds read-only metadata diagnostics, enabled with EM34XX_QCMD_DIAGNOSTICS=1 when starting the actual em34xx process. Capture stderr (not a raw host trace). Every received host record and accepted Enter reports host/read epochs, pending-read and pending-AID state, lock/inhibit, screen dimensions, zero-based cursor/field offsets, current field format and the 1-based positions of fixed UI labels. The adapter separately reports accepted Enter. No screen text, command/history content, passwords or raw data-stream bytes are logged by the diagnostic. The usual application logs are separate; share only lines prefixed [qcmd]. Exercise clean QCMD partial detailed mode, CHKOBJ success/failure, DLYJOB, WRKACTJOB and the INQTEST program, including manual exit/reply. Verify actual metadata against the provisional recognizer before adding a dispatch path. No automatic keyboard actions are added in this milestone.
