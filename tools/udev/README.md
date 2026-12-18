# udev rule (Linux)

`60-sprl.rules` stops ModemManager from probing the SP-1's serial ports (its AT commands
break `sprl_install.py` and `te_flash.py`) and lets the logged-in user open them without root.

| VID:PID | Device | Defined in |
|---|---|---|
| 1209:5370 | installer app | `apps/installer/prj.conf` |
| 1209:726C | debug kit (template and any app with `SPRL_DEBUG`) | `sdk/lib/sprl/debug/Kconfig` |
| 1209:0005 | spike, emmcbench | `apps/spike/prj.conf`, `apps/emmcbench/prj.conf` |
| 1209:0001 | midi app (and ericlewis's sp1-midi, which it is ported from) | `apps/midi/src/main.cpp` |
| 2367:1701 | TE bootloader | `tools/te_flash.py` |

5370 and 726C are sp-1ral's own pid.codes IDs (pidcodes#1462). 0005 and 0001 are from the pid.codes test
range, so other hobby devices may share them.
For those devices the rule only means ModemManager ignores them too.

## Install

```sh
sudo cp tools/udev/60-sprl.rules /etc/udev/rules.d/
sudo udevadm control --reload
sudo udevadm trigger
```

Then unplug the SP-1 and plug it back in. To check the rule took effect:
`udevadm info /dev/ttyACM0 | grep -E 'ID_MM_DEVICE_IGNORE|uaccess'` (with the device
plugged in). To remove it: delete the file and run the last two commands again.

`ID_MM_DEVICE_IGNORE` is the supported way to tell ModemManager to leave a device alone.
The rule doesn't set `ID_MM_CANDIDATE`: ModemManager's own `80-mm-candidate.rules` runs
later and sets that variable again, so setting it here would have no effect.
If you don't run ModemManager, the rule still gives you the user access.
