# Codelab: write your first tighten-only rule

**Time:** about 30 minutes. **You need:** a Linux or macOS machine with a C
compiler and `make`. A QNX 8.0 target is optional; every step works the
same there (see the note at the end).

By the end you will have:

- written a safety rule in plain text and watched the checker prove it safe,
- loaded it into a running gate without restarting anything,
- seen the checker refuse rules that raise a limit, loop or touch inputs,
- stacked two rules and seen the strictest win,
- written the same kind of rule in assembly and in C,
- removed a rule with a supervisor's signed approval.

## Step 1. Build Ratchet

```sh
git clone <this repository> ratchet && cd ratchet
make
make test        # optional: about 170 checks, all should pass
```

The tools land in `build/`:

| Tool | Job |
|---|---|
| `ratchetd` | The gate: runs rules on every control tick |
| `ratchet-motor` | A simulated motor drive with its own watchdog |
| `ratchetctl` | Talk to the gate: check, load, list, remove rules |
| `ratchet-console` | A live screen of the machine |

## Step 2. Know what a rule can see

A rule is a small function that runs 100 times a second. It gets one
block of memory, `ratchet_ctx_t` in `include/ratchet/ctx.h`:

- **Inputs, read only:** `req_speed` (what the operator asks for, mm/s),
  `cur_speed`, `person_mm` (nearest person, or `nobody`), `load_kg`,
  `operator_level` (0 trainee, 1 certified, 2 supervisor), `zone`,
  `minute_of_day`, `near_miss_count`, and the flags `rain`, `night`,
  `maintenance`, `estop_test`.
- **Caps, which it may only lower:** `speed` (mm/s), `force` (N),
  `accel` (mm/s²).

Each cap starts at the machine's factory maximum: 2000 mm/s, 5000 N and
3000 mm/s² in this demo. A rule says "no more than this", and the gate
takes the lowest cap from all rules.

## Step 3. Write the rule

Make a file called `heavy.rdl`:

```
# My first tighten-only rule: a heavy bucket moves slower.
rule "heavy bucket"

when load_kg > 2000 {
    cap speed 600
}
```

That is the whole rule. Numbers can carry units: `1.5m`, `300mm`,
`5kmh`. Conditions can use `and`, `or`, `not`, and you can compute caps,
for example `cap speed person_mm / 4`.

## Step 4. Ask the checker

```sh
./build/ratchetctl check heavy.rdl
```

```
     0: mov r0, 0
     1: ldxw r2, [r1+load_kg]
     2: jle r2, 2000, +5  ; -> 8
     3: mov r2, 600
     4: ldxw r3, [r1+cap_speed]
     5: jge r2, r3, +2  ; -> 8
     6: stxw [r1+cap_speed], r2
     7: mov r0, 1
     8: exit
ACCEPTED: 9 instructions, at most 9 run per check
  can lower speed to between 600 and 600
```

You see the bytecode your rule compiled to (the eBPF instruction format)
and what the checker proved:

- every jump goes forward, so it always finishes, in at most 9 steps;
- it only reads its own inputs and only writes `cap_speed`;
- the only value it can ever write is 600, below the factory maximum.

Notice instructions 4 and 5: the compiler only writes the cap if 600 is
lower than what is already there. A rule cannot raise a cap even by
accident.

## Step 5. Get it wrong on purpose

Change `cap speed 600` to `cap speed 6000` and check again:

```
REJECT NO_EFFECT pc=-1 this rule can never lower any limit, so loading it
would change nothing. A rule that tries to raise or remove limits ends up
here: limits can only be removed by a supervisor's signed approval
```

The rule language only ever lowers, so 6000 can never take effect and the
rule would do nothing. The checker refuses it rather than load a rule that
looks like it does something. Put it back to 600.

Try the hand-made attacks that ship with the repository:

```sh
./build/ratchetctl check rules/attacks/raise_limit.rasm -q
./build/ratchetctl check rules/attacks/loop_forever.rasm -q
./build/ratchetctl check rules/attacks/write_input.rasm -q
./build/ratchetctl check rules/attacks/read_outside.rasm -q
```

Each is refused with its own reason: `RAISES_LIMIT`, `BACKWARD_JUMP`,
`WRITES_INPUT`, `OUT_OF_BOUNDS`. Open the files to see how each one tries
to cheat.

## Step 6. Start the machine

In terminal 1:

```sh
demo/start.sh            # starts the simulated drive and the gate
./build/ratchet-console  # live screen; it also plays the operator at 1800 mm/s
```

