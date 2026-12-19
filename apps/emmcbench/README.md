# emmcbench

Measures how fast the SP-1's eMMC reads on the SDK driver: bit-banged single blocks, and the
SPIM3 data path at 16 and 32 MHz with multi-block reads. **Read only**: the write path is not
built (`CONFIG_SPRL_EMMC_WRITE=n`), and every request is checked to lie inside
[8192, capacity − 80 MiB) before it goes out, so the stock album header, the mod area, the app
store and the library are never touched. A card of 128 MiB or less is not benched.

```sh
sprl build -p always -b sp1 -d build/emmcbench sp-1ral/apps/emmcbench
tools/sprl_pack.py pack build/emmcbench/zephyr/zephyr.bin -o emmcbench.sprl --name emmcbench --version 0.1.2 --icon 0b10011001
tools/emmcbench.py -o emmcbench.csv          # waits for the report, saves it, prints the decision
tools/emmcbench.py --parse emmcbench.csv     # offline
```

Install it with the installer like any app, start it from the launcher menu, plug USB in and
run `tools/emmcbench.py`. The whole run takes about an hour.

Quick check (~10 min, 10 s per mode; not the pass criterion, the head says `mode_sec=10`):

```sh
sprl build -p always -b sp1 -d build/emmcbench-q sp-1ral/apps/emmcbench -- -DCONFIG_EMMCBENCH_MODE_SEC=10
```

## way out

- **Track 1 + Track 4** held 1.2 s, then released: back to the launcher menu.
- **Function** held 3 s: power off.
- **Function** held longer (the app hung): the watchdog resets into the launcher's menu.

The bench checks a stop flag before every request (at most 32 blocks); the exit and power-off
hooks set it, wait for the loop to stop (bounded) and switch the card off.

## modes

Each mode reads for 60 s (`CONFIG_EMMCBENCH_MODE_SEC`):

| bus | requests |
|---|---|
| `bitbang` | CMD17, 1 block per request: sequential, and 8 streams |
| `m16`, `m32` | SPIM3 at 16 / 32 MHz, CMD23 + CMD18 above 1 block: sequential with 1, 4, 8, 16, 32 blocks per request; 1 to 8 streams 100 MiB apart, read round robin, 8 blocks per request |

All of them run twice: on their own, then under a synthetic audio load (a preemptible thread
above the bench, busy 1.2 ms of every 2 ms; the kit's threads stay above both).

## LEDs

| state | LEDs |
|---|---|
| running | mode number (1-56) in binary, dim: bit 0-3 = Track 1-4, bit 4-7 = Play 1-4 |
| done | best rate / 100 blk/s in binary, brighter, same bit order |
| no card | Play 1 blinks fast |

## CSV

On USB CDC ACM 1209:0005 ("sp-1ral emmcbench"), no console. The head and `# started` at
boot; the head again, after `# attached mode=<n>/<modes> uptime_s=<s>`, whenever a host opens
the port (DTR); one line per mode while it runs; when done, the whole report (`# report` ...
`end`) every 10 s. With no host attached, lines are dropped and the bench never waits.

```
# sp-1ral emmcbench 0.1.2 capacity=<blocks> area=<blocks> mode_sec=60
mode,bus,chunk,streams,load,secs,requests,blocks,blk_s,kb_s,lat_p50_us,lat_p99_us,lat_max_us,crc_errors,timeouts,burst_aborts,fallbacks,read_errors,cpu_pct,cpu_us_per_blk
...
best,<mode>,<blk_s>
end
```

| column | meaning |
|---|---|
| `mode` | `<bus>-c<chunk>-seq` or `<bus>-c<chunk>-n<streams>`, `-load` under the audio load |
| `streams` | 0 = sequential |
| `load` | 1 = synthetic audio load on |
| `requests`, `blocks` | reads issued, blocks read without error |
| `blk_s`, `kb_s` | blocks per second, KiB per second |
| `lat_p50_us`, `lat_p99_us`, `lat_max_us` | time per request (100 us buckets; the timer ticks every 30.5 us) |
| `crc_errors`, `timeouts`, `burst_aborts`, `fallbacks` | the driver's counters for the mode |
| `read_errors` | requests that failed after the driver's retries; 4294967295 = bus not available |
| `cpu_pct`, `cpu_us_per_blk` | the bench thread's CPU share, and its CPU time per block read |

`tools/emmcbench.py` decides from the 8-stream, 8-block rows under load: bus `m16` if it
reaches 1500 blk/s, else `m32`; voices 4 below 400 blk/s, 6 below 780, else 8.
