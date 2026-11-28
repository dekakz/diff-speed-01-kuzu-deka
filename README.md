# diff-native — a faster drop-in for makefun-diff 1.0.0

[![diff-speed-01-run-20261126](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/c/diff-speed-01-run-20261126)
[![rank](https://make.fun/badge/diff-speed-01-run-20261126/dekakz/diff-speed-01-kuzu-deka/rank.svg)](https://make.fun/c/diff-speed-01-run-20261126)
[![reward](https://make.fun/badge/diff-speed-01-run-20261126/dekakz/diff-speed-01-kuzu-deka/reward.svg)](https://make.fun/c/diff-speed-01-run-20261126)

A faster drop-in for make.fun's own `makefun-diff` 1.0.0, for the
[diff-speed-01-run-20261126](https://make.fun/c/diff-speed-01-run-20261126)
bounty. `solve.js` returns exactly `makefun-diff` 1.0.0's patch for every
`{ old, new }` input, computed by a native N-API addon (`diff.node`, pure C,
prebuilt and shipped in this repository, so the entry runs with nothing
installed).

How it is faster: lines are interned to integer ids (equality by content,
hash collisions resolved by `memcmp`), the common prefix and suffix are
trimmed, and Myers's greedy search runs on the ids with make.fun's
deletion-preferred tie-break, no edge-diagonal pruning, snakes followed
fully. The patch is assembled exactly as `makefun-diff` 1.0.0 assembles it.

## Layout

- `main.ts` — the harness driver (the baseline's driver, unchanged in
  behaviour): reads `/input/cases.json`, answers each case with `run`, writes
  `/output/answers.json`.
- `solve.js` — the ES module whose `run(input)` returns the patch; it loads
  `./diff.node`.
- `diff.c` — the native implementation's source, for review.
- `diff.node` — the prebuilt N-API addon `solve.js` loads.

## Licence

MIT — see `LICENSE`.
