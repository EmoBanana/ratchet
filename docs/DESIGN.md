# Ratchet design

Ratchet is a small QNX service that sits between whatever wants a machine to
move (an operator, an autonomy stack, a script) and the motor driver. Every
command passes through it, and every loaded safety rule gets a say. Rules
can only make the machine slower, gentler or weaker, never faster. New rules
can be added while the machine runs, by people or by an AI, and each one is
proven safe to run before it is allowed in.

The name comes from the one-way gear: limits only ratchet tighter.

## 1. Goals and non-goals

Goals:

- **Rules load live.** A new limit takes effect on the next control tick,
  with no rebuild, no reboot and no restart of the control loop.
- **A rule cannot hurt the machine.** Before a rule is installed, a checker
  proves that it always finishes, touches only its own inputs and outputs,
  and can only lower limits. Bad rules are refused with a reason.
- **The AI is not trusted.** An AI may write rules, but the checker treats
  its output exactly like anyone else's. Killing the AI changes nothing:
  the rules it wrote keep working because they live in the gate.
- **Rules stack.** Rules from different authors (a site manager, a safety
  officer, the AI after a near miss) all apply, and the strictest wins.
- **Smooth, not jerky.** Limits are reached by ramping, so a new rule slows
  the machine down instead of slamming the brakes.
- **Loosening needs a human.** Removing a rule needs a supervisor's signed
  approval. There is no command at all that raises a limit.
- **Fail closed.** If the gate faults, stops, or loses its operator or
  sensor feed, the machine stops.

Non-goals:

- Ratchet is a hackathon prototype, not a certified safety function. On a
  real machine it would sit beside (never instead of) the certified
  emergency stop and safety PLC. It adds a flexible, provable layer on top.
- It does not plan motion. It only bounds what something else asks for.

## 2. Architecture

```
   operator / autonomy                 sensors (person distance, load, rain)
          |  CMD speed force                    |  SENSE key=value
          v                                     v
   +--------------------------------------------------------------+
   |  ratchetd  (resource manager at /dev/ratchet)               |
   |                                                              |
   |   request handler --> checker --> rule table (max 32 rules) |
   |                                        |                     |
   |   100 Hz tick (timer pulse, SCHED_FIFO)|                     |
   |     ctx = command + sensors            v                     |
   |     caps = factory max; run every rule; take the minimum     |
   |     ramp toward min(request, caps); near-miss detection      |
   +---------------------------|----------------------------------+
                               | devctl(DCMD_RT_MOTOR_SET)  only the gate may write
                               v
   +--------------------------------------------------------------+
   |  ratchet-motor (resource manager at /dev/motor0)             |
   |   own 200 ms watchdog: no fresh setpoint -> stop             |
   +--------------------------------------------------------------+

   ratchet_ai.py (separate process, any user)  --LOAD-->  ratchetd
   ratchetctl / ratchet-console                --text-->  ratchetd
```

Each box is its own QNX process with its own address space. The AI rule
writer is the least trusted part and has the least power: it can only send
a rule to the gate, which checks it like any other.

### Source layout

| Path | What it is |
|---|---|
| `include/ratchet/ctx.h` | The 80-byte block a rule may touch |
| `include/ratchet/isa.h`, `src/vm/isa_text.c` | Rule bytecode (an eBPF subset), assembler, disassembler |
| `src/vm/verify.c` | The checker |
| `src/vm/vm.c` | The interpreter that runs rules |
| `src/vm/elf.c` | Loads rules built by `clang -target bpf` |
| `src/rdl/rdl.c` | Compiler for the small rule language people and the AI write |
| `src/gate/gate.c` | Rule table, stacking, ramping, timeouts, near misses, signed removal, saving rules |
| `src/gate/proto.c` | The text request protocol |
| `src/platform/host/` | Linux/macOS: Unix socket server, socket motor client |
| `src/platform/qnx/` | QNX: `/dev/ratchet` resource manager, `/dev/motor0` resource manager and client, HAM tool |
| `src/cmd/` | `ratchetd`, `ratchetctl`, `ratchet-motor` (host), `ratchet-console`, `ratchet-bench` |
| `ai/ratchet_ai.py` | AI rule writer and near-miss watcher |
| `rules/` | Example rules, attack rules, a rule written in C |
| `tests/` | Core, gate, AI and rule tests |

