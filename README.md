# Ratchet

**Machines that get safer every day by themselves.**

Ratchet is a safety layer for QNX that sits between a machine (an
excavator, a robot arm) and its motors. Anyone can add a safety rule while
the machine runs: a site manager, a safety officer, or an AI that writes a
stricter rule after a near miss. Every rule is proven safe before it loads,
and rules can only ever make the machine slower, gentler or weaker. Like
the gear it is named after, limits only turn one way.

- **Rules load live.** A new rule takes effect on the next 10 ms control
  tick. No rebuild, no restart.
- **Rules are proven, not trusted.** Each rule is a tiny program in the
  eBPF instruction format. A checker proves it always finishes, touches
  only its own inputs and outputs, and can only lower limits. "Remove all
  limits" is refused with a reason.
- **The AI is not trusted either.** It writes rules from plain words or
  after a logged near miss, and gets the checker's refusal back to fix its
  rule. Kill the AI and nothing changes: its rules live in the gate.
- **Rules stack.** Rules from many authors all apply; the strictest wins.
- **Smooth, not jerky.** The machine eases down to a new limit.
- **Loosening needs a human.** No command raises a limit. Removing a rule
  needs a supervisor's signed, one-time approval.
- **Fail closed.** If the gate dies, the drive's own watchdog stops the
  machine, and QNX's High Availability Manager brings the gate back with
  every saved rule checked again.

## A rule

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

```
$ ratchetctl load rules/examples/walking_pace_near_people.rdl
OK id=1

$ ratchetctl load rules/examples/remove_all_limits.rdl
REJECT NO_EFFECT pc=-1 this rule can never lower any limit, so loading it would
change nothing. A rule that tries to raise or remove limits ends up here: limits
can only be removed by a supervisor's signed approval
```

## Try it in five minutes (Linux or macOS)

```sh
make && make test
demo/start.sh                       # simulated drive + gate
./build/ratchet-console             # live screen: w walk in, a walk away, s surprise, q quit
```

In a second terminal:

```sh
./build/ratchetctl load rules/examples/walking_pace_near_people.rdl
python3 ai/ratchet_ai.py --mock write "gentler moves in the rain"
python3 ai/ratchet_ai.py --mock watch          # writes a rule after each near miss
demo/stop.sh
```

Drop `--mock` to use a real model. `--provider` (or `RATCHET_PROVIDER`)
picks where it runs:

- `claude` (the default): `pip install anthropic`, then `ant auth login` or
  set `ANTHROPIC_API_KEY`.
- `ollama`: a local model through [Ollama](https://ollama.com), by default
  `gemma4:12b`. Nothing leaves the machine and no key is needed.
- `gemini`: Google's Gemini API. Set `GEMINI_API_KEY`.

`--model` (or `RATCHET_MODEL`) picks the model. No key is stored anywhere in
this repository, and the gate trusts no model: every rule is checked the
same way, whoever wrote it.

## On QNX 8.0

```sh
source ~/qnx800/qnxsdp-env.sh
make -f qnx/Makefile                 # x86_64 for QEMU; ARCH=aarch64le for ARM boards
```

On the target the gate is a resource manager at `/dev/ratchet` and the
drive is a separate resource manager at `/dev/motor0` that only the gate
may command. The gate's control tick is a timer pulse at `SCHED_FIFO`
priority, it drops its spawn, fork, hardware and pathspace abilities after
start-up, and HAM restarts it if it dies or hangs.

Full step-by-step setup with QEMU: [docs/QNX_BUILD.md](docs/QNX_BUILD.md).
On a Mac, `docker/qnx-shell.sh` gives you the Linux build box that QNX's
tools need; see [section 8](docs/QNX_BUILD.md#8-on-a-mac-with-an-apple-chip).

## Documents

| | |
|---|---|
| [docs/DESIGN.md](docs/DESIGN.md) | How it works: checker, gate, stacking, near misses, signed removal, QNX features |
| [docs/TUTORIAL.md](docs/TUTORIAL.md) | Codelab: write your first tighten-only rule |
| [docs/QNX_BUILD.md](docs/QNX_BUILD.md) | Build and run on QNX 8.0 in QEMU, on a Raspberry Pi, or from a Mac |

## Layout

```
include/ratchet/   public headers (context, bytecode, checker, gate, protocol)
src/vm/            checker, interpreter, assembler, ELF loader
src/rdl/           rule language compiler
src/gate/          the gate and its request protocol
src/platform/      host (Unix sockets) and QNX (resource managers, HAM)
src/cmd/           ratchetd, ratchetctl, ratchet-motor, ratchet-console, ratchet-bench
ai/                AI rule writer and near-miss watcher
rules/             example rules, attack rules, a rule in C
tests/             core, gate, AI and rule tests
qnx/Makefile       QNX build
docker/            Linux build box for QNX tools on a Mac
```

## Tests

`make test` runs the checker tests and two fuzzers (30,000 random
bytecode programs and 1,000 random rule-language programs, each accepted
one run on random inputs to confirm it never raises a limit), the gate
tests (stacking, ramping, timeouts, near misses, faults, saved rules,
signed removal), the AI fix loop with a scripted writer, and every example
and attack rule.

## Status

Built for the QNX Global Hackathon 2026 (low-level software track).

- QNX 8.0: runs on a QNX 8.0 x86_64 target in QEMU. The tests pass there,
  and the demo works end to end: rules written by an AI and checked as eBPF
  bytecode by the verifier, the console, signed removal, and the gate
  restarted by HAM after a crash or a hang. Built for x86_64 and aarch64le.
- Low-level software: the drive reaches its motor through an I2C bus
  driver built with the QNX driver development kit's I2C framework
  (`libi2c-master`), with the motor-controller chip simulated on that bus.
  The gate and the drive are QNX resource managers.
- Mac with an Apple chip: tried and working. The QNX tools run in Docker
  and the QNX target in QEMU straight on the Mac
  ([docs/QNX_BUILD.md](docs/QNX_BUILD.md) section 8).
- Linux and macOS host builds: complete and tested.
- This is a prototype, not a certified safety function. On a real machine
  it would add to, never replace, the certified emergency stop.

## Licence

MIT, see [LICENSE](LICENSE). Includes Monocypher 4.0.2
(`third_party/monocypher/`, under its own licence in `LICENCE.md`).
