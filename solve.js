// diff-native: a faster drop-in for makefun-diff 1.0.0. run(input) returns
// exactly makefun-diff 1.0.0's patch of input { old, new }, computed by the
// native addon in ./diff.node (a prebuilt N-API binary shipped in this
// repository, so the entry runs with nothing installed). The addon is pure C
// behind N-API: lines are interned to integer ids, Myers's greedy search runs
// on the ids with make.fun's deletion-preferred tie-break, and the patch is
// assembled exactly as makefun-diff 1.0.0 assembles it.

import { createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const native = require('./diff.node');

if (typeof native.run !== 'function') throw new Error('diff-native: ./diff.node exports no run function');

/** makefun-diff 1.0.0's answer for one case's input. */
export function run(input) {
  return native.run(input);
}