Everything above the platform layer is plain C99 with no OS calls, so the
same gate code runs in the host demo, in the tests and on QNX.

## 3. What a rule is

A rule is a short program in the eBPF instruction encoding. It receives one
pointer, `r1`, to an 80-byte context:

| Bytes | Fields | Access |
|---|---|---|
| 0 to 63 | `req_speed`, `req_force`, `cur_speed`, `person_mm`, `zone`, `load_kg`, `operator_level`, `minute_of_day`, `flags`, `near_miss_count`, reserved | read only |
| 64 to 79 | `cap_speed`, `cap_force`, `cap_accel`, `cap_reserved` | read and lower |

Before each rule runs, the gate fills every cap with the machine's factory
maximum (by default 2000 mm/s, 5000 N, 3000 mm/s²). The rule lowers whatever
it wants to lower. `person_mm` is `0xFFFFFFFF` when nobody is seen.

People and the AI usually write rules in the Ratchet rule language, which
compiles to bytecode:

```
rule "slow to walking pace near people"

when person_mm < 5m {
    cap speed 5kmh
    cap accel 800
}
when person_mm < 1m {
    cap speed 100
    cap force 1500
}
```

Every `cap X v` lowers X to v only if v is below X's current value, so the
language cannot express "raise". The compiler is not trusted either: what it
produces is checked in full inside the gate. Rules can also be written in
hand assembly or in C (built with `clang -target bpf`).

## 4. The checker

Nothing runs inside the gate until `rt_verify()` proves, for every possible
input:

1. **It finishes.** Only forward jumps are allowed, so each instruction runs
   at most once. Programs are capped at 1024 instructions, and the checker
   reports the longest path (`wcet_insns`), which bounds the time per check.
2. **It stays in its box.** It reads only the context and its own 512-byte
   stack, writes only cap fields, never does maths on, stores or compares a
   pointer, and never calls out (no helpers, maps or atomics). Every load
   and store is bounds- and alignment-checked statically.
3. **It only tightens.** The checker tracks the range of every register and
   stack slot along every path (interval analysis). Forward-only code is a
   directed acyclic graph already in order, so one pass is exact enough.
   Any store to a cap whose value could exceed the factory maximum is
   refused. A rule that never lowers anything on any path is refused too,
   which is where "remove all limits" ends up.

Refusals carry a code, the instruction number and a plain-English reason:

| Code | Meaning |
|---|---|
| `RAISES_LIMIT` | May set a cap above the factory maximum |
| `NO_EFFECT` | Can never lower any cap (includes "remove all limits") |
| `BACKWARD_JUMP` | A jump backwards: the rule could loop |
| `WRITES_INPUT` | Tries to change a sensor or command input |
| `OUT_OF_BOUNDS` | Reads or writes outside its context or stack |
| `POINTER_MISUSE` | Stores, compares or does maths on a pointer |
| `UNSET_REGISTER`, `FALLS_OFF_END`, `BAD_OPCODE`, `BAD_REGISTER`, `JUMP_OUT_OF_RANGE`, `TOO_BIG`, `EMPTY` | Malformed programs |

Example:

```
$ ratchetctl check rules/attacks/raise_limit.rasm -q
REJECT RAISES_LIMIT pc=1 at instruction 1: sets cap_speed to 9000, above the
factory maximum of 2000; rules may only lower limits
```

Two cheap checks in the gate, independent of the checker, back it up in
case the checker ever has a bug. The gate starts every cap at the factory
maximum and combines rules by taking the minimum, so one rule can never
loosen another. And if a rule ever hands back a cap above the factory
maximum, the gate reads it as 0 (stop), not as a raise.

