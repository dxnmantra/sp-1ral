# Recorded traces (`.sprltrace`)

A trace is a recorded run of an app on the virtual SP-1 (`native_sim/native/64 -S sp1-sim`,
docs/CONTRACTS.md §7): the inputs sent and the LED changes and exit that came back, all in sim
time. Replaying it runs the sim with `--no-rt`, sends the same inputs with `"at"`, and compares.
Code: `tools/sprl_sim.py` (D-039, IP-24).

```sh
sprl test record apps/template -o tests/sim/traces/template.sprltrace --inputs in.jsonl --ms 5000
sprl test run tests/sim/traces/template.sprltrace          # exit 0 pass, 1 mismatch, 2 error
```

`--inputs` holds one §7 input per line, each with `"at"` (sim ms), e.g.
`{"at":1000,"key":"track_1","down":true}`. `sprl test run` uses
`build/<app>-sim/zephyr/zephyr.exe` (built by `sprl run <app>`) unless `--exe` is given.

## Format

JSON lines. Line 1 is the header; the rest are sorted by `t` (inputs before outputs at equal `t`).

| Line | Meaning |
|---|---|
| `{"sprltrace":1,"app":A,"tag_crc32":C,"proto":1,"ms":N}` | header: app name, crc32 (hex) of the sim executable it was recorded with (informational: a different build prints a note, it does not fail), bridge proto, run length in sim ms (the sim runs with `--stop_at=N/1000`) |
| `{"t":ms,"in":{...}}` | an input (a §7 line without `at`), sent with `"at":t` |
| `{"t":ms,"led":{"play_1":0.125,...}}` | LED changes at sim time `t`: name -> duty (`pulse/period`, 4 decimals); several LEDs changing at the same `t` share a line |
| `{"t":ms,"exit":code}` | the sim's exit line (10 EXIT, 11 POWEROFF, 12 WDT, 13 FAULT) |

## Matching

Each LED (and the exit) is compared as its own series of changes, in order. A change matches
when `|Δt| <= 10 ms` (one tick), `|Δduty| <= 0.02` and, for exits, the code is equal. Missing or
extra changes fail. On failure the replay prints the earliest mismatch, e.g.
`play_1 change #3: expected t=1020 duty=0.125, got t=1050 duty=0.125`. A bridge `err` reply
(input refused) fails too.

## Limits

- At most 32 inputs per trace: the bridge holds 32 waiting lines and all are sent at boot.
- Only `led` and `exit` are compared; `input`/`wdt` lines are not recorded.
- Traces pin behaviour, not hardware timing: the sim does not model timing (a model, not
  hardware). Re-record when an app or the SDK changes on purpose.