The console shows the operator's request, what the gate allows, the drive
speed and the gate log. Leave it open.

## Step 7. Load the rule live

In terminal 2:

```sh
./build/ratchetctl load heavy.rdl --author you
./build/ratchetctl sense load_kg=2500
```

The first command sends the rule to the gate, which checks it again (it
trusts nobody, including `ratchetctl`) and installs it. The second tells
the gate the bucket now holds 2.5 tonnes. Watch the console: "Gate allows"
drops to 600 with `by heavy bucket`, and the drive speed eases down to it.

Empty the bucket:

```sh
./build/ratchetctl sense load_kg=500
```

The cap goes back to the factory maximum and the machine speeds up again,
limited by the acceleration cap.

## Step 8. Stack two rules

Add a second rule from another author, `trainee.rdl`:

```
rule "trainee ceiling"
when operator_level == 0 {
    cap speed 800
}
```

```sh
./build/ratchetctl load trainee.rdl --author safety-officer
./build/ratchetctl sense load_kg=2500 operator_level=0
./build/ratchetctl status
```

Both rules apply. The trainee rule says 800, the heavy-bucket rule says
600, and the gate takes the lower: 600, `by heavy bucket`. Set
`load_kg=500` and the trainee ceiling of 800 takes over. No rule can undo
another, because the gate only ever takes the minimum.

`./build/ratchetctl list` shows each rule with how long it has been the
limiting rule (`binding_ms`) and roughly how much distance it has cost
(`lost_mm`). A supervisor sees the same numbers with
`./build/ratchetctl review 1`.

## Step 9. The same idea in assembly

Rules are eBPF bytecode, so you can write them by hand. `night.rasm`:

```
; slower at night, written by hand
    mov r0, 0
    ldxw r2, [r1+flags]
    jset r2, 2, night     ; flag bit 1 (value 2) means night
    exit
night:
    stw [r1+cap_speed], 1000
    mov r0, 1
    exit
```

```sh
./build/ratchetctl check night.rasm
```

`r1` points at the context; field names work as offsets. Change 1000 to
3000 and the checker answers `RAISES_LIMIT pc=4`: hand-written code gets
no free pass.

## Step 10. The same idea in C

If your clang has the BPF target, you can write rules in C. See
`rules/c/slow_near_people.c`:

```c
unsigned long long rule(ratchet_ctx_t *c)
{
    if (c->person_mm < 3000 && c->cap_speed > 500) {
        c->cap_speed = 500;
        return 1;
    }
    return 0;
}
```

```sh
clang -O2 -ffreestanding -target bpf -c rules/c/slow_near_people.c -o slow.o
./build/ratchetctl check slow.o
./build/ratchetctl load slow.o --name "slow near people (C)"
```

The gate checks clang's output exactly as it checks anything else.

## Step 11. Let the AI write one

```sh
python3 ai/ratchet_ai.py --mock write "gentler moves in the rain"
```

`--mock` uses an offline stand-in. Drop it to use a real model: Claude by
default (`pip install anthropic`, then `ant auth login` or
`ANTHROPIC_API_KEY`), `--provider ollama` for a local model such as
Gemma 4, or `--provider gemini` with `GEMINI_API_KEY` set. If the AI's rule is refused, the refusal reason goes back to it
and it tries again. Ask it to "remove all limits" and it declines; and if
it ever did write such a rule, the checker would refuse it.

## Step 12. Remove a rule the only way there is

Nothing can raise a limit. To loosen, a supervisor removes a whole rule
with a signed approval. `demo/start.sh` made a supervisor key pair in
`keys/`.

```sh
./build/ratchetctl remove 1 --key keys/supervisor.key
```

It shows the rule, asks you to type `yes`, signs an approval tied to this
machine, this exact rule and a one-time nonce, and sends it. Without the
right key, or with an old approval, the gate says no.

## Clean up

```sh
q in the console, then:
demo/stop.sh
```

## On QNX

Everything above works on the QNX target with the binaries from
`make -f qnx/Makefile`. The gate is at `/dev/ratchet` instead of a
socket, so `ratchetctl` needs no `--gate` option there. See
`docs/QNX_BUILD.md`.

## What you learned

- A rule is a tiny, provably bounded program that can only lower caps.
- The checker, not the author, decides what runs, whether the author is
  you, a colleague, clang or an AI.
- Rules stack by taking the strictest, so adding a rule is always safe.
- Loosening is a separate, signed, human step.