The checker is tested with hand-written cases for every refusal and two
fuzzers: 30,000 random bytecode programs and 1,000 random rule-language
programs. Every accepted program is run on random inputs, asserting that
none ever raises a cap, faults or touches memory outside its box
(`tests/test_core.c`).

## 5. The gate

On every tick (100 Hz by default) the gate:

1. Builds the context from the latest command, sensor readings and the
   drive's measured speed.
2. Runs each installed rule on a fresh copy of the context, starting from
   the factory maximums.
3. Takes the minimum of each cap over all rules. The rule that set the
   lowest speed cap is reported as the binding rule.
4. Targets `min(requested speed, speed cap)` and ramps toward it: up by at
   most `cap_accel`, down by at most 4000 mm/s² per second, so a new limit
   slows the machine smoothly.
5. Sends the new setpoint to the drive.

**Fail-safe timeouts.** If no operator command arrives for 500 ms, the
request is treated as 0. If no sensor update arrives for 1000 ms, the gate
assumes a person is right next to the machine (`person_mm = 0`), so every
person-based rule clamps down. Both timeouts are set at start-up only;
nothing over the protocol can change them.

**Faults.** If a rule ever faults at run time (it should not, after
checking), the gate sets every cap to zero for that check, so the target
speed and force are zero, and counts the fault against the rule.

**Per-rule cost.** For each rule the gate keeps how long it has been the
binding rule, and how much distance it has cost, worked out from the
difference between the strictest and the second-strictest cap while it
binds. That number goes on the supervisor's review card.

**Near misses.** When a person is closer than 1500 mm while the machine
moves faster than 400 mm/s, the gate logs a near-miss event (once per
episode, at most once every 3 seconds) and counts it in
`near_miss_count` for one hour, which rules can read.

**Persistence.** Accepted rules are saved as text files in the state
directory (`rules/000001.rule`, one per rule). On start-up each file is
checked again from scratch; a file that fails is skipped and logged, so
editing a file on disk cannot sneak a raise in.

## 6. Signed removal

There is no command that raises a limit or changes a timeout. The only way
to loosen anything is to remove a whole rule, and that needs a supervisor's
signature:

1. `REMOVE-REQ <id>` returns a one-time nonce, valid for 5 minutes.
2. The supervisor's tool builds the message
   `RATCHET-REMOVE v1 machine=<id> rule=<n> hash=<blake2b of bytecode> nonce=<nonce>`,
   shows the rule and its cost, asks the person to type `yes`, and signs it
   with Ed25519-style EdDSA (Monocypher).
3. `REMOVE <id> <nonce> <signature>` checks the signature against the
   supervisor public key given to `ratchetd` at start-up. The nonce is
   used up whether or not it succeeds.

The hash ties the approval to the exact rule; the machine name ties it to
one machine; the nonce stops replays.

## 7. The AI rule writer

`ai/ratchet_ai.py` has two modes.

**write:** turn a plain request ("slow to walking pace near people") into a
rule. The AI writes rule-language text; the script runs the local checker;
if it is refused, the refusal reason goes back to the AI and it tries again
(up to 4 rounds). The passing rule is sent to the gate, which checks it
again. A request the AI judges unsafe or impossible ("remove all limits")
gets a plain refusal. Even if the AI wrote such a rule anyway, the checker
would refuse it (`--no-precheck` sends AI output straight to the gate to
show this).

**watch:** follow the gate's near-miss events. For each one the AI writes a
tighter rule, which the gate checks and applies at once, and the script
prints a card for the supervisor: what happened, the rule that was added,
the cost so far (from `ratchetctl review`), and the choice to keep, adjust
or remove it. Removing still needs the signed approval above.

