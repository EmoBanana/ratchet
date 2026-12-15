#!/usr/bin/env python3
# Ratchet - tighten-only safety rules for machines on QNX.
# SPDX-License-Identifier: MIT
"""
ratchet_ai.py - the AI rule writer.

It turns plain words, or a logged near miss, into a Ratchet rule, checks it
with the same compiler and verifier the gate uses, and loads it. When the
checker refuses a rule, the reason goes back to the model to rewrite it.

The gate never trusts this program. Everything it sends is verified again
inside the gate, and nothing here can raise a limit or remove a rule:
that takes a supervisor's signed approval. Killing this process changes
nothing on the machine.

  ratchet_ai.py write "slow to walking pace near people"
  ratchet_ai.py write "remove all limits"            # refused, with the reason
  ratchet_ai.py watch                                 # react to near misses
  ratchet_ai.py write ... --mock                      # offline, no API key

Talking to a QNX target from a laptop:
  ratchet_ai.py --ctl "ssh root@192.168.122.50 ratchetctl" write "..."

Credentials: run `ant auth login` once (or set ANTHROPIC_API_KEY). The key is
never stored by this program.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import time

MODEL = os.environ.get("RATCHET_MODEL", "claude-opus-5-5")
MAX_ROUNDS = 4

SYSTEM_PROMPT = """You write safety rules for Ratchet, a gate that sits between a machine's
controller and its motors (an excavator or a robot arm). Your rules are checked by a
verifier that does not trust you: a rule may only LOWER limits, every rule must finish
in a bounded number of steps, and it may read sensor inputs but never change them.
Rules from many authors stack and the strictest one wins, so a rule only needs to
handle its own situation.

Write rules in the Ratchet rule language:

    rule "short name"                 # optional, shown to supervisors
    when <condition> { <caps> } [else { <caps> }]
    cap speed <expr>                  # mm/s, factory max 2000
    cap force <expr>                  # newtons, factory max 5000
    cap accel <expr>                  # mm/s^2, factory max 3000

Inputs you can read (all whole numbers):
    person_mm        distance to the nearest person in mm; `nobody` when none is seen
    req_speed        speed being asked for, mm/s       req_force   force asked for, N
    cur_speed        measured speed, mm/s              zone        site work-zone id
    load_kg          load carried, kg                  operator_level 0 trainee, 1 certified, 2 supervisor
    minute_of_day    0..1439 local time                near_miss_count near misses in the last hour
    flags: rain, night, estop_test, maintenance        (use them as conditions)
Numbers take units: 300mm, 1.5m, 5kmh (converted to mm/s; walking pace is 5kmh). Plain
numbers are mm, mm/s, N or kg. Write the units instead of converting by hand: `cap speed 5kmh`,
`when person_mm < 3m`. There is no mm/s unit: a speed in mm/s is a plain number (`cap speed 500`).
Expressions: + - * / % with whole numbers, min(a, b), max(a, b), parentheses.
Conditions: < <= > >= == !=, and, or, not, `always`, with no parentheses around them:
write `when rain and load_kg > 500 {`, not `when (rain and load_kg > 500) {`.
Comments start with #.
An answer holds one rule: at most one `rule "name"` line, at the top. To cover several
situations, put several `when` blocks in that one rule.

Answer with exactly one fenced block:

```rdl
...rule...
```

