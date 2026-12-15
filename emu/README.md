# emu: Renode gate spike (WP3, D-038)

Runs the real launcher image (linked at 0x20000) on Renode's stock nRF52840 model, behind a
2-word vector stub at 0x0, with GDB. Headless only. Results: `docs/research/2026-12-15-renode-spike.md`.

| File | What |
|---|---|
| `sp1.repl` | Renode's `platforms/cpus/nrf52840.repl`, init replaced so nothing is downloaded at run time |
| `sp1.resc` | load stub + ELF, peripheral access logging, GDB server on :3333 |
| `mkstub.py` | writes the stub: initial SP + reset vector copied from `zephyr.bin` |
| `gate.gdb` | batch GDB script: `main`, first LED write, post-scan menu loop |

## Install (once, no sudo)

`$WS` = the workspace root (the repo's parent). Renode 1.17.1 portable for Linux x86_64
(bundles its .NET runtime):

```sh
mkdir -p $WS/tools/renode && cd $WS/tools/renode
curl -LO https://github.com/renode/renode/releases/download/v1.17.1/renode-1.17.1.linux-portable.tar.gz
echo "ac94177678f0ad8f76f0a95bb1b8ad666b448d9a71545b1a06c80b3a847f8d9c  renode-1.17.1.linux-portable.tar.gz" | sha256sum -c
tar xzf renode-1.17.1.linux-portable.tar.gz    # -> renode_1.17.1-portable/
```

## Run the gate

```sh
emu/gate.sh                      # image from $WS/build/wp3-launcher (or pass a build dir)
```

`gate.sh` writes the stub, starts Renode headless in its own process group, waits up to 60 s
for the GDB port 3333, runs `emu/gate.gdb` in batch mode (120 s limit), then kills Renode and
its runtime. GDB comes from `${ZEPHYR_SDK_INSTALL_DIR:-$HOME/zephyr-sdk-1.0.1}`; override the
Renode binary with `RENODE=...`. Logs: `$WS/build/wp3-emu/{gdb,renode}.log`.
Build the image first if needed: `west build -p always -b sp1 -d build/wp3-launcher sp-1ral/launcher` (from `$WS`).

PASS: exit 0, and the printed lines show `Breakpoint 1, main ()`, then `leds_show (... sel=255 ...)`
(called from `menu()`) and `leds_show (... sel=0 ...)` (menu loop), and a non-zero PWM2/PWM3
access count.

`renode.log` is ~80 MB: gpio0 logging records the eMMC bit-bang. Drop the `gpio0` line in
`sp1.resc` for a quiet run. Interactive: run the Renode line from `gate.sh` without `-P -1`
and with `--console` to get the monitor on the terminal; then `start`, `pause`, `cpu PC`, `quit`.
