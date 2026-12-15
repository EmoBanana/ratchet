# Ratchet

**Machines that get safer every day by themselves.**

Ratchet is a safety layer for QNX that sits between a machine (an excavator, a robot arm) and its motors. Anyone can add a safety rule while the machine runs: a site manager, a safety officer, or an AI that writes a stricter rule after a near miss. Every rule is compiled to eBPF bytecode and proven safe by a verifier on the QNX target before it loads, and rules can only ever make the machine slower, gentler or weaker. Like the gear it is named after, limits only turn one way.

Built for the **QNX Global Hackathon 2026, Low-level Software**: two QNX resource managers, an I2C bus driver built with the QNX driver development kit's I2C framework, an eBPF verifier and interpreter in C, and a gate that QNX's High Availability Manager brings back after a crash or a hang.

**Demo video:** _link to be added_

[Why](#why) · [How it works](#how-it-works) · [Why Low-level Software](#why-low-level-software) · [Architecture](#architecture) · [Judge it yourself](#judge-it-yourself) · [Run it on QNX 8.0](#run-it-on-qnx-80) · [Tests](#tests) · [Limits](#honest-limits)

## Why

Safety limits on machines today are fixed when the firmware ships. When something nearly goes wrong on site, the fix is a report and maybe a firmware update months later. Letting an AI react faster is worse: nobody can prove what a model will tell a motor to do.

| | Fixed limits in firmware | An AI in the control loop | Ratchet |
| --- | --- | --- | --- |
| Who can add a rule | the vendor, in the next release | the model, unchecked | anyone, live: site manager, safety officer, or an AI |
| What stops a bad rule | testing before release | nothing | the verifier, before the rule loads; a rule can only lower limits |
| After a near miss | a report | whatever the model decides | the AI writes a stricter rule, it is checked and in force within seconds, and a supervisor keeps or removes it |
| Loosening a limit | a firmware change | one prompt away | only with a supervisor's signed, one-time approval |
| If the safety software crashes or hangs | depends on the product | depends on the product | the motor controller's own watchdog stops the machine within 200 ms, and HAM restarts the gate with every saved rule checked again |

## How it works

```mermaid
flowchart LR
  A["Plain words, or a logged near miss"] --> B["Rule in Ratchet's rule language"]
  B --> C["Compiled to eBPF bytecode"]
  C --> D{"Verifier on the QNX target"}
  D -- "refused, with the reason" --> B
  D -- "accepted" --> E["Gate: every 10 ms, the strictest rule wins"]
  E --> F["Drive /dev/motor0"]
  F --> G["I2C bus driver /dev/i2c0"]
  G --> H["Motor controller, own 200 ms watchdog"]
```

1. **A rule.** Someone writes a rule, or asks the AI for one in plain words: "slow to walking pace near people". After a near miss, the AI's watcher asks for a stricter rule by itself, with the real distance and speed from the gate's log.
2. **Bytecode.** The rule is compiled to a small program in the eBPF instruction format: `when person_mm < 5m { cap speed 5kmh }` becomes about a dozen instructions.
3. **Proof.** The verifier in the gate checks every path: the program always finishes (with a worst case it prints), reads only its own inputs, writes only its own limits, and can only lower them. A refusal comes back with a plain reason, which the AI gets to fix its rule.
4. **Live.** An accepted rule applies on the next 10 ms control tick. No rebuild, no restart. All rules run on every tick and the strictest limit wins, so rules from many authors stack without conflicts.
5. **Smooth.** The gate eases the machine down to a new limit instead of slamming the brakes, and names the rule that is limiting it.
6. **Fail closed.** The drive reaches its motor over an I2C bus. The motor controller stops the machine by itself if commands stop for 200 ms, and HAM brings a crashed or frozen gate back with its saved rules checked again.

A rule:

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

What the verifier says about it, on the QNX target:

```
$ ./ratchetctl check rules/walking_pace_near_people.rdl
     0: mov r0, 0
     1: ldxw r2, [r1+person_mm]
     2: jge r2, 5000, +10  ; -> 13
     3: mov r2, 1388
   ...
    25: exit
ACCEPTED: 26 instructions, at most 26 run per check
  can lower speed to between 100 and 1388
  can lower force to between 1500 and 1500
  can lower accel to between 800 and 800

$ ./ratchetctl load rules/remove_all_limits.rdl
REJECT NO_EFFECT pc=-1 this rule can never lower any limit, so loading it would
change nothing. A rule that tries to raise or remove limits ends up here: limits
can only be removed by a supervisor's signed approval
```

## Why Low-level Software

Everything that keeps the machine safe runs on the QNX target, below the AI:

- **An I2C bus driver built with the QNX driver development kit.** [`i2c-ratchet-motor`](src/platform/qnx/i2c_motor_chip.c) is built on QNX's I2C driver framework, `libi2c-master`. The framework supplies `main()` and the `/dev/i2c0` resource manager; Ratchet supplies the bus functions through `i2c_master_getfuncs()`. A motor-controller chip sits at address 0x40 on that bus ([register map](include/ratchet/i2c_motor.h)), and the drive reaches it with the standard `DCMD_I2C_SENDRECV` devctl, as it would a real chip on a board's I2C bus. The chip is simulated; see [limits](#honest-limits).
- **Two resource managers.** The gate is `/dev/ratchet` ([`server_qnx.c`](src/platform/qnx/server_qnx.c)). The drive is `/dev/motor0` ([`motor_resmgr.c`](src/platform/qnx/motor_resmgr.c)), mode 0644: only the gate's user may open it for writing and send set-points, so the AI and the console can only read it.
- **A real-time control tick.** The gate's tick is a timer pulse delivered at `SCHED_FIFO` priority 40, 100 times a second.
- **Least privilege.** After start-up the gate drops its spawn, fork, I/O, interrupt, physical memory, setuid/gid, pathspace and trace abilities with `procmgr_ability()`, and locks them.
- **An eBPF verifier and interpreter in C.** No dependencies beyond a small crypto library ([`src/vm/`](src/vm)). Every accepted rule has a proven worst case in instructions per check.
- **HAM, for crashes and hangs.** The gate registers itself with QNX's High Availability Manager: HAM restarts it if it dies, and kills and restarts it if its one-second heartbeat stops twice. The new gate checks every saved rule again before it commands the drive.
- **Signed removal.** Removing a rule needs a supervisor's Ed25519 signature over that exact removal, used once and with an expiry. Nothing else can loosen a limit.
- **Two architectures.** Builds for x86_64 (QEMU) and aarch64le (ARM boards such as a Raspberry Pi 4).

## Architecture

```mermaid
flowchart LR
  subgraph Laptop
    AI["AI rule writer: Claude, Ollama or Gemini"]
    KEY["Supervisor key: signs removals"]
  end

  subgraph QNX["QNX 8.0 target"]
    CTL["ratchetctl"]
    CON["ratchet-console"]
    GATE["ratchetd at /dev/ratchet: verifier, eBPF interpreter, 100 Hz tick"]
    HAM["HAM"]
    DRV["ratchet-motor at /dev/motor0"]
    I2C["i2c-ratchet-motor at /dev/i2c0: libi2c-master"]
    CHIP["Motor controller at 0x40, 200 ms watchdog (simulated)"]
  end

  AI -- "ssh: check, load" --> CTL
  KEY -- "signed approval" --> CTL
  CTL --> GATE
  CON -- "person sensor, operator, reads state" --> GATE
  CON -- "reads" --> DRV
  GATE -- "devctl: set-point" --> DRV
  DRV -- "DCMD_I2C_SENDRECV" --> I2C
  I2C --> CHIP
  HAM -- "restarts on crash or hang" --> GATE
```

- **Rule language** ([`src/rdl/`](src/rdl)): `when` blocks, `cap` limits, units such as `5kmh` and `3m`, compiled to eBPF bytecode.
- **Verifier and interpreter** ([`src/vm/`](src/vm)): the checker, the interpreter, an assembler for hand-written rules and an ELF loader for rules compiled from C.
- **Gate** ([`src/gate/`](src/gate)): stacking, ramping, timeouts, near misses, saved rules and signed removal, plus the request protocol.
- **QNX platform** ([`src/platform/qnx/`](src/platform/qnx)): the two resource managers, the I2C bus driver, the drive's link to the gate, and HAM.
- **Programs** ([`src/cmd/`](src/cmd)): `ratchetd` (the gate), `ratchetctl`, `ratchet-motor` (the drive), `ratchet-console` (the live screen), `ratchet-bench`.
- **AI** ([`ai/ratchet_ai.py`](ai/ratchet_ai.py)): writes rules from plain words, feeds the checker's refusal back to the model, and watches for near misses.
- **Rules** ([`rules/`](rules)): example rules, attack rules the verifier must refuse, and a rule written in C.

## Judge it yourself

Everything below runs on Linux or macOS without QNX, an API key or a network. The host build uses the same verifier, gate and rules as the QNX build, with Unix sockets in place of the resource managers.

```sh
make && make test
demo/start.sh                       # simulated drive + gate
./build/ratchet-console             # live screen: w walk in, a walk away, s surprise, q quit
```

In a second terminal:

```sh
./build/ratchetctl check rules/examples/walking_pace_near_people.rdl   # the eBPF bytecode and the verdict
./build/ratchetctl load rules/examples/walking_pace_near_people.rdl    # press w in the console: it slows
./build/ratchetctl load rules/examples/remove_all_limits.rdl           # refused: NO_EFFECT
./build/ratchetctl load rules/attacks/raise_limit.rasm                 # refused: RAISES_LIMIT
python3 ai/ratchet_ai.py --mock write "gentler moves in the rain"
python3 ai/ratchet_ai.py --mock watch          # press s in the console: a near miss, then a stricter rule
demo/stop.sh
```

Try to break it: write your own rule in [`rules/`](rules) syntax, or hand-write bytecode like the files in [`rules/attacks/`](rules/attacks), and see whether anything that raises a limit, loops, or touches memory it shouldn't gets past `ratchetctl check`. [docs/TUTORIAL.md](docs/TUTORIAL.md) walks through a first rule.

**With a real model.** Drop `--mock`. `--provider` (or `RATCHET_PROVIDER`) picks where it runs:

- `claude` (the default): `pip install anthropic`, then `ant auth login` or set `ANTHROPIC_API_KEY`.
- `ollama`: a local model through [Ollama](https://ollama.com), by default `gemma4:12b`. Nothing leaves the machine and no key is needed.
- `gemini`: Google's Gemini API. Set `GEMINI_API_KEY`.

`--model` (or `RATCHET_MODEL`) picks the model. No key is stored in this repository, and the gate trusts no model: every rule is checked the same way, whoever wrote it.

## Run it on QNX 8.0

```sh
source ~/qnx800/qnxsdp-env.sh
make -f qnx/Makefile                 # x86_64 for QEMU; ARCH=aarch64le for ARM boards
```

Copy `build-qnx/x86_64/` to `/data/ratchet` on the target, then start the I2C bus driver, the drive and the gate:

```sh
./i2c-ratchet-motor &                              # /dev/i2c0, motor controller at 0x40
./ratchet-motor --owner-uid 0 --i2c /dev/i2c0 &    # /dev/motor0
ham/ham &                                          # QNX's HAM, copied from the SDP (QNX_BUILD.md section 6.2)
./ratchet-ham "/data/ratchet/ratchetd --state /data/ratchet/state --supervisor-key /data/ratchet/keys/supervisor.pub"
```

From the laptop, `demo/qnx-restart.sh TARGET` does all of this, starting HAM too. The full step-by-step setup with QEMU, HAM, the supervisor's key and signed removal is in [docs/QNX_BUILD.md](docs/QNX_BUILD.md).

**On a Mac with an Apple chip.** QNX's tools need Linux, so `docker/qnx-shell.sh` opens a Linux build box in Docker, and the QNX target runs in QEMU straight on the Mac. This is how Ratchet was built and tested; see [section 8](docs/QNX_BUILD.md#8-on-a-mac-with-an-apple-chip).

## Tests

| Command | What it checks |
| --- | --- |
| `make test` | All of the below on the host |
| `build/test_core` | The checker, the interpreter and the rule compiler: 115 checks, plus two fuzzers (30,000 random bytecode programs and 1,000 random rule-language programs; each accepted one is run on random inputs to confirm it never raises a limit) |
| `build/test_gate` | Stacking, ramping, timeouts, near misses, faults, saved rules, and signed removal: a bad signature, a signature over other text, a replay and an expired approval are all refused (34 checks) |
| `tests/test_ai.py` | The AI fix loop with a scripted writer, and the Ollama and Gemini request formats against a fake server (34 checks) |
| `tests/test_rules.sh` | Every example rule gets its expected verdict (`remove_all_limits` refused as `NO_EFFECT`), and every attack rule is refused with its reason: `RAISES_LIMIT`, `BACKWARD_JUMP`, `WRITES_INPUT` and an out-of-bounds read. A rule compiled from C is checked too when clang can target BPF |
| `test_core`, `test_gate` on QNX | The same checks on the QNX 8.0 target |

On the QNX 8.0 x86_64 target in QEMU, both test programs pass, and the full demo runs end to end with a local Gemma 4 model: the AI's rules, the refusals, the near-miss rule, the console, the gate frozen and killed under HAM, the drive over I2C, and signed removal.

## Technology

- **QNX 8.0 SDP:** resource managers (`iofunc`, `dispatch`), pulses and timers, `SCHED_FIFO`, `procmgr_ability()`, the High Availability Manager, and the I2C driver framework (`libi2c-master`).
- **eBPF instruction format**, with Ratchet's own verifier and interpreter in C.
- **Monocypher** for Ed25519 signatures on removals.
- **Python 3** for the AI rule writer, with Claude, Gemma 4 through Ollama, or Gemini.
- **QEMU** and **Docker** to build and run QNX from a Mac.

## Honest limits

- **The motor-controller chip is simulated.** The I2C bus driver and the chip on it run in software, because the QEMU target has no I2C hardware. On a board you would run the board's own I2C driver and point `ratchet-motor --i2c` at it, and a real chip would need its own register map in place of [`i2c_motor.h`](include/ratchet/i2c_motor.h).
- **The person sensor and the operator are simulated** by `ratchet-console`, from your key presses. The gate's decisions, the verifier and the AI's rules are real.
- **Timings come from an emulator.** `ratchet-bench` prints Ratchet's own per-check timings, but on QEMU they say little about real hardware.
- **Tested on QNX 8.0 x86_64 in QEMU.** The aarch64le build compiles but has not been run on a board.
- **A prototype, not a certified safety function.** On a real machine Ratchet would add to, never replace, the certified emergency stop.

## Documents

| | |
| --- | --- |
| [docs/DESIGN.md](docs/DESIGN.md) | How it works: the verifier, the gate, stacking, near misses, signed removal, QNX features |
| [docs/TUTORIAL.md](docs/TUTORIAL.md) | Codelab: write your first tighten-only rule |
| [docs/QNX_BUILD.md](docs/QNX_BUILD.md) | Build and run on QNX 8.0 in QEMU, on a Raspberry Pi, or from a Mac |

## Related

The same idea, that a guard refuses anything outside what a person approved and changes can only tighten it, runs through two earlier projects by the same author: [Etherate](https://github.com/EmoBanana/etherate), where an agent that moves money runs under a guard that refuses anything outside one signed card, and [Séance Proxy](https://github.com/EmoBanana/seance-proxy), where an AI agent's lines can only be tightened and only allowed answers ever come back.

## Licence

MIT, see [LICENSE](LICENSE). Includes Monocypher 4.0.2
(`third_party/monocypher/`, under its own licence in `LICENCE.md`).
