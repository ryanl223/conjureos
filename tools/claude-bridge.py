#!/usr/bin/env python3
"""Lets ConjureOS, running in QEMU, talk to the Claude Code installed here.

ConjureOS cannot sign in to a Claude subscription itself, so its chat client
sends each message to this small server instead, and the server hands it to
Claude Code in non-interactive mode ("claude -p"). Claude Code runs with no
tools at all: it can answer, but a relayed message cannot make it read or
change anything on this computer.

The server listens on this computer only (127.0.0.1), which QEMU's built-in
network shows to the guest as its gateway address, and it answers only
requests that carry the token in the given file. "make run" starts it.

    claude-bridge.py <token file> [port]
"""
import json
import re
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, HTTPServer

SESSION_ID = re.compile(r"^[0-9a-f]{8}(-[0-9a-f]{4}){3}-[0-9a-f]{12}$")
MAX_BODY = 1024 * 1024


def ask(prompt, system, session, workdir):
    """Runs one turn through Claude Code; returns (reply text, session id)."""
    command = ["claude", "-p", "--output-format", "json",
               "--tools", "", "--disallowedTools", "mcp__*", "--strict-mcp-config"]
    if system:
        command += ["--system-prompt", system]
    if session:
        command += ["--resume", session]
    done = subprocess.run(command, input=prompt, capture_output=True, text=True, cwd=workdir, timeout=900)
    lines = done.stdout.strip().splitlines()
    try:
        result = json.loads(lines[-1])
    except (IndexError, ValueError):
        raise RuntimeError((done.stderr or done.stdout or "Claude Code gave no answer").strip()[-500:])
    if result.get("is_error") or done.returncode != 0:
        raise RuntimeError(str(result.get("result") or done.stderr.strip()[-500:] or "Claude Code reported an error"))
    return result.get("result", ""), result.get("session_id")


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    with open(sys.argv[1]) as f:
        token = f.read().strip()
    port = int(sys.argv[2]) if len(sys.argv) == 3 else 8765
    # An empty directory of its own, so that no project's instructions or
    # memory files are picked up, and sessions can be resumed from it.
    workdir = tempfile.mkdtemp(prefix="conjureos-claude-")

    class Handler(BaseHTTPRequestHandler):
        def reply(self, status, payload):
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            if self.path != "/ask" or self.headers.get("x-bridge-token") != token:
                return self.reply(403, {"error": "not allowed"})
            length = int(self.headers.get("Content-Length") or 0)
            if not 0 < length <= MAX_BODY:
                return self.reply(400, {"error": "bad request size"})
            try:
                request = json.loads(self.rfile.read(length))
                prompt, system, session = request["prompt"], request.get("system"), request.get("session")
                if not isinstance(prompt, str) or not prompt.strip():
                    raise ValueError("empty prompt")
                if system is not None and not isinstance(system, str):
                    raise ValueError("bad system prompt")
                if session is not None and not (isinstance(session, str) and SESSION_ID.match(session)):
                    raise ValueError("bad session id")
            except (KeyError, ValueError) as e:
                return self.reply(400, {"error": "bad request: %s" % e})
            try:
                text, session = ask(prompt, system, session, workdir)
            except subprocess.TimeoutExpired:
                return self.reply(504, {"error": "Claude Code took too long"})
            except (RuntimeError, OSError) as e:
                return self.reply(502, {"error": str(e)})
            self.reply(200, {"text": text, "session": session})

        def log_message(self, format, *args):
            sys.stderr.write("%s\n" % (format % args))

    HTTPServer(("127.0.0.1", port), Handler).serve_forever()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