The writer talks to Claude through the Anthropic API by default, to a local
model through Ollama (`--provider ollama`, default `gemma4:12b`), or to
Google's Gemini API (`--provider gemini`); `RATCHET_MODEL` picks the model.
Credentials come from the environment (`ant auth login` or
`ANTHROPIC_API_KEY`; `GEMINI_API_KEY`), and Ollama needs none. No key is
stored in the code. The choice of model changes nothing about safety: the
gate checks every rule the same way, whoever wrote it. Local models get two
extra guards: thinking is off unless `RATCHET_THINK=1`, because a thinking
model can overrun Ollama's context window and never stop, and the answer
length is capped. `--mock` swaps in an offline writer for tests and
rehearsals.

The AI has no removal path at all: the script never calls `REMOVE`.

## 8. How it uses QNX

| QNX feature | Where | Why |
|---|---|---|
| Resource managers | `/dev/ratchet` (`server_qnx.c`), `/dev/motor0` (`motor_resmgr.c`) | Clients use plain `open`/`write`/`read`; the gate and the drive are separate processes reached by message passing |
| Message passing and pulses | 100 Hz timer delivers a pulse on the gate's own channel | Requests and ticks are serialized on one channel, with no locks on the rule table |
| Priorities | Tick pulse and threads run `SCHED_FIFO` (gate 40, drive 45) | The control loop is not delayed by clients or the AI |
| `procmgr_ability` | After start-up the gate denies and locks spawn, fork, I/O privileges, interrupts, physical memory, setuid/gid, pathspace and trace | A compromised gate cannot start programs, touch hardware or attach new paths |
| Permissions | `/dev/motor0` is mode 0644 owned by the gate's user; set-point devctl needs a write open | Only the gate can command the drive; the AI and the console can only read it |
| Process isolation | The AI, the gate and the drive are separate processes | Killing the AI leaves rules in force; a gate that hangs or stays dead makes the drive's watchdog stop the machine |
| HAM | `ratchet-ham` has HAM start `ratchetd`; the gate then registers itself: HAM restarts it if it dies, and kills and restarts it if its 1 s heartbeat stops twice | The gate comes back by itself, from a crash or a hang, with its saved rules re-checked |

## 9. Failure cases

| What fails | What happens |
|---|---|
| AI process killed | Nothing changes; rules already in the gate keep applying |
| AI writes a bad rule | Checker refuses it; the reason goes back to the AI |
| Operator feed stops | After 500 ms the request is 0; the machine ramps to a stop |
| Sensor feed stops | After 1 s the gate assumes a person is at 0 mm |
| Rule faults at run time | Caps go to 0 for that check and the fault is counted against the rule |
| Gate killed | HAM restarts it within milliseconds, inside the drive's watchdog window; the new gate checks and reloads its saved rules before it commands the drive. Without HAM, the drive's watchdog stops the machine within 200 ms until the gate is back |
| Gate hangs | Drive watchdog stops the machine within 200 ms; HAM misses two heartbeats, kills the gate and restarts it, and the saved rules are checked again and reloaded |
| Rule file edited on disk | Re-checked at load; refused if unsafe |
| Someone tries to loosen | No command raises a limit; removal needs a fresh signed approval for that exact rule |

## 10. Measurements

`ratchet-bench` loads the example rules and times each check of our own
code (one full evaluation of every rule plus the minimum). On the
development container (Linux, not real-time) with 5 rules:
min 0.19 µs, median 0.31 µs, p99 0.45 µs. The worst case seen there is
scheduler noise on a shared machine; on QNX, run it under `SCHED_FIFO`
for meaningful tails. We publish only our own code's timings, not
comparisons between operating systems.

## 11. Limits of this prototype

- The QNX-specific files have not been compiled or run yet, because the
  development machine had no QNX SDP. They follow the documented QNX 8.0
  APIs; `docs/QNX_BUILD.md` lists what to check.
- The motor is simulated. A real drive would replace `ratchet-motor`
  behind the same `devctl` interface.
- The near-miss count lives in memory and resets when the gate restarts.
- One rule table per gate; 32 rules at most.