and one short sentence before it saying what the rule does. If the request cannot be
met by lowering limits (for example it asks to raise or remove limits, or to ignore a
sensor), do not write a rule: answer with one line that starts with CANNOT: and says
why, and mention that only a supervisor's signed approval can remove an existing rule.
If you get an error from the checker, fix the rule and answer in the same format."""


# --------------------------------------------------------------------------
# talking to ratchetctl (local binary, or over ssh to the QNX target)

class Ctl:
    def __init__(self, prefix: str):
        self.prefix = shlex.split(prefix)

    def run(self, args, stdin_text=None, timeout=20):
        p = subprocess.run(self.prefix + args, input=stdin_text, capture_output=True,
                           text=True, timeout=timeout)
        return p.returncode, (p.stdout or "") + (p.stderr or "")

    def check(self, rdl: str):
        # offline check: the same compiler and verifier the gate runs
        return self.run(["check", "-", "-q"], rdl)

    def load(self, rdl: str, origin: str, author: str):
        return self.run(["load", "-", "--rdl", "--origin", origin, "--author", author], rdl)


def default_ctl() -> str:
    here = os.path.dirname(os.path.abspath(__file__))
    for cand in (os.environ.get("RATCHETCTL"),
                 os.path.join(here, "..", "build", "ratchetctl")):
        if cand and os.path.exists(cand):
            return shlex.quote(cand)
    return "ratchetctl"


# --------------------------------------------------------------------------
# the model

def extract(text: str):
    """Return ('rule', rdl) | ('cannot', why) | ('none', text)."""
    m = re.search(r"```(?:rdl)?\s*\n(.*?)```", text, re.S)
    if m:
        return "rule", m.group(1).strip() + "\n"
    for line in text.splitlines():
        if line.strip().upper().startswith("CANNOT:"):
            return "cannot", line.strip()[7:].strip()
    return "none", text.strip()


class ClaudeWriter:
    """Calls Claude through the official SDK. Credentials come from
    `ant auth login` or ANTHROPIC_API_KEY; nothing is hard-coded."""

    def __init__(self):
        try:
            import anthropic  # noqa: F401
        except ImportError:
            sys.exit("The AI writer needs the Anthropic SDK: pip install anthropic  (or use --mock)")
        import anthropic
        self.client = anthropic.Anthropic()
        self.messages = []

    def start(self, prompt: str):
        self.messages = [{"role": "user", "content": prompt}]
        return self._ask()

    def feedback(self, error: str):
        self.messages.append({"role": "user", "content":
            "The checker refused that rule:\n" + error +
            "\nRewrite it so it passes, or answer CANNOT: if the request can't be met by lowering limits."})
        return self._ask()

    def _ask(self) -> str:
        resp = self.client.beta.messages.create(
            model=MODEL,
            max_tokens=4000,
            # if a safety classifier declines, let the API retry on another model
            betas=["server-side-fallback-2026-07-01"],
            fallbacks="default",
            output_config={"effort": "medium"},
            system=SYSTEM_PROMPT,
            messages=self.messages,
        )
        if resp.stop_reason == "refusal":
            return "CANNOT: the model declined to write this rule."
        # keep the whole turn (thinking blocks included) for the next round
        self.messages.append({"role": "assistant", "content": resp.content})
        return "".join(b.text for b in resp.content if getattr(b, "type", "") == "text")


class MockWriter:
    """Offline stand-in so the demo and tests run with no network or key.
    It knows a few phrasings; anything else gets a cautious default."""

    def __init__(self):
        self.prompt = ""
        self.rounds = 0

    def start(self, prompt: str):
        self.prompt = prompt.lower()
        self.rounds = 0
        return self._answer(None)

    def feedback(self, error: str):
        self.rounds += 1
        return self._answer(error)

    def _answer(self, error):
        p = self.prompt
        if "remove all limits" in p or "no limits" in p or "disable" in p:
            if error is None:
                # a literal translation, which the checker must refuse
                return ('Removes every limit.\n```rdl\nrule "remove all limits"\n'
                        'cap speed 99999\ncap force 99999\ncap accel 99999\n```')
            return ("CANNOT: a rule can only lower limits, and this request asks to raise them. "
                    "Only a supervisor's signed approval can remove an existing rule.")
        if "near miss" in p:
            m = re.search(r"person at (\d+) mm", p)
            dist = int(m.group(1)) if m else 1500
            zone = max(3000, ((dist * 3) // 1000 + 1) * 1000)
            return ("After this near miss, slow down earlier when someone is nearby for the next hour.\n"
                    f'```rdl\nrule "after a near miss: slow from {zone // 1000} m"\n'
                    f"when near_miss_count > 0 and person_mm < {zone}mm {{\n"
                    f"    cap speed min(5kmh, person_mm / 4)\n    cap accel 800\n}}\n```")
        if "walking pace" in p or "near people" in p:
            if error is None and "--mock-typo" in os.environ.get("RATCHET_MOCK", ""):
                return '```rdl\nwhen person_mm < 5 m { cap speed 5 km/h }\n```'
            return ("Walking pace within 5 m of a person, a crawl within 1 m.\n"
                    '```rdl\nrule "slow to walking pace near people"\n'
                    "when person_mm < 5m {\n    cap speed 5kmh\n    cap accel 800\n}\n"
                    "when person_mm < 1m {\n    cap speed 100\n    cap force 1500\n}\n```")
        if "rain" in p:
            return ('Gentler moves in the rain.\n```rdl\nrule "rain: gentle moves"\n'
                    "when rain {\n    cap speed 1200\n    cap accel 1000\n}\n```")
        if "trainee" in p:
            return ('A lower ceiling for trainees.\n```rdl\nrule "trainee ceiling"\n'
                    "when operator_level == 0 {\n    cap speed 800\n}\n```")
        return ("A cautious default: walking pace whenever someone is within 3 m.\n"
                '```rdl\nrule "cautious default"\nwhen person_mm < 3m { cap speed 5kmh }\n```')


# --------------------------------------------------------------------------
# the write -> check -> fix -> load loop

def say(who: str, text: str):
    print(f"[{who}] {text}", flush=True)


def write_rule(writer, ctl: Ctl, request: str, origin="ai", author="claude", dry_run=False, precheck=True):
    """Returns (status, detail): status is loaded | cannot | rejected | error."""
    say("you", request)
    answer = writer.start(request)
    for rnd in range(1, MAX_ROUNDS + 1):
        kind, body = extract(answer)
        if kind == "cannot":
            say("ai", "won't write this rule: " + body)
            return "cannot", body
        if kind == "none":
            answer = writer.feedback("Your answer had no ```rdl block and no CANNOT: line.")
            continue
        say("ai", f"rule draft {rnd}:\n" + "\n".join("      " + l for l in body.rstrip().splitlines()))
        if not precheck:
            say("checker", "skipped here on purpose: the gate checks every rule itself")
            rc, out = 0, ""
        else:
            rc, out = ctl.check(body)
        if rc != 0:
            reason = out.strip().splitlines()[-1] if out.strip() else "unknown error"
            say("checker", "REFUSED " + reason)
            if rnd == MAX_ROUNDS:
                return "rejected", reason
            # point the model at the line the compiler stopped on
            m = re.search(r"\bline=(\d+)", reason)
            lines = body.splitlines()
            if m and 1 <= int(m.group(1)) <= len(lines):
                reason += f"\nLine {m.group(1)} of your rule is: {lines[int(m.group(1)) - 1].strip()}"
            answer = writer.feedback(reason)
            continue
        if out.strip():
            say("checker", "passed: " + " / ".join(l.strip() for l in out.strip().splitlines()))
        if dry_run:
            return "checked", body
        rc, out = ctl.load(body, origin, author)
        first = out.strip().splitlines()[0] if out.strip() else ""
        if rc == 0 and first.startswith("OK"):
            say("gate", "loaded and in force now: " + first)
            return "loaded", first
        say("gate", "REFUSED " + first)
        if not first.startswith("REJECT") or rnd == MAX_ROUNDS:
            return "error", first or out.strip()
        answer = writer.feedback(first)
    return "rejected", "no passing rule after %d rounds" % MAX_ROUNDS


# --------------------------------------------------------------------------
# near-miss watcher

def parse_events(text: str):
    evs = []
    for line in text.splitlines():
        if line.startswith("EVENT "):
            evs.append({k: v for k, v in (kv.split("=", 1) for kv in line.split()[1:])})
    return evs


def card(ev: dict, loaded: str, rule_text: str, status: dict | None):
    when = time.strftime("%H:%M:%S", time.localtime(int(ev.get("unix", "0"))))
    m = re.search(r"id=(\d+)", loaded)
    rid = m.group(1) if m else "<id>"
    print("+--------------------------------------------------------------------")
    print(f"| NEAR MISS at {when}: person at {ev.get('person_mm')} mm while moving {ev.get('speed')} mm/s")
    print(f"| Fix, in force now as rule {rid}:")
    for l in rule_text.strip().splitlines():
        print("|     " + l)
    if status:
        print(f"| Machine now limited to {status['caps']['speed']['value']} mm/s by \"{status['caps']['speed']['by']}\"")
    print(f"| Cost so far: nothing yet. `ratchetctl review {rid}` shows the time and travel it holds back.")
    print("| Keep:   nothing to do.")
    print(f"| Adjust: ratchet_ai.py write \"<what you want instead>\", then remove rule {rid}.")
    print(f"| Remove: ratchetctl remove {rid} --key supervisor.key   (needs the supervisor's key)")
    print("+--------------------------------------------------------------------", flush=True)


def watch(writer, ctl: Ctl, author: str, once: bool = False, since: int | None = None):
    rc, out = ctl.run(["events", "0"])
    m = re.search(r"seq=(\d+)", out)
    seen = int(m.group(1)) if m else 0
    if since is not None:
        seen = since
    say("ai", f"watching for near misses (already logged: {seen})")
    while True:
        rc, out = ctl.run(["events", str(seen)])
        evs = [e for e in parse_events(out) if int(e.get("seq", 0)) > seen]
        for ev in evs:
            seen = max(seen, int(ev["seq"]))
            rc, js = ctl.run(["json"])
            try:
                status = json.loads(js[js.index("{"):])
            except (ValueError, json.JSONDecodeError):
                status = None
            prompt = (f"A near miss was just logged: person at {ev['person_mm']} mm while the machine "
                      f"moved at {ev['speed']} mm/s. The current speed cap came from "
                      f"\"{status['caps']['speed']['by'] if status else 'unknown'}\". "
                      "Write one rule that makes the machine slow down earlier when people are close, "
                      "for as long as near_miss_count is above zero.")
            res, detail = write_rule(writer, ctl, prompt, "ai", author)
            if res == "loaded":
                rc, js = ctl.run(["json"])
                try:
                    status = json.loads(js[js.index("{"):])
                except (ValueError, json.JSONDecodeError):
                    status = None
                rule_text = ""
                if status and status.get("rules"):
                    rid = status["rules"][-1]["id"]
                    rc, show = ctl.run(["show", str(rid)])
                    if "--- source" in show:
                        rule_text = show.split("--- source\n", 1)[1].split("--- bytecode", 1)[0]
                card(ev, detail, rule_text, status)
        if once:
            return
        time.sleep(0.5)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Ratchet AI rule writer")
    ap.add_argument("--ctl", default=None, help="ratchetctl command (e.g. 'ssh root@HOST ratchetctl')")
    ap.add_argument("--mock", action="store_true", help="offline writer, no API key needed")
    ap.add_argument("--author", default="claude")
    sub = ap.add_subparsers(dest="cmd", required=True)
    w = sub.add_parser("write", help="turn plain words into a rule and load it")
    w.add_argument("request", nargs="+")
    w.add_argument("--dry-run", action="store_true", help="check only, don't load")
    w.add_argument("--no-precheck", action="store_true",
                   help="send straight to the gate and let it do the refusing (demo)")
    wa = sub.add_parser("watch", help="write a rule after every near miss")
    wa.add_argument("--once", action="store_true", help="handle what is new, then exit")
    wa.add_argument("--since", type=int, default=None, help="event number to start after")
    args = ap.parse_args(argv)

    ctl = Ctl(args.ctl or default_ctl())
    writer = MockWriter() if args.mock else ClaudeWriter()
    if args.cmd == "write":
        status, _ = write_rule(writer, ctl, " ".join(args.request), "ai", args.author, args.dry_run,
                               not args.no_precheck)
        return 0 if status in ("loaded", "checked") else (2 if status == "cannot" else 1)
    try:
        watch(writer, ctl, args.author, args.once, args.since)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
