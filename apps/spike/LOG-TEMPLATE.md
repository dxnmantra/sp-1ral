# Hardware log entry format

One entry per firmware run on a unit. The device page (`sprl web`, Console + spike tests tab)
fills this in from the captured outputs. Paste it into your own log; the maintainer keeps the
project's results privately.

```
### YYYY-MM-DD · U1 · <firmware name> @ <git sha>
Flashed via: solderless web | own client | SWD
Stock TE firmware version before flashing (spike only): ?
Result: boots / hangs / bootloader

For the spike, follow apps/spike/README.md "Day-1 procedure"; one block per step:
first boot (`spike all`):
T4 after flash 1 (`spike ff000 full`):
T8 VBUS wake (`spike t0`):
T8 Function wake (`spike t0`):
T6 no key / Fn+Play / Play / Fn+Track1 (`spike boottiming` each):
T2/T3 soft / WDT / SYSTEM_OFF (`spike ramcheck` each):
idle 5 min (optional: `kernel uptime`, `spike t0`):
T1 selfwrite + reboot (`spike selfwrite`, then `spike all` or "stuck in bootloader"):
T1 via SYSTEM_OFF + Function (`spike all`):
T4 after flash 2 (`spike ff000 full`):

Conclusions:
LF source left running = ?        (first boot, `LFCLK` line)
VBUS wake shows VBUS, not OFF = ? (T8)
S1 bootloader runs a changed image = ?  S2 self-write works = ?
S3 GPREGRET2 survives soft/WDT/OFF = ?/?/?   RAM survives = ?/?/? (handoff block ?/?/?)
S4 ladder settle ms = ?   Fn+Play readable within 150 ms = ?
T4 0xFF000 changes on a web flash = ?   T5 APPROTECT/NFCPINS = ?   T7 SEC_COUNT / block 0 = ?
```
