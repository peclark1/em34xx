# V2R3 text-block paste and QCMD development

Experimental branch, based on upstream ca0f1ccb after clipboard PR #13.

## Milestone 1: Qt text-block paste

- Existing Paste remains single-line. Use Edit > Paste Text Block (experimental) or the context menu for line breaks and tab-separated fields.
- CRLF, CR and LF map to native 5250 New Line; tabs map to Field Advance; trailing line endings are ignored. No Enter/AID is synthesized. ASCII/US keyboard limits remain unchanged.
- Only a single, confirmed TN5250 display is supported. The scheduler waits for each actual action acknowledgement, including navigation, and rejects an unavailable keyboard, host record changes, inhibition, cursor wrap, unsupported fields and ambiguous moves.
- The prototype leaves one position unused in each field to avoid automatic field progression; it does not scroll, add SEU lines, overwrite hidden fields, or try to paste exact-width lines. It uses native New Line semantics (next eligible field on a later row), not arbitrary screen coordinate writes. A failed block may already have typed some text or moved the cursor; check the screen before retrying.
- Initial GUI is Qt/Linux only. Cocoa/Win32 retain the original single-line behavior until the model is validated.

## V2R3 acceptance tests (not yet performed)

Use a disposable V2R3 Solstice image and US 122-key 3477-FC or 3487-HC, single TN5250 display. First test short lines in existing SEU source fields, blank lines, indentation, CRLF, tabs, field limits, bottom-of-screen wrap, focus loss, user input and session disconnect. Check actual displayed contents and job history; verify no command is submitted by this paste mode. Verify the original single-line paste remains unchanged. Repeat with Enhanced keyboard when available.

## Milestone 2: QCMD command queue

Enter CALL QCMD manually; record genuine V2R3 screen/field layouts, message behavior and data-stream traces for success, failure, delayed return, interactive display, and submitted job. The queue must be explicit and previewed. Confirm each data key via original firmware, then explicitly send Enter once, observe a new host read/response and a valid empty QCMD command field at the original request level. Never infer success solely from unlock. Pause on unexpected screen, unknown/error messages, timeout, disconnect, focus loss or uncertain submission; never auto-retry. Keep no credentials or private job data in fixtures. Develop queue and tests against V2R3 before extending versions/frontends or proposing upstream PRs.
