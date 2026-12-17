# Recorded traces (`.sprltrace`)

A trace is a recorded run of an app on the virtual SP-1 (`native_sim/native/64 -S sp1-sim`,
docs/CONTRACTS.md §7): the inputs sent and the LED changes and exit that came back, all in sim
time. Replaying it runs the sim with `--no-rt`, sends the same inputs with `"at"`, and compares.
Code: `tools/sprl_sim.py`.

```sh
sprl test record apps/template -o tests/sim/traces/template.sprltrace --inputs in.jsonl --ms 5000
sprl test run tests/sim/traces/template.sprltrace          # exit 0 pass, 1 mismatch, 2 error
```

`--inputs` holds one §7 input per line, each with `"at"` (sim ms), e.g.
`{"at":1000,"key":"track_1","down":true}`. `sprl test run` uses
`build/<app>-sim/zephyr/zephyr.exe` (built by `sprl run <app>`) unless `--exe` is given.

## Live recording

A manual session can become a trace too:

```sh
sprl run apps/template --record my.sprltrace   # press keys, move faders; the trace is written when the sim stops (Ctrl-C or its exit)
sprl test run my.sprltrace
```

The preview page's **stop & save trace** button does the same for the running session: it
ends the recording and downloads `<app>.sprltrace` (`POST /trace` on the preview server).
`sprl sim press|fader` inputs count as well.

`sprl run` paces the sim in real time and gives every input an `"at"`: the host ms since just
before the sim started, plus 50 ms. Real-time sim time never runs ahead of the host clock, so
the input is still waiting when that time comes and the sim applies it exactly then, live and
in the replay alike. Each input reacts 50 ms late; that is the price.

- The trace always covers the session from sim boot; a new recording needs a new `sprl run`.
- It ends at stop, or just before the 33rd input (the 32-input limit below): later inputs
  still reach the sim but are not in the trace. A fader drag sends many inputs; move faders
  in few steps.
- The end is cut between two kernel ticks (`ms` ends in 5), so no frame sits on the edge.
- `sprl run`'s sim dir keeps `handoff.bin` and `emmc.img` from earlier runs; the replay starts
  from an empty one. An app that reads them may need `build/<app>-sim/sprl-sim` cleared before
  recording.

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
- Traces pin behavior, not hardware timing: the sim does not model timing (a model, not
  hardware). Re-record when an app or the SDK changes on purpose.
