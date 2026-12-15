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

Choosing the model (--provider, or RATCHET_PROVIDER; --model, or RATCHET_MODEL):
  claude   the default. Run `ant auth login` once, or set ANTHROPIC_API_KEY.
  ollama   a local model through Ollama (default gemma4:12b): nothing leaves the
           machine and no key is needed. OLLAMA_HOST picks another server.
  gemini   Google's Gemini API. Set GEMINI_API_KEY.
No key is ever stored by this program.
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
import urllib.error
import urllib.parse
import urllib.request

DEFAULT_MODELS = {
    "claude": "claude-opus-5-5",
    "ollama": "gemma4:12b",
    "gemini": "gemini-3.8-flash",
}
MAX_ROUNDS = 4
FEEDBACK = ("The checker refused that rule:\n{}\n"
            "Rewrite it so it passes, or answer CANNOT: if the request can't be met by lowering limits.")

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


class WriterError(Exception):
    """The model could not be reached or answered with an error."""


def post_json(url: str, body: dict, headers: dict | None = None, timeout: float = 120) -> dict:
    """POST JSON and return the JSON answer, with only the standard library."""
    req = urllib.request.Request(url, data=json.dumps(body).encode(), method="POST",
                                 headers={"Content-Type": "application/json", **(headers or {})})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        detail = e.read().decode(errors="replace")
        try:
            err = json.loads(detail).get("error", detail)
            detail = err.get("message", str(err)) if isinstance(err, dict) else str(err)
        except (ValueError, AttributeError):
            pass
        raise WriterError(f"HTTP {e.code} from {urllib.parse.urlparse(url).netloc}: {detail.strip()[:300]}")
    except (urllib.error.URLError, TimeoutError, OSError) as e:
        raise WriterError(f"cannot reach {urllib.parse.urlparse(url).netloc}: "
                          f"{getattr(e, 'reason', e)}")


