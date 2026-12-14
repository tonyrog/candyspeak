# varp annotations

`utils/candyspeak_varp.erl` translates a program to a varp `system`, so that a
property can be **proved** for every run rather than tested on a few. What to
prove, what the world can do and how its sensors can fail is said in the
program with `#annotate varp`. Like every `#annotate` it is inert: the
compiler skips it and nothing of it reaches a ROM.

    candyspeak_varp:file("demo/home.csp").        % -> demo/home.varp
    varp bmc --induction demo/home.varp           % prove it

The usual way in is candid's **solver** pane (see `doc/candid.md` in candid),
which asks varp about one line at a time. varp is found as
`~/erlang/varp/priv/varp.sh`, or set `VARP_SH`.

## Syntax

There are two forms.

    #annotate varp <kind> "<condition>"          // a property, as a string
    #annotate varp <signal> key=value key ...    // something about one signal

The condition is candyspeak, parsed by candyspeak's own parser and read with
the program's names. A name the model does not have is an error, not a free
guess: a property over a guess proves nothing.

The key/value form is the one `#annotate panel` uses: `key=value`, an
integer (`offset=-40`), a word (`stuck0=true`) or a key alone (`noise`, which
is `noise=true`).

## Properties

| kind | meaning |
|---|---|
| `invariant "C"` | C holds in every step of every run. All invariants become one varp `invariant`, together with `St != FAILSAFE`. |
| `assume "C"` | the world never does anything else: C is taken to hold in every step. |
| `reach "C"` | some run gets to a cycle where C holds. One per program; the solver's `reach` replaces it. |
| `eventually "C"` | every run gets there (varp's bounded liveness). One per program. |
| `inputs "..."` | how a set of inputs can move, see below. |

`invariant` and `assume` read the **committed state**, what a rule's guard
reads. A `reach` reads **one cycle**, see below. Edges and `X'` are a cycle's,
so they are refused in an invariant or an assume. Say them as a reach, or as
a solver line.

A condition may also be varp's own **count**, as the whole string:

    #annotate varp assume "[LTE 1](!K1, !K2, !K3, !K4)"   // at most one key down

`LTE GTE LT GT EQ NEQ` with a number, and `ONE NONE ALL ANY PARITY ODD EVEN`
without one. Each argument is a candyspeak condition.

### A cycle

A reach, and every line of the solver, is about one cycle. Its names are what
that cycle reads: a state or an output the value the cycle starts with, an
input the sample it takes. More forms say the rest of the cycle:

- `X'`, or `after(X)`, is what the cycle leaves X at. `(A || B)'` primes the
  whole expression, so `HallLight'` means "this cycle turns the hall light on".
- `rising(I)` and `falling(I)` are between the last sample and this one. In
  the first cycle the pin is at rest.
- `A => B` is `!(A) || (B)`.

A reach found at step t is reached in cycle t.

## inputs

    #annotate varp inputs "K1 K2 K3 K4 : low, down <= 1, events <= 1"

First the names, then what is counted over them in every cycle:

| count | over |
|---|---|
| `down` | the ones held |
| `events` | the ones pressed or let go since the last sample |
| `presses`, `releases` | each of those alone |

Each is followed by `<= < == >= >` and a number. `low` says the inputs are
active low: held is 0, and a press is a falling edge. `high`, the default,
says the other. Getting it wrong leaves a model with no run at all (three
buttons at rest are three held, and `down <= 1` forbids it), and the solver
then names the annotation.

With fault modes (below) `inputs` is about the world: its names mean
`X.true`.

## Fault modes

    #annotate varp Enable stuck0 delay=3 invert
    #annotate varp Temp stuck=4095 offset=-40 frozen min=0 max=4000
    #annotate varp faults max=1

A signal with fault modes has two values. **`X.true`** is what the sensor
should give, the world. **`X`** is what the program reads: `X.true` unless a
fault is active. A property may name either. `X.true` on a signal with no
fault modes is X itself.

| mode | signal | what the program reads |
|---|---|---|
| `stuck0`, `stuck1` | digital | 0, 1 |
| `stuck=V` | any | V, for example 4095 for an open NTC |
| `frozen` | any | what it read the step before the fault, from then on |
| `invert` | digital | `!X.true` |
| `offset=D` | analog | `X.true + D`, held inside the input's range |
| `drift=R` | analog | `X.true` plus an offset that starts at 0 and moves at most R a step |
| `noise` | any | anything, chosen again every step |
| `delay=N` | any | `X.true` N steps late (N ≤ 16), as if it had always been what it is at the start |
| `min=A max=B` | any | not a fault: the range of `X.true` |

When several are active on one signal, `noise`, `stuck0`, `stuck1`, `stuck`
and `frozen` replace the value, in that order. `drift`, `offset`, `invert`
and `delay` change `X.true` in turn, `delay` first.

Every mode is **allowed** or not for the whole run, and an allowed one becomes
**active** at some step, chosen by varp, and stays active (`noise` is chosen
again every step). `faults max=K` bounds how many may be allowed, and the
default is 1. The solver's line `faults K` asks the lines after it with
another K.

Allowed rather than active is what makes the question monotone. If a property
can break with the set S allowed, it can break with every larger set too. So
the smallest sets that break it, the minimal cut sets, are well defined.

In a trace a fault reads as `Enable.stuck0` (active) and
`Enable.stuck0.allowed`, and the world as `Enable.true`.

One signal's modes may be on several lines, one to switch off without the
other: they are read as one line.

Refused: a fault on a signal a program rule writes, on a pin read with
`rising()` or `falling()`, and a mode the signal's kind does not have
(`invert` on an analog, say). A signal the world writes (see below) may have
faults.

## Switching annotations off

An annotation commented out is off: `// #annotate varp DoorClosed stuck1`.
No tool reads it, but candid's editor shows it as the card it is, with ✕ and
dimmed, and `-` or a double click on its number switches it on and off again,
as with a rule. That is how to choose among fault modes and options without
losing them. Only `varp` and `panel` lines are taken: `// #annotate says ...`
is prose.

## A world

(A simulation's `set_fault(X, mode) ? G` — a fault that comes when something
happens in the world, see the manual's "Faults (host only)" — is **not** in the
model: varp proves in a world where it never happens, and the header of the
generated file lists those lines. A fault varp reasons about is written here.)


A simulation beside the program (`X.sim.csp`, `csp --sim`) can be the model of
its world: `candyspeak_varp:model(File, [{sim, Sim}])`, or candid's solver
pane while a simulation is loaded and on. Its rules run in every state, in the
program's cycles; an input it writes follows it instead of being free, and what
it does not write -- a button, its own `#digital Block in` -- stays free. An
answer then holds in that world, and the pane says which (`-- in X.sim.csp`).
See the manual, "Proving in a world".

An input the world writes may have fault modes. The simulation then writes and
reads `X.true`, and the program reads `X` through the faults: the sensor between
the two. The property is best said over the world (`DoorPos == 0`, not
`DoorClosed`), since that is what a fault cannot lie about.

    $ demo/hiss_fault: !(MotorUp || MotorDn) || DoorPos == 0
                       DoorClosed stuck0 stuck1, faults max=1
    one switch          broken in 19 cycles: stuck1 while the doors open
    two, both needed    proved, 1-induction

With two switches the motor needs both, and when they disagree the elevator
stops in EMERGENCY with SensFault lit.

## Cycle time

    #annotate varp dt max=20 min=10

says how long a cycle can take, in milliseconds: `u_dt`, the time that passes
before each step, is assumed to be at most `max` and at least `min` in every
step. Either may be left out. Without it a cycle takes any time, and a property
that depends on the program being run often enough cannot be proved: one long
cycle and a box on a conveyor slides past a sensor's 50 mm window unseen.

    $ belt.csp, belt.sim.csp: Pos <= 2100
    no dt                 broken in 6 cycles: 512, 768, 821 ms, past the window
    dt max=20 min=10      proved, 10-induction
    dt max=20             not within 14, not proved

A proof with it holds for a program that the hardware runs at least every `max`
ms: a requirement on the board, written next to the program. `min` is there for
induction: with cycles of 1 ms a box crawls the last 50 mm in 50 cycles, and the
induction would have to look that far back.

## hidden

    #annotate varp Debug hidden

leaves `Debug` out of the traces. It is not the panel's `hidden`, which hides
a widget.

## What the model is

- **One cycle is one varp step.** Rules read the committed state and write
  the next. Several rules writing one variable become a chain where **the last
  one wins**, and one that nothing writes in a cycle keeps its value.
- **Inputs are free** in every step: a sensor, a `#variable` no rule writes,
  an input buffer's bytes and `.rx`. A frame is seen the cycle after it is
  taken in, so no rule sees one in `INIT`. A `#field` over an input buffer is
  its bits of those bytes, in the order the runtime reads them (`big` counts
  from the top of each byte), signed when the field is.
- **`#param`s are frozen**: free at the start, then constant, so a proof holds
  for every setting. The solver takes them at their declared values.
- **`#local`s** are inlined where they are read.
- **Stores wrap at the declared width**, as in the runtime: varp's
  `wrap(E, T)` keeps the low bits and reads them as the variable's type, so
  `Sh = (Sh << 2) | (1 + B)` on a `Sh:10` keeps its low ten bits and an 8-bit
  `N + 1` goes from 255 to 0.
- **Floats are Q16.16**, as the fixpoint build has them: a `32/fixpoint`
  state. A literal is the very Q16.16 value the runtime gets (IEEE bits
  correctly rounded, then to the nearest, halves away from zero), so `0.1` is
  6554/65536 and three of them are `0.300018310546875`. `*` keeps the floor of
  the product. `/` truncates toward zero, and division by zero gives 0, as
  `fix_div` does. `trunc()` truncates toward zero, and `round()` rounds halves
  away from zero. `min`, `max`, `abs`, `clip` and `sign` (on integers too)
  work as in the runtime: a float anywhere makes the call float. An integer
  that meets a float is shifted up sixteen bits in an int32, as CVTIF does,
  so one that does not fit in 16 bits wraps there. A store wraps at ±32768. Since `+` and `-`
  are modular, they may overflow on the way. What `*`, `/`, a comparison, a
  function, `trunc()` or `round()` reads is wrapped first, as the int32 the
  runtime has there. The IEEE build is not modelled yet.
- **Edges on variables**: `rising(V)` on a `#variable` is its truth changing
  at the last commit, kept as `u_e_V`, last cycle's value.
- **Timers**: whether a timer runs and how long it has run, and one input
  `u_dt`, the milliseconds that pass before each step, the same for every
  timer and any amount (see Cycle time). `timeout(T)`, `T.fired`, `T` and
  `elapsed(T)` read
  from them. `T = 1` starts a timer over and `T = 0` stops it.
  - **A period a rule writes** (`T.period = X`) is a state of its own. The
    runtime holds the time that has passed against the new period in the next
    cycle, and does not start the timer over. Cutting the period below what
    has passed makes it fire in that next cycle.
  - **`progress(T)`** compared with a constant N/2^k becomes
    `2^k * elapsed(T)` against `N * period`. It is exact in both the Q16.16
    and the IEEE builds when period · 2^k ≤ 65536 and the period is below
    32768 ms. Any other `progress()` is free.
  - **A timer whose period is not a number** is not modelled. A `#param`
    counts, at its declared value with `{params, fixed}`. A period write that
    may be negative or wider than 28 bits leaves the timer out too.
- **Objects** are flattened: every member once per instance (`EnDb.Hold`),
  each instance with its own `State`, and the instance line's bindings as the
  runtime makes them. A member no rule writes keeps its declared number: only
  the instance line could change it.
- **Variables that hold one or two numbers**: when the initial value and
  every value a rule stores are constants, as for an `in` member bound to a
  number. One number is read as that number. With two, `X * E` and `X / E`
  become `X == A ? A * E : B * E`, so each branch multiplies by a constant.
  X stays a state, so a trace still shows it. A member the instance line
  binds is written by its INIT alone, and the instance starts in INIT, so a
  rule of the instance that runs outside INIT reads it as the bound number.
- **`FAILSAFE`** is never left.

**What is not modelled is free, never dropped.** Arrays, integer `/`, a
shift by a variable, and part writes other than `.period` are not
translated. A variable such a rule writes becomes an input, free in every
step. A guard the model cannot read becomes a free choice (`L26?` in a trace,
`u_free…` in the model). The model then does more than the program does, so a
proof still holds, while a trace may be one the program cannot make. The
solver's **replay** shows which (`doc/candid.md`).

## The answers

| answer | means |
|---|---|
| reached in cycle N, with a trace | a run gets there |
| never (proved by N-induction) | no run does. With N = 0 the rules alone rule it out. |
| not within k cycles, not proved | neither; a larger k may find a run or a proof |
| no transitions | the model has no run of two steps, so any proof would say nothing. When it is an annotation that does it, the answer names it. |

## Known gaps

- `u_dt` may be 0 for ever: time can stand still. That makes `eventually`
  weak, and lets a trace debounce five samples in no time.
- No property can measure time between two events without a timer in the
  program.
- `progress()` only against N/2^k.
- Integer intermediates are exact: an int32 sum that overflows before a
  comparison reads it is not wrapped there, as it is in Q16.16.
- Fault modes: finding the minimal cut sets, and proving that redundant
  sensors (`#annotate varp same "A B"`, one world, independent faults) mask or
  detect a fault, are planned, not built.
