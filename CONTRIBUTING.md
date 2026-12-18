# Contributing

sp-1ral is a one-person project. Replies and reviews may be slow.

## Issues

Issues are welcome, especially hardware reports: what you flashed, what happened, and any
serial log. Open one at https://github.com/dxnmantra/sp-1ral/issues. Ideas are fine as
issues too; there is no template for them, use the bug form and say it is an idea.

## Pull requests

- Small, focused code PRs are fine. They may take a while to get looked at.
- For anything bigger (new app, ABI or flash-layout change, new tool), open an issue first.
- Never write flash below `0x20000` or touch `GPREGRET`; see [docs/SAFETY.md](docs/SAFETY.md).
- Code you contribute is licensed under Apache-2.0, like the rest of the repo.

## Tests

- New code comes with unit tests. Coverage as close to 100% as feasible.
- A bug fix comes with a test that fails without the fix.
- All of these pass before a PR. Run from the repo root, with the workspace set up as in
  [docs/GETTING-STARTED.md](docs/GETTING-STARTED.md):

```sh
../.venv/bin/python -m unittest discover tools/tests
bash launcher/tests/run.sh
sh apps/installer/tests/run.sh
sh sdk/lib/sprl/tests/run.sh         # app store (CONTRACTS §11)
node tools/web/test/run.mjs          # needs cc and build/midi or build/template
node tools/web/test/palette.mjs
node tools/desktop/test/run.mjs
bash docs/tutorials/check.sh         # runs the tutorials verbatim, no device
sh tests/sim/run.sh                  # native_sim builds + tests/sim (incl. agent e2e)
```

Report coverage for the code you changed in the PR.

- Python: `coverage` is not in the venv; install it there as a dev step, not a repo dependency.

```sh
../.venv/bin/pip install coverage
../.venv/bin/python -m coverage run --source=tools -m unittest discover tools/tests
../.venv/bin/python -m coverage report -m
```

- Node: the built-in coverage of the node test runner works on these scripts as they are.

```sh
node --test --experimental-test-coverage tools/desktop/test/run.mjs
```

- C (launcher, installer core): no coverage tooling here; list the tested paths in the PR.

## Code of conduct

[CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) (Contributor Covenant 2.1).

## Not accepted

- PRs touching `tools/web/assets/render/` will be closed. Those images are all rights reserved,
  and the shader they come from is not in this repo.

## Attribution

idgaf about being attributed to this codebase use it as you will