class ClaudeWriter:
    """Calls Claude through the official SDK. Credentials come from
    `ant auth login` or ANTHROPIC_API_KEY; nothing is hard-coded."""

    def __init__(self, model: str):
        try:
            import anthropic  # noqa: F401
        except ImportError:
            sys.exit("The Claude writer needs the Anthropic SDK: pip install anthropic  (or use --mock)")
        import anthropic
        self.client = anthropic.Anthropic()
        self.model = model
        self.author = "claude"
        self.messages = []

    def start(self, prompt: str):
        self.messages = [{"role": "user", "content": prompt}]
        return self._ask()

    def feedback(self, error: str):
        self.messages.append({"role": "user", "content": FEEDBACK.format(error)})
        return self._ask()

    def _ask(self) -> str:
        resp = self.client.beta.messages.create(
            model=self.model,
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


class OllamaWriter:
    """A local model served by Ollama (https://ollama.com), such as gemma4:12b.
    Nothing leaves the machine and no key is needed."""

    def __init__(self, model: str):
        host = os.environ.get("OLLAMA_HOST", "127.0.0.1:11434")
        if "://" not in host:
            host = "http://" + host
        self.url = host.rstrip("/") + "/api/chat"
        self.model = model
        self.author = model.split(":")[0].replace("/", "-")   # gemma4:12b -> gemma4
        self.messages = []

    def start(self, prompt: str):
        self.messages = [{"role": "system", "content": SYSTEM_PROMPT},
                         {"role": "user", "content": prompt}]
        return self._ask()

    def feedback(self, error: str):
        self.messages.append({"role": "user", "content": FEEDBACK.format(error)})
        return self._ask()

    def _ask(self) -> str:
        # Thinking models such as gemma4 can think past Ollama's default 4096-token
        # window and then never stop, so thinking is off unless RATCHET_THINK=1, and
        # the window and the answer length are set explicitly.
        body = {"model": self.model, "messages": self.messages, "stream": False,
                "think": os.environ.get("RATCHET_THINK", "") == "1",
                "options": {"temperature": 0.2, "num_ctx": 8192, "num_predict": 3000}}
        try:
            # a local model can take a while, above all on its first call
            resp = post_json(self.url, body, timeout=float(os.environ.get("RATCHET_AI_TIMEOUT", 600)))
        except WriterError as e:
            if "cannot reach" in str(e):
                raise WriterError(f"{e} (is Ollama running? start the app or `ollama serve`)")
            raise
        text = (resp.get("message") or {}).get("content", "")
        self.messages.append({"role": "assistant", "content": text})
        return re.sub(r"<think>.*?</think>", "", text, flags=re.S)


class GeminiWriter:
    """Google's Gemini API, through its generateContent REST endpoint. The key
    comes from GEMINI_API_KEY (or GOOGLE_API_KEY) and goes in a request header:
    it is never put in a URL, printed or stored."""

    API = "https://generativelanguage.googleapis.com/v1beta"

    def __init__(self, model: str):
        self.key = os.environ.get("GEMINI_API_KEY") or os.environ.get("GOOGLE_API_KEY")
        if not self.key:
            sys.exit("The Gemini writer needs GEMINI_API_KEY set  (or use --mock)")
        self.url = f"{self.API}/models/{model}:generateContent"
        self.model = model
        self.author = "gemini"
        self.contents = []

    def start(self, prompt: str):
        self.contents = [{"role": "user", "parts": [{"text": prompt}]}]
        return self._ask()

    def feedback(self, error: str):
        self.contents.append({"role": "user", "parts": [{"text": FEEDBACK.format(error)}]})
        return self._ask()

    def _ask(self) -> str:
        resp = post_json(self.url, {"systemInstruction": {"parts": [{"text": SYSTEM_PROMPT}]},
                                    "contents": self.contents},
                         headers={"x-goog-api-key": self.key},
                         timeout=float(os.environ.get("RATCHET_AI_TIMEOUT", 180)))
        cands = resp.get("candidates") or []
        if (resp.get("promptFeedback") or {}).get("blockReason") or not cands:
            return "CANNOT: the model declined to write this rule."
        parts = (cands[0].get("content") or {}).get("parts") or []
        if not parts:
            return "CANNOT: the model declined to write this rule."
        # send the turn back as received next round (thought signatures included)
        self.contents.append({"role": "model", "parts": parts})
        return "".join(p.get("text", "") for p in parts if not p.get("thought"))


WRITERS = {"claude": ClaudeWriter, "ollama": OllamaWriter, "gemini": GeminiWriter}


def make_writer(provider: str, model: str | None = None):
    if provider not in WRITERS:
        sys.exit(f"unknown provider {provider!r}: use one of {', '.join(WRITERS)}")
    return WRITERS[provider](model or os.environ.get("RATCHET_MODEL") or DEFAULT_MODELS[provider])


class MockWriter:
    """Offline stand-in so the demo and tests run with no network or key.
    It knows a few phrasings; anything else gets a cautious default."""

    def __init__(self):
        self.prompt = ""
        self.rounds = 0
        self.author = "claude"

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
            try:
                res, detail = write_rule(writer, ctl, prompt, "ai", author)
            except WriterError as e:
                say("ai", f"model call failed, still watching: {e}")
                continue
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
    ap.add_argument("--provider", default=os.environ.get("RATCHET_PROVIDER", "claude"),
                    help="claude (default), ollama or gemini; or set RATCHET_PROVIDER")
    ap.add_argument("--model", default=None,
                    help="model name; default RATCHET_MODEL, else " +
                         ", ".join(f"{m} for {p}" for p, m in DEFAULT_MODELS.items()))
    ap.add_argument("--author", default=None, help="name the gate records (default: the model's)")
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
    if args.mock:
        writer = MockWriter()
    else:
        writer = make_writer(args.provider, args.model)
        say("ai", f"model: {writer.model} ({args.provider})")
    author = args.author or writer.author
    if args.cmd == "write":
        try:
            status, _ = write_rule(writer, ctl, " ".join(args.request), "ai", author, args.dry_run,
                                   not args.no_precheck)
        except WriterError as e:
            say("ai", f"model call failed: {e}  (add --mock to work offline)")
            return 1
        return 0 if status in ("loaded", "checked") else (2 if status == "cannot" else 1)
    try:
        watch(writer, ctl, author, args.once, args.since)
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
