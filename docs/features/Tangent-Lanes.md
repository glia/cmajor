# Tangent Lanes (forward-mode derivatives)

## Overview

A program linked with `BuildSettings::setTangentWidth (N)` carries, next to its
own state and outputs, **N tangent lanes**: lane *i* holds the derivative of
every state variable and of every output frame with respect to whatever the
host *seeded* into that lane. The lanes advance together with the program and
are propagated through the program's own arithmetic across frames, so a lane
seeded with 1.0 on a parameter carries the exact sensitivity of the running
program to that parameter — a forward-mode (dual-number) derivative of the
whole patch, including its recurrent state, with no tape.

The derivative is produced at link time by [Enzyme](https://enzyme.mit.edu)
working on the LLVM IR the back-end generates, so it covers everything the
generated code does: substep loops, branches, lookup tables, intrinsics. It
is then optimised and cached together with the program (the width is part of
the build settings and therefore of the cache key; a revision string in the
key, bumped by hand whenever the way the derivative is produced changes,
keeps a fixed compiler from running a derivative cached by an older one).

Only the LLVM JIT back-end implements tangents. Other back-ends report a width
of 0 and `Result::TangentsNotAvailable`, exactly as the Performer API documents.
Building the compiler with tangents needs `CMAJ_ENZYME_SOURCE` to point at an
Enzyme checkout (see `modules/cmaj_enzyme.cmake`); without it,
`setTangentWidth` fails at link time with a clear message.

## API

### BuildSettings

```cpp
BuildSettings& setTangentWidth (uint32_t width);   // 0 (default) = no lanes
uint32_t       getTangentWidth() const;
```

### PerformerInterface / Performer

```cpp
uint32_t getTangentWidth();
Result   clearTangents();                                            // zero every lane
Result   seedTangent (uint32_t lane, EndpointHandle valueInput, double value);
Result   advanceWithTangents();                                      // advance() + all lanes
Result   copyTangentOutputFrames (uint32_t lane, EndpointHandle outputStream, void* dest, uint32_t numFrames);
```

- `seedTangent` **adds** `value` to the tangent of a `float32` or `float64`
  **input value** endpoint in the given lane. Seeding lane *i* with 1.0 on
  parameter *p* makes lane *i* carry d(…)/d*p*. It does not touch the
  program's own state; what the seed needs from the program happens at the
  next `advanceWithTangents()` (see *Seeding* below). Seeds persist: the
  value endpoint's storage is never written by `advance`, so the tangent of
  the parameter stays what you seeded until `clearTangents()`.
- `advanceWithTangents` renders the next block as `advance()` would and
  advances every lane with it. A knob seeded since the last call may sit one
  unit in the last place from where the host put it (see *Seeding*). Apart
  from that, below `-O4` the program's own state and outputs are bit for bit
  those of `advance()`, and those of a build without lanes; at `-O4` they
  agree to the last bits only (see *Constraints*, fast maths). It costs
  roughly (1 + N·c) times `advance()`, where c depends on how much of the
  program's arithmetic the active values reach (measured: *Costs*).
- `copyTangentOutputFrames` reads lane *i*'s output stream frames in the
  layout `copyOutputFrames` uses. The lane's IO block is cleared before every
  `advanceWithTangents`, so a lane the host does not read never accumulates.

Events, output values and the tangent of the state are not exposed yet
(for event *parameters* see *Event parameters* below).

`reset()` clears every lane, and forgets seeds that have not been delivered
yet, along with the program's own state.

**Events sent by the host do not reach the lanes.** `addInputEvent()` calls
the program's handler directly, on the program's state alone. If the handler
overwrites state that a lane has a tangent for, that tangent is left as it
was: with `level = level * 0.9 + knob` and a handler `level = v`, the lane
reads 10 on the frame after the host's `setLevel (0)` where the derivative is
1 (pinned by `HostEventLeavesTheLanesStale_KnownLimit`). Events that arrive
from inside the program (another node, a value-to-event shim) are
differentiated with everything else and are right. A host should send the
events that rewrite state before `clearTangents()` and the seeds, as a shadow
trainer does after restoring a snapshot, or clear and seed again after them.
Lifting the limit means differentiating each exported handler as well (one
more derivative per event input: the Groove + Harmony session has about 150).

### Typical use: the sensitivity of an output to parameters

```cpp
engine.setBuildSettings (cmaj::BuildSettings().setFrequency (48000).setMaxBlockSize (512).setTangentWidth (2));
...
auto p = engine.createPerformer();
p.clearTangents();
p.seedTangent (0, gainHandle, 1.0);     // lane 0: d/d(gain)
p.seedTangent (1, cutoffHandle, 1.0);   // lane 1: d/d(cutoff)

// per block
p.setBlockSize (n); p.setInputFrames (...); p.setInputValue (...);
p.advanceWithTangents();
p.copyOutputFrames (out, y, n);
p.copyTangentOutputFrames (0, out, dyDgain, n);
p.copyTangentOutputFrames (1, out, dyDcutoff, n);
```

With a loss `L = Σ_t l (y_t)`, the gradient is `dL/dp_i = Σ_t l'(y_t) · dy_t/dp_i`
— no backward pass, no stored history.

## Seeding: order, pending ramps, caches

**Any order works.** `seedTangent()` only writes the lane. The seed is
*delivered* to the program by the next `advanceWithTangents()`, so a host may
restore a snapshot, set values and seed in whatever order suits it, seed
several lanes on one endpoint, or seed again for the next window:

```cpp
shadow.restoreState (liveSnapshot);      // caches inside the program are warm
shadow.clearTangents();                  // also forgets seeds not yet delivered
shadow.seedTangent (0, tau, 1.0);
shadow.seedTangent (1, bias, 1.0);
shadow.setInputValue (bias, 0.74f, 0);   // before or after the seed: both fine
shadow.advanceWithTangents();            // seeds are delivered here
```

Delivery has two jobs, and one mechanism does both.

1. *Reaching the nodes.* A block-processing program copies a value endpoint
   into the nodes it feeds only on frames where a ramp on it is active.
2. *Reaching cached coefficients.* Programs keep what they derive from a
   knob behind a change test,
   `if (tau != cachedTau) { cachedTau = tau; coefficient = exp (-1 / (tau * fs)); }`.
   After a restore the test fails, the coefficient is not recomputed, and its
   lane would stay exactly zero although the output depends on the knob
   through it. The derivative that is wanted is the limit of "restore, move
   the knob by *h*, advance" as *h* goes to zero, and in each of those runs
   the test fires.

So the first frame after a seed must present a **changed** value:

- If a ramp that moves the knob is pending (`setInputValue` with a new value,
  instantaneous or not, since the last advance), that is already the case.
  Nothing is done, and the ramp runs to its target with the seed riding on it.
- If the program would see a value bit-identical to the one it saw last (the
  endpoint is settled, the host re-sent the value it already had, or a ramp's
  increment is too small to register), the knob is sent to a **neighbouring
  float** as a one-frame ramp. A float32 knob at 0.5 runs at 0.50000006 until
  it is next set or seeded. The displacement is remembered per endpoint, and
  the next seed on a knob that is still where the last one left it sends it
  back to the host's own bits, so window after window does not walk the knob
  away.

Which neighbour, and which knobs are not moved at all
(`JITInstance::getNeighbourForSeed`). The move is there to make the program
see a changed value; it must not make it a different program.

- The lowest mantissa bit is toggled, unless that would leave the range the
  endpoint declares (`min` / `max` in its annotation) or land on zero. Then
  the neighbour on the other side is taken, the one **inside** the range: a
  knob at the top of its range goes one step down, never one step past the
  clamp that consumes it. (Before 2026-11-19 it went up: the Groove
  Accumulator's Strictness at its maximum 1.0, consumed as
  `max (acc * (1 - strictness), 0)`, ran at 1.0000001 and its lane read
  exactly 0; moved inward, the lane sum over the reviewer's window is
  9755.84, the value at 0.99999994.)
- **A knob at exactly zero is not moved.** Programs switch on zero
  (`if (fatigue > 0)`, `amount == 0 ? dry : wet`), and no float next to zero
  is zero: the old move to 1.18e-38 opened the Glia Neuron's Fatigue gate.
  The knob is re-sent as it is (a one-frame ramp of zero), which still makes
  a graph copy the seed into its nodes, so arithmetic that reads the knob
  directly has its lane. What is lost is the second job: **after a warm
  restore, a coefficient cached behind a change test on a knob at zero keeps
  a zero lane** (pinned by `SeedAtZeroAfterWarmRestoreMissesTheCache_*`).
  Seeded cold, or with the knob a hair off zero, the lane is right. Start a
  learner on such a knob a hair off zero.
- **Non-finite values are not moved** and not re-sent (a ramp towards
  infinity computes `inf - inf`: before the fix an infinite knob became NaN).
- **Choices are not moved**: an endpoint annotated `discrete: true`,
  `boolean: true` or with a `text` list of options holds a label, not a
  quantity (8 of the Groove + Harmony session's 239 top-level knobs are
  such selectors sitting at their maximum; one step inward would truncate
  to a different option).
- **A whole number that moves in whole-number steps** (`step: 1`, a MIDI note
  at 127) is not moved inward at the edge of its range, for the same reason.

The knobs that are not moved share the zero knob's limit: re-sent, so the
seed reaches the nodes, but a warm cache keyed on them does not fire.

### What a seed placed after a warm-up measures

A lane is the derivative with respect to **moving the knob at the moment of
the seed**, with the state as it then is. A host that runs a warm-up, seeds,
and reads the lane over the following window gets d(window)/d(knob moved
after the warm-up). That is not the derivative of "the same run with the knob
set differently from the start": the warm-up's own dependence on the knob is
in the state, and the state's lanes were zero at the seed. On the Groove chain
rig (1 s warm-up, 1 s window) the lane gradient of a loss was 0.93 to 1.02 of
a finite difference that moved the knob from the start, and as low as 0.72
for one knob at another operating point: right in sign, biased in size. To
differentiate the settled response, seed before the warm-up (and pay for the
lanes through it), or make the loss window long against the system's memory.

What seed delivery cannot reach, and what else to watch for:

- **A cache keyed on something coarser than the knob** (a float64 knob
  compared after rounding to float32, an integer derived from it). One unit
  in the last place does not change the key; the program's own derivative
  there is zero and the lane says so.
- **Ties and kinks.** `max (a, b)` with `a == b` differentiates as one of its
  operands. The Glia Neuron's Chill is the example: its effective M strength
  is `max (knob, knob + chill * (0.7 - knob))`, a tie at Chill 0. Measured on
  the real node, the lane at exactly 0 is 10.6 (the other path, a `pow`,
  alone) where the one-sided derivative is 75.0; at Chill 0.001 the lane is
  74.993 against a finite difference of 74.998. Start a learner a hair off
  such a point, or read a zero or small gradient there as "unknown".
- **A knob at the edge of its range.** Seeded warm, it is moved inward (above)
  and the lane is the derivative on the inside. Seeded cold (set and seeded
  before the first advance, so the ramp is still pending and nothing is
  moved) it sits exactly on the edge, which is a tie for the clamp that
  consumes it: at `-O4` the lane of `clamp (depth, 0, 1) * 2` at 1.0 was 0,
  at the default level 2. A central finite difference there straddles the
  clamp and reports roughly the average of the two sides (the Harmony
  Engine's gate depth at 1: lane 0.489, finite difference 0.426).

## Event parameters

An event input cannot be seeded: only `float32` / `float64` *value* inputs
have a slot for a lane. A parameter that a program takes as an event (all 66
of the Glia Harmony Engine's) can still be differentiated by putting a
value-to-event shim in front of it,

```cmajor
processor ValueToEvent
{
    input value float32 v;
    output event float32 out;
    float32 last = -1.0e30f;
    void main() { loop { if (v != last) { last = v; out <- v; } advance(); } }
}
```

and seeding the shim's `v`. The lane travels with the event's payload into
the handler and on into the state it writes (measured: 0.0017 % from the
finite difference). The shim's own change test is a cache like any other,
and seed delivery fires it, with the same exceptions: after a warm restore
a shimmed parameter sitting at exactly zero, or one annotated as a choice, is
not moved, the shim does not fire, and its lane stays zero.

## Widths and links

Measured on 2026-11-19 after the fixes below (link only, one process per
cell, arm64, exit status; "links" means no LLVM assertion and a linked
program):

| Program | Lanes at -O4 | Lanes at lower levels |
|---|---|---|
| Harmony Engine rig | 1, 2, 3, 4, 5, 6, 7, 8, 16 link | 2 at -O1, -O2 and -O3, 8 at -O3 link |
| Groove + Harmony gate rig | 1, 2, 4, 8, 16 link | 2 at -O3 links |
| Groove chain rig | 2, 8, 16 link | |
| Groove + Harmony session (1.2 MB of source) | 1, 2, 4, 8, 16 link | 2 and 8 at -O3 link |

The unit tests link four small programs at 1, 2, 3, 4, 8 and 16 lanes at the
default level, -O4 and -O0. That is what has been measured; it is not a proof
that every lane count links every program. The vendored LLVM has assertions
enabled, an assertion is an abort of the host process, and two of the aborts
below were LLVM defects reached only at particular widths. A host that must
survive any link should link in a child process first.

What was fixed, and what the link now checks:

- After Enzyme has run, the module is verified. A derivative that is not
  well-formed IR fails the link with `Tangents: the derivative is not valid
  IR (...)` instead of reaching LLVM's optimiser, which asserts on such IR.
- A loop that fills an array with a non-zero constant becomes a
  `memset_pattern16` call on macOS. Enzyme's forward mode emitted its shadow
  into the wrong function (Enzyme patch 5): the lanes of the filled memory
  were stale at every width, and the link aborted in
  `BasicAliasAnalysis.cpp:889` (or `ValueMapper.cpp:985` at -O0) whenever a
  later pass happened to look. The Glia Shake and Snare instruments and the
  Harmony Engine all contain such a loop.
- **`VectorCombine.cpp:1211`.** LLVM 20.1.8's `foldSingleElementStore`
  asserts on a vector element write,
  `load <N x T>` / `insertelement` at a computed index / `store` to the same
  address, when the index is an `and` or `urem` of a value it cannot prove is
  not poison and it cannot prove that nothing wrote to the vector in between,
  which includes giving up after 30 instructions. **This is an LLVM defect
  that does not need tangents**: the 20-line program in
  `LinksAtEveryWidth_LongSlotUpdate` (a slot of a `float64<8>` read, taken
  through twelve steps and written back) aborts a *plain* build at -O1 to
  -O4, on a compiler built without Enzyme too, because the optimiser reuses
  the earlier load and the arithmetic then sits between load and store.
  (The earlier text here said a plain build keeps the three instructions
  adjacent. It does not.) A derivative makes it far more likely, since every
  lane's shadow load, insert and store go in between: the Harmony Engine
  reached it at 8 lanes, and after a first fix (freezing the index) again at
  16: some indices in the IR Enzyme was given no longer carried the freeze,
  most likely because InstCombine folds the freeze of a loop counter into the
  counter's start value (inferred from the IR, not proven).
  Tangent builds now never form the triple: an element written at a computed
  index is stored straight into its slot (`getelementptr` + scalar `store`,
  the form VectorCombine is trying to produce; `addAssignToReference`). The
  Harmony Engine rig links at 16 lanes, and its link at 8 lanes fell from 87
  to 25 CPU seconds. **Plain builds are not changed and still abort on that
  program shape**; whether to give them the same code is a separate decision
  (it changes the code of every plain build that writes a vector element at a
  computed index).
- Integer `umin` / `smin` no longer print "cannot handle (forward) unknown
  intrinsic" (Enzyme patch 6); their derivative was, and is, zero.
- **The 2-lane back-end abort.** Before the in-place element writes, the
  Harmony Engine rig and the gate rig died at exactly 2 lanes and -O4 in
  LLVM's AArch64 code generator (`MachineOperand.h:370`, "This is not a
  register operand!", in MachineCopyPropagation's `CopyTracker::clobberRegUnit`
  while it forgets a copy-like instruction whose operand is not a register).
  The Harmony rig linked at 1 and 3 to 8 lanes at -O4 and at 2 lanes at -O1
  to -O3; the gate rig at 1, 4 and 8 lanes at -O4 and at 2 lanes at -O3. With
  the element writes stored in place both rigs link at 2 lanes and -O4.
  Narrowed with a throw-away build that could switch things off, on the
  Harmony rig with the old element writes: without the fast-maths *target*
  options (`applyFastMathTargetOptions`) it still aborts; without the SLP
  vectoriser, which is on only with fast maths, it links. So the trigger was
  the SLP vectoriser pairing the two lanes' shadow inserts into the Harmony
  Engine's 60-wide vectors, at the one level where it runs, and code that is
  no longer generated. The defect in the prebuilt LLVM's back end is still
  there; the instruction was not isolated (no debug information in the
  prebuilt library), it was not reduced to a small program, and verifying IR
  cannot catch a back-end assertion.

Diagnosis: `CMAJ_TANGENT_DUMP_IR=/some/prefix` writes `<prefix>.before.ll`
(what Enzyme is given) and `<prefix>.after.ll` (with the derivative, before
the final optimisation); `CMAJ_ENZYME_DEBUG=1` turns on Enzyme's own prints.
`cmaj generate --target=llvm --targetFormat=ir` prints the optimised IR of a
plain build.

## Costs (measured 2026-11-19, arm64, -O4, CPU time)

`advanceWithTangents()` against `advance()`, and the link:

| Program | Lanes | Cost ratio | Link |
|---|---|---|---|
| Glia Neuron | 8 | 7.3 – 8.2× (2.3 → 18.4 CPU ms per second of audio) | 0.93 CPU s |
| Glia Accumulator | 8 | 4.0× | 0.29 CPU s |
| Glia Interneuron | 8 | 5.1× | 0.15 CPU s |
| Harmony Engine (alone) | 8 | 10.3× (20 → 210) † | 55 s wall † |
| Harmony Engine rig | 1 / 8 / 16 | 2.6× / 27.5× / 58.0× (13.6 → 35 / 381 / 772) | 8.8 / 25.1 / 55.5 CPU s |
| Groove + Harmony gate rig | 1 / 2 / 4 / 8 | 1.25× / 1.69× / 2.71× / 5.12× (166 → 208 / 281 / 447 / 834) | 10.8 / 12.1 / 16.5 / 27.4 CPU s |
| Groove + Harmony session (1.2 MB of source) | 8 | 8.3× (192 → 1588) | 73 – 74 CPU s (24 / 33 / 42 / 169 at 1 / 2 / 4 / 16 lanes) |

† measured in the morning, before vector element writes were stored in place
(which cut the Harmony rig's link at 8 lanes from 87 to 25 CPU s, the
session's from 105 – 108 to 74, and the session's cost at 8 lanes from 9.2×
to 8.3× on the same benchmark). The three node rows were not re-measured either.

The session's shadow therefore needs about 1.6 CPU seconds per second of
audio at 8 lanes: a trainer replays windows, it does not keep up with the
live program.

## How it is built

`LLVMCodeGenerator::createTangentFunction` (in `cmaj_LLVMGenerator.h`) runs
after code generation and before the optimisation pipeline:

0. The module is simplified first: LLVM's -O2 pipeline with the loop
   vectoriser, the SLP vectoriser and the unroller off
   (`Pipeline::beforeDifferentiation`), so that Enzyme is given scalar loops.
   Only this pass has them off. The pipeline every build ends with
   (`Pipeline::program`) keeps LLVM's defaults at every level, loop
   vectorisation and unrolling on, and adds the SLP vectoriser with fast
   maths (`getPipelineTuningOptions`; `PlainBuildVectorisesLoops_*` reads the
   optimised IR of a loop at each level).
1. It asks Enzyme (`EnzymeCreateForwardDiff`, vector mode with width N) for
   the derivative of `advanceBlock (state, io, frames)` (or `advanceOneFrame`)
   with `state` and `io` **duplicated** — each gets a shadow block per lane —
   and `frames` constant.
2. It exports a C-callable wrapper, `advanceWithTangents (state, void* tangentStates[N],
   io, void* tangentIOs[N] [, frames])`, that loads the per-lane pointers into
   the `[N x ptr]` aggregate Enzyme's vector-mode signature takes.
3. Enzyme's simplified clone of the function it differentiated
   (`preprocess_advanceBlock`) is erased; left in the module it was optimised
   and compiled as a second copy of the whole program.
4. The module is verified (see *Widths and links*).
5. The whole module then goes through the usual optimisation passes and the
   bitcode cache.

In a tangent build the code generator also stores a vector element written at
a computed index straight into its slot (see *Widths and links*). A plain
build goes through none of this: its output is bit-identical to that of a
compiler built without Enzyme and without the tangent changes (checked on the
Neuron and the Groove chain rig at -O1, -O2, -O3, the default level and -O4,
and on the whole session at -O3 and -O4).

`LLVMEngine::JITInstance` allocates N shadow copies of the state and IO blocks
(aligned like the originals), seeds by writing into the shadow state at the
value endpoint's offset (`StreamUtilities::getValueEndpointStructMemberName`),
delivers pending seeds at the start of `advanceWithTangents`
(`JITInstance::deliverPendingSeeds`), and reads tangent outputs from the
shadow IO blocks.

## Constraints

- **Width is a link-time constant.** Changing it means relinking (the cache
  makes repeats fast). Round up to a bucket and leave spare lanes unseeded.
- **Memory.** N × (state size + IO size). A state holding large lookup tables
  pays for N copies of them, even though their tangent is zero.
- **Piecewise programs.** Branches, clamps, `min`/`max`, `select` and integer
  casts differentiate as the branch taken (zero through a saturated clamp).
  A hard threshold has no derivative; put a smooth proxy in the loss instead.
- **Fast maths.** `-O4` relaxes floating-point semantics for the derivative
  as well as the program; derivatives remain consistent with the program
  as compiled. It also means the program inside a tangent build is not, bit
  for bit, the plain build: the module was simplified once more before
  differentiation and fast maths lets the optimiser re-associate what it then
  finds. Measured over 4 s of the Groove chain rig's `hatVm` (peak 116.5): a
  plain build against an 8-lane build's `advanceWithTangents()` differ on
  about half the frames by at most 9.9e-14, and so do the 8-lane build's own
  `advance()` and `advanceWithTangents()` (two functions, optimised
  separately). At -O3 and below every output stream of the Neuron and of the
  chain rig is bit-identical across all three. A shadow at -O4 follows the
  live program closely; it does not replay it exactly.
- **Not thread-safe with `advance`.** As with state snapshots, the tangent
  calls must come from the rendering thread or under the host's own lock.

## Tests

`cmaj unit-test --tangents` runs the Tangents category alone
(`tools/command/Source/unit_tests/cmaj_TangentUnitTests.h`, 128 tests):

- a gain's tangent equals its input; a graph-level value's seed reaches the
  node it feeds; a smoother's and a delay line's tangents carry across frames
  and blocks; a plain build's snapshot restores into a lane build; unseeded
  lanes stay zero; programs without lanes report width 0;
- a finite-difference check for every intrinsic and code shape the Glia
  engines use, at the default level and at -O4;
- seeding: set-then-seed keeps the knob, a pending ramp is left alone, and
  `SeedAfterWarmRestoreReachesTheCache_*` (float32 and float64 knobs, a
  graph, a knob a hair off zero, both optimisation levels) checks a cached
  coefficient after a state round-trip in every order of restore, set and
  seed, with two lanes on one knob and with a second seed on the same
  performer; `SeedMovesASettledKnobToItsNeighbourAndBack` pins the exact
  values;
- where a seed may put a knob: `SeedAtARangeEdgeMovesTheKnobInward_*`,
  `SeedAtTheTopOfTheRangeKeepsTheGradient[_O4]`,
  `SeedLeavesAKnobAtZeroWhereItIs_*`, `SeedAtZeroReachesTheNode[_GraphLevel]`,
  `SeedLeavesChoicesAndWholeNumberStepsAtTheirEdge`,
  `SeedLeavesNonFiniteKnobsAlone_*`,
  `SeedReturnsTheSmallestKnobsToTheirOwnBits`,
  `ResetClearsTheLanesAndThePendingSeeds`;
- two pinned limits, so that they are decisions and not surprises:
  `SeedAtZeroAfterWarmRestoreMissesTheCache_*` and
  `HostEventLeavesTheLanesStale_KnownLimit`;
- `LinksAtEveryWidth_*`: programs that once aborted the link, at 1, 2, 3, 4,
  8 and 16 lanes and at the default level, -O4 and -O0. `LongSlotUpdate` is
  the reduced VectorCombine program; a build of it without lanes aborts, so
  its reference is a one-lane build's `advance()`;
- `PlainBuildVectorisesLoops[_O0 … _O4]`: the optimised IR of a plain build's
  loop holds vector arithmetic at every level above -O0 (not a tangent test;
  it guards the pipeline split the tangent work introduced).

`CMAJ_TANGENT_BENCH_SOURCE=…` adds a benchmark and finite-difference check on
any single-file processor or graph; the options are documented at the top of
the benchmark in the test file. Seeded the trainer's way on a real node, in
one command:

```sh
CMAJ_TANGENT_BENCH_SOURCE=~/Glia/patches/Neuron/Neuron.cmajor \
CMAJ_TANGENT_BENCH_WIDTH=8 CMAJ_TANGENT_BENCH_PARAMS=bias,tau,temperature,ahpDecayRate \
CMAJ_TANGENT_BENCH_WARMUP=0.25 CMAJ_TANGENT_BENCH_SECONDS=0.5 CMAJ_TANGENT_BENCH_TOLERANCE=1 \
cmaj unit-test --tangents
```

`CMAJ_TANGENT_BENCH_WIDTH=1,2,4,8` links and checks the source once per
width. A non-finite lane fails the test; it is never reported as zero.
