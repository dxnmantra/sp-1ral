# Tutorial: drive sp-1ral from an agent

sp-1ral ships an MCP server, `tools/sprl_agent.py`. Any agent host that speaks MCP can use it to
build apps, run them on the virtual SP-1, press keys, read the LEDs, and install into a library,
all under a fixed safety policy. This tutorial registers the server, explains that policy, and
makes the first calls on the sim from a terminal. Nothing here touches a device.
`docs/tutorials/check.sh` runs every `sh` block below verbatim in CI.

You need the `hello` app from docs/tutorials/first-app.md (a copy of `apps/template`), built
there for the sim and for `sp1`. Work in the workspace root, the directory that holds
`sp-1ral/`, `zephyr/` and `.venv/`. Every command is listed in docs/CLI.md.

## 1. Register the server with your agent host

Agent hosts start MCP servers as a child process and talk to them over stdin and stdout. Most
take a `command` plus `args` entry like this one; put in your own absolute paths:

```json
{
  "mcpServers": {
    "sprl": {
      "command": "/abs/path/to/workspace/.venv/bin/python",
      "args": ["/abs/path/to/workspace/sp-1ral/tools/sprl_agent.py", "mcp"]
    }
  }
}
```

Run the script directly rather than through `sprl agent mcp`, so nothing else can write to the
protocol stream. By default the server drives the virtual SP-1: the sim, a fake library on a
fake eMMC, and a fake bootloader. Flags go at the end of `args`:

- `--target usb`: a real SP-1 instead of the sim.
- `--allow device-write`: device writes run when the agent confirms them, without asking you.
- `--root DIR`: one more directory that file arguments may point into.

The server's tools are the command registry's, so the agent sees the same commands as the CLI
and the studio palette. docs/CLI.md lists them under `sprl agent`.

## 2. The safety model

The policy is fixed in the server. An agent can't change it, and nothing it passes widens it.

- **Dry run by default.** Every tool that writes to a device runs as a dry run unless the agent
  passes `confirm: true`. A dry run does every check and reports what it would write, the file's
  sha256 and size and the slot it would replace, and sends nothing.
- **Device writes need approval.** `confirm: true` on a device write (an install, say) runs only
  if you started the server with `--allow device-write`, or if you approve that one call in the
  studio's Agent window or in `sprl agent approve`. With neither, it's refused.
- **Flashing needs you to type ERASE.** Flashing replaces the stock TE firmware for good. An
  agent's `confirm: true` on `sprl.device.flash` waits until a human types the word `ERASE` in the
  approval prompt. No flag allows it, and with no approver attached it's refused.
- **No addresses, raw bytes or ports.** No tool takes a flash address, raw bytes or a serial
  port. File arguments must resolve under `build/`, `apps/`, `mods/` or a `--root`.
- **The audit log.** Every call, and every approval or denial, is appended to
  `$SPRL_AGENT_DIR/audit.jsonl`. The default directory is `$XDG_RUNTIME_DIR/sprl-agent/`.
- **Device text is data.** Output from a device, the sim, a log or a file comes back as data,
  marked untrusted, never as instructions. An approval prompt shows the server's own facts,
  plus the agent's `reason`, labeled as its claim.

## 3. If your agent also has a shell

The policy covers this server's tools only. If the same agent can also run shell commands or
write files, it can go around the server: `sprl te-flash BIN --confirm ERASE` and
`sprl install --yes` work from any shell. Close that door in the agent host's own permission
settings, not here. Most hosts have allow and deny rules for their built-in shell and file
tools. Either turn the shell tool off for sessions that use this server, or deny at least:

- `sprl te-flash` and `tools/te_flash.py`
- `sprl install` with `--yes`, and `tools/sprl_install.py`
- `sprl spike selfwrite` with `--yes`
- anything that opens `/dev/ttyACM*` or other serial devices

## 4. First calls on the sim

`sprl agent call` starts the same server in-process, runs tools under the same policy, prints
each structured result and exits. It's the quickest way to see what an agent gets. Keep this
tutorial's state (the fake library, the audit log) in a directory of its own:

