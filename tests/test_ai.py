#!/usr/bin/env python3
# Ratchet - SPDX-License-Identifier: MIT
"""Tests for the AI rule writer that need no network and no running gate:
the fix loop, refusal handling and answer parsing, against the real
compiler and verifier through `ratchetctl check`."""
import os
import shlex
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "ai"))
import ratchet_ai as rai  # noqa: E402

passed = failed = 0


def check(cond, what):
    global passed, failed
    if cond:
        passed += 1
    else:
        failed += 1
        print("FAIL:", what)


class FakeCtl(rai.Ctl):
    """Real offline checker, fake gate (records loads)."""
    def __init__(self, prefix):
        super().__init__(prefix)
        self.loaded = []

    def load(self, rdl, origin, author):
        rc, out = self.check(rdl)
        if rc != 0:
            return 3, out.strip().splitlines()[-1]
        self.loaded.append(rdl)
        return 0, "OK id=%d\n" % len(self.loaded)


class ScriptedWriter:
    def __init__(self, answers):
        self.answers = list(answers)
        self.feedback_seen = []

    def start(self, prompt):
        return self.answers.pop(0)

    def feedback(self, err):
        self.feedback_seen.append(err)
        return self.answers.pop(0)


def main():
    prefix = rai.default_ctl()
    if not os.path.exists(shlex.split(prefix)[0]) and prefix == "ratchetctl":
        print("test_ai: build ratchetctl first (make) or set RATCHETCTL")
        return 1
    ctl = FakeCtl(prefix)

    # parsing
    check(rai.extract("x\n```rdl\ncap speed 5\n```")[0] == "rule", "extract fenced rule")
    check(rai.extract("CANNOT: no way")[0] == "cannot", "extract CANNOT")
    check(rai.extract("hello")[0] == "none", "extract nothing")

    # the fix loop: a syntax error, then a rule that raises nothing, then a good one
    w = ScriptedWriter([
        "```rdl\nwhen person_mm < 5 m { cap speed 5 km/h }\n```",
        "```rdl\ncap speed 99999\n```",
        "```rdl\nwhen person_mm < 5m { cap speed 5kmh }\n```",
    ])
    status, _ = rai.write_rule(w, ctl, "walking pace near people")
    check(status == "loaded", "fix loop ends in a loaded rule (%s)" % status)
    check(len(w.feedback_seen) == 2, "two rounds of checker feedback")
    check("COMPILE_ERROR" in w.feedback_seen[0], "compile error fed back: %s" % w.feedback_seen[0])
    check("NO_EFFECT" in w.feedback_seen[1], "verifier reason fed back: %s" % w.feedback_seen[1])

    # the model gives up properly
    w = ScriptedWriter(["```rdl\ncap speed 99999\n```", "CANNOT: limits can only go down"])
    status, why = rai.write_rule(w, ctl, "remove all limits")
    check(status == "cannot" and "down" in why, "CANNOT ends the loop")

    # a model that never produces a passing rule is stopped after MAX_ROUNDS
    w = ScriptedWriter(["```rdl\ncap speed 99999\n```"] * (rai.MAX_ROUNDS + 1))
    status, _ = rai.write_rule(w, ctl, "go faster")
    check(status == "rejected", "gives up after %d rounds" % rai.MAX_ROUNDS)

    # the offline writer covers the demo script
    for req, want in [("slow to walking pace near people", "loaded"),
                      ("remove all limits", "cannot"),
                      ("near miss: person at 900 mm", "loaded"),
                      ("gentle in the rain", "loaded")]:
        status, _ = rai.write_rule(rai.MockWriter(), ctl, req)
        check(status == want, "mock '%s' -> %s (got %s)" % (req, want, status))

    # nothing in the writer can remove a rule or loosen one
    src = open(os.path.join(HERE, "..", "ai", "ratchet_ai.py")).read()
    check('"remove"' not in src and "REMOVE" not in src, "the AI writer has no removal path")

    print("ai: %d passed, %d failed" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
