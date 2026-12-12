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
