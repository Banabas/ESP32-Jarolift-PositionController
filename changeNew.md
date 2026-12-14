# v1.24.3

## what's new

The changes in this release come from Reinhard-M ([#26](https://github.com/Banabas/ESP32-Jarolift-PositionController/pull/26)).

### SHADE is not sent twice

- A second SHADE is ignored while the channel is already moving to its shade position (log: `SHADE ignored ... already moving to shade position`). Example: a window contact reports "open" and "tilted" shortly after each other. The second SHADE hit the running motor, acted as STOP first, and the motor then started again.
- For group commands, SHADE is only skipped if every channel of the group is already moving to its shade position.
- This only works for calibrated channels (travel time set).

### End positions 0 % / 100 % are always sent

- A position command for 0 % or 100 % now sends DOWN/UP even if the tracked position is already there. A wrong tracked position (e.g. after an OTA update during a move or a lost telegram) corrects itself this way, the motor simply stops at its end-stop.
- Intermediate positions that are already reached are still skipped.

### Remote control reception: one key press = one command

- A key press arrives as several telegrams with the same rolling-code counter. The controller now reports only the first telegram of a key press (log and MQTT `/status/remote/...`), instead of each telegram.
- A held STOP is reported once as SHADE (8 telegrams with the same counter, or the same counter still arriving after 1.2 s). The following STOP telegrams no longer stop the tracked shade move.
- Several short STOP presses stay single STOPs.
- A telegram with an already received counter never counts as a new key press, and bit errors in the function code or channel no longer split a key press.

## changelog

- [FIX] second SHADE while the channel is already moving to its shade position is ignored (#26)
- [FIX] position commands 0 % / 100 % are always sent, a wrong tracked position corrects itself (#26)
- [FIX] remote reception: repetitions of one key press are reported only once, held STOP is detected reliably as SHADE (#26)