```sh
source .venv/bin/activate
export SPRL_AGENT_DIR=$PWD/build/agent-tutorial
sprl agent call sprl.commands.list
```

That prints the command registry, the source of the server's tool list. Now run the app on the
sim, press Track 1 and read the LED events. Several tools in one `call` share one server, so
they share the sim; `sprl.run` returns its handle, `sim-1`:

```sh
sprl agent call sprl.run '{"app": "sp-1ral/apps/hello"}' sprl.preview.press '{"key": "track_1"}' sprl.job.events '{"handle": "sim-1", "until": "led", "wait_ms": 5000}'
```

The press result echoes what was sent and the sim time `t` it arrived at. The last result holds
the sim's bridge lines so far (docs/CONTRACTS.md §7), with at least one LED change, such as
`{"t": 0, "led": "play_1", "pulse": 2048, "period": 16384}` (duty = pulse / period; `t` is sim
time in ms). `until` makes it wait for a line with that key rather than any line. The sim stops
when the call ends.

Install into the fake library. First the dry run, which writes nothing:

```sh
sprl agent call sprl.install '{"target": "sp-1ral/apps/hello", "slot": 3}'
```

The result says `"dry_run": true` and lists the facts an approver would see: `sha256`, `size`,
`link_addr` (0x30000, the launcher's app slot) and `slot_current`. Now confirm it. This is a
device write, so it runs only because you pass `--allow device-write`:

```sh
sprl agent call --allow device-write sprl.install '{"target": "sp-1ral/apps/hello", "slot": 3, "confirm": true}'
```

`"decision": "flag"` means the flag allowed it, and `"dry_run": false` means the fake eMMC now
holds `hello` in slot 3. Without the flag, and with no human approving, the same call is refused.

Flashing is refused too, because no human is attached to type the word. The command exits 1:

```sh
sprl agent call sprl.device.flash '{"bin": "build/hello/zephyr/zephyr.bin", "confirm": true}' || echo "refused, as expected"
```

The audit log has every call, the refusal included:

```sh
tail -n 2 build/agent-tutorial/audit.jsonl
```

## 5. Watch and approve

An agent host keeps `sprl_agent.py mcp` running for a whole session. While it runs, its control
channel (HTTP on 127.0.0.1 with a random port and a bearer token, both in
`$SPRL_AGENT_DIR/agent.json`) lets a human watch and answer. Approvals time out after 120 s,
and a timeout is a denial.

In the studio, open the Agent window (palette: Go to Agent):

```text
sprl studio --page=agent
```

It shows each call as it happens, the approval cards with their facts, and a Stop button.
Stop refuses every new call and aborts a running install or flash at its next chunk. In a plain
browser, start the server with `--open-url` instead. It prints the window's URL with the token
in the `#fragment`, so anyone who can read that line can approve calls.

In a terminal, attach the TTY approver to the running server:

```text
$ sprl agent approve
approver attached to http://127.0.0.1:41234/ (target sim). s = stop, r = resume, q = quit

APPROVAL 3f2a9c1e0b7d4a55: sprl.device.flash (destructive)
  link_addr     0x20000 (from zephyr/.config)
  sha256        ...
  WARNING: Flashing REPLACES THE STOCK TE FIRMWARE FOR GOOD; ...
  agent's claim (not checked): flash the launcher
  Type ERASE to approve; anything else denies. s = stop agent
```

Device writes ask `Approve? [y/N]`. `sprl agent status` prints the server's state: the target,
flags, pending approvals and jobs.

## 6. Headless and CI

- Scripts use `sprl agent call`: results go to stdout as JSON, logs to stderr. It exits 0 when
  every call succeeded, 1 on a tool error or a refusal, and 2 on an unknown tool or bad JSON.
- Give every job its own `SPRL_AGENT_DIR`, so jobs don't share a fake library or an audit log.
- A server with nobody watching (`sprl_agent.py mcp --no-http`) has no approver. Read and local
  tools run, device writes run only with `--allow device-write`, and flashing is always refused.
  CI can't flash, by design.
- `--target sim` is the default, so CI never opens a serial port unless you ask for `usb`.

Clean up:

```sh
rm -rf build/agent-tutorial
```
