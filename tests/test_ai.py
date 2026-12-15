#!/usr/bin/env python3
# Ratchet - SPDX-License-Identifier: MIT
"""Tests for the AI rule writer that need no network and no running gate:
the fix loop, refusal handling and answer parsing, against the real
compiler and verifier through `ratchetctl check`."""
import http.server
import json
import os
import shlex
import socket
import sys
import threading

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


class FakeModel(http.server.BaseHTTPRequestHandler):
    """Answers like Ollama's /api/chat and Gemini's generateContent, from a
    queue of (status, json) replies, and records every request it gets."""
    requests = []
    replies = []

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        FakeModel.requests.append((self.path, {k.lower(): v for k, v in self.headers.items()}, body))
        code, reply = FakeModel.replies.pop(0)
        data = json.dumps(reply).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *args):
        pass


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def raises_writer_error(fn, needle):
    try:
        fn()
    except rai.WriterError as e:
        return needle in str(e), str(e)
    return False, "no error"


def test_http_writers(ctl):
    """The Ollama and Gemini writers against a fake server: no network, no key."""
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), FakeModel)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    saved = {k: os.environ.pop(k, None) for k in ("OLLAMA_HOST", "GEMINI_API_KEY", "GOOGLE_API_KEY", "RATCHET_MODEL")}
    saved_api = rai.GeminiWriter.API
    try:
        # provider selection
        check(rai.make_writer("ollama").model == "gemma4:12b", "ollama defaults to gemma4:12b")
        try:
            rai.make_writer("nope")
            check(False, "unknown provider is refused")
        except SystemExit:
            check(True, "unknown provider is refused")

        # Ollama: thinking off, system prompt sent, a compile error pointed at its line
        os.environ["OLLAMA_HOST"] = "127.0.0.1:%d" % srv.server_port
        FakeModel.requests[:] = []
        FakeModel.replies[:] = [
            (200, {"message": {"role": "assistant", "content":
                   "<think>units?</think>Walking pace.\n```rdl\nwhen (person_mm < 5m) { cap speed 5kmh }\n```"}}),
            (200, {"message": {"role": "assistant", "content":
                   "Fixed.\n```rdl\nwhen person_mm < 5m { cap speed 5kmh }\n```"}}),
        ]
        w = rai.OllamaWriter("gemma4:12b")
        status, _ = rai.write_rule(w, ctl, "walking pace near people")
        check(status == "loaded", "ollama: fix loop ends in a loaded rule (%s)" % status)
        path, _, body = FakeModel.requests[0]
        check(path == "/api/chat" and body["model"] == "gemma4:12b", "ollama: /api/chat with the model")
        check(body["stream"] is False and body["think"] is False, "ollama: no streaming, thinking off")
        check(body["options"]["num_ctx"] >= 8192 and body["options"]["num_predict"] > 0,
              "ollama: context window and answer length set")
        check(body["messages"][0]["role"] == "system" and "Ratchet" in body["messages"][0]["content"],
              "ollama: system prompt sent")
        fb = FakeModel.requests[1][2]["messages"][-1]["content"]
        check("Line 1 of your rule is: when (person_mm < 5m)" in fb, "ollama: feedback names the bad line: %s" % fb)
        check(w.author == "gemma4", "ollama: author is the model name")
        FakeModel.replies[:] = [(404, {"error": "model 'nope' not found"})]
        ok, msg = raises_writer_error(lambda: rai.OllamaWriter("nope").start("hi"), "not found")
        check(ok, "ollama: missing model reported (%s)" % msg)
        os.environ["OLLAMA_HOST"] = "127.0.0.1:%d" % free_port()
        ok, msg = raises_writer_error(lambda: rai.OllamaWriter("x").start("hi"), "is Ollama running")
        check(ok, "ollama: server not running reported (%s)" % msg)

        # Gemini: key in a header only, thoughts skipped, signatures sent back
        os.environ["GEMINI_API_KEY"] = "test-key-123"
        rai.GeminiWriter.API = "http://127.0.0.1:%d/v1beta" % srv.server_port
        FakeModel.requests[:] = []
        FakeModel.replies[:] = [
            (200, {"candidates": [{"content": {"role": "model", "parts": [
                {"text": "thinking out loud", "thought": True},
                {"text": "```rdl\ncap speed 99999\n```", "thoughtSignature": "sig123"}]}}]}),
            (200, {"candidates": [{"content": {"role": "model", "parts": [
                {"text": "Gentle in the rain.\n```rdl\nwhen rain { cap speed 1200 }\n```"}]}}]}),
        ]
        w = rai.GeminiWriter("gemini-test")
        status, _ = rai.write_rule(w, ctl, "gentle in the rain")
        check(status == "loaded", "gemini: fix loop ends in a loaded rule (%s)" % status)
        path, hdr, body = FakeModel.requests[0]
        check(path == "/v1beta/models/gemini-test:generateContent", "gemini: generateContent path (%s)" % path)
        check(hdr.get("x-goog-api-key") == "test-key-123" and "test-key-123" not in path,
              "gemini: key sent in a header, not the URL")
        check("Ratchet" in body["systemInstruction"]["parts"][0]["text"], "gemini: system prompt sent")
        check(body["contents"] == [{"role": "user", "parts": [{"text": "gentle in the rain"}]}], "gemini: first turn")
        turn = FakeModel.requests[1][2]["contents"][1]
        check(turn["role"] == "model" and turn["parts"][1].get("thoughtSignature") == "sig123",
              "gemini: model turn sent back with its thought signature")
        FakeModel.replies[:] = [(200, {"candidates": [{"content": {"parts": [
            {"text": "secret reasoning", "thought": True}, {"text": "CANNOT: no"}]}}]})]
        check("secret reasoning" not in rai.GeminiWriter("g").start("x"), "gemini: thought parts are not used as the answer")
        FakeModel.replies[:] = [(200, {"promptFeedback": {"blockReason": "SAFETY"}})]
        status, _ = rai.write_rule(rai.GeminiWriter("g"), ctl, "anything")
        check(status == "cannot", "gemini: a blocked prompt ends as CANNOT (%s)" % status)
        FakeModel.replies[:] = [(400, {"error": {"code": 400, "message": "API key not valid", "status": "INVALID_ARGUMENT"}})]
        ok, msg = raises_writer_error(lambda: rai.GeminiWriter("g").start("x"), "API key not valid")
        check(ok and "test-key-123" not in msg, "gemini: API error reported without the key (%s)" % msg)
    finally:
        srv.shutdown()
        rai.GeminiWriter.API = saved_api
        for k, v in saved.items():
            os.environ.pop(k, None)
            if v is not None:
                os.environ[k] = v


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

    test_http_writers(ctl)

    # nothing in the writer can remove a rule or loosen one
    src = open(os.path.join(HERE, "..", "ai", "ratchet_ai.py")).read()
    check('"remove"' not in src and "REMOVE" not in src, "the AI writer has no removal path")

    print("ai: %d passed, %d failed" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
