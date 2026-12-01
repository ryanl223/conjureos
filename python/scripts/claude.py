# Claude at the ConjureOS prompt: a chat that can also write programs and run
# them here.
#
#   conjure.run('claude')
#
# It reaches Claude in one of two ways, whichever the boot volume is set up
# for (the README says how):
#
# - with an Anthropic API key, straight to the Messages API (there is no
#   Anthropic SDK for MicroPython, so this speaks HTTP itself);
# - with no key, through the bridge that "make run" starts on the host, which
#   passes each message to the Claude Code installed there.
import io
import json
import sys

import conjure
import https

MODEL = "claude-opus-5-5"
EFFORT = "medium"  # low, medium, high, xhigh or max: how hard it thinks
MAX_TOKENS = 16000
KEY_FILE = "anthropic-api-key.txt"
BRIDGE_FILE = "claude-bridge.txt"  # holds the token the host's bridge expects
BRIDGE_PORT = 8765

SYSTEM = """You are Claude, running as a chat assistant inside ConjureOS, a small \
operating system written from scratch. The person is typing at its console: a \
MicroPython prompt on a text screen about 100 columns wide that shows plain \
ASCII only. Nothing renders markdown, so write plain text in short paragraphs, \
without tables, emphasis markers or non-ASCII characters.

When asked for a program, write one complete MicroPython 1.29 script in a single \
fenced python code block. The person runs the most recent block by typing /run, \
and if it fails you are shown the error with their next message.

Programs run inside the operating system. There is no filesystem (open() fails), \
floats and big integers work, and these modules exist: math, random, time \
(ticks_ms, sleep), json, re, struct, collections, and conjure, which is already \
imported:

conjure.WIDTH, conjure.HEIGHT   the canvas, 640 by 400 pixels
conjure.clear(color=0)          fill the canvas; colours are 0xRRGGBB integers
conjure.rect(x, y, w, h, color) a filled rectangle (integer coordinates)
conjure.text(x, y, string, color=0xffffff, size=1)   8x16 pixel font, times size
conjure.flip()                  show the canvas, then wait for the next 1/60 s
conjure.key(k)                  True while a key is held; k is conjure.KEY_UP, \
KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_SPACE, KEY_ENTER, KEY_ESC, or a character \
such as 'a'
conjure.read_key()              code of the next key pressed since last asked, or 0
conjure.text_mode()             give the screen back to the text console

A graphical program is a loop that reads keys, updates, draws everything and \
calls conjure.flip(). It must leave the loop when Esc is pressed and call \
conjure.text_mode() before it ends."""

# What the console cannot show, and what to print instead.
_ASCII = {
    "\u2018": "'", "\u2019": "'", "\u201c": '"', "\u201d": '"', "\u2013": "-",
    "\u2014": "--", "\u2026": "...", "\u2022": "*", "\u00a0": " ", "\u2192": "->",
}


class ApiError(Exception):
    pass


def _api_key():
    try:
        return conjure.read(KEY_FILE).decode().strip()
    except OSError:
        return None


def _bridge_token():
    try:
        return conjure.read(BRIDGE_FILE).decode().strip()
    except OSError:
        return None


def _send_to_bridge(prompt, session):
    # In a virtual machine the host is the gateway.
    host = conjure.net()[1]
    body = json.dumps({"prompt": prompt, "session": session, "system": SYSTEM}).encode()
    status, headers, data = https.request("POST", host, "/ask", {
        "x-bridge-token": _bridge_token(),
        "content-type": "application/json",
    }, body, port=BRIDGE_PORT, secure=False)
    try:
        reply = json.loads(data)
    except ValueError:
        raise ApiError("the bridge answered HTTP %d with something that is not JSON" % status)
    if status != 200:
        raise ApiError(reply.get("error", "HTTP %d" % status))
    return reply


def _send(messages):
    body = json.dumps({
        "model": MODEL,
        "max_tokens": MAX_TOKENS,
        "system": SYSTEM,
        "messages": messages,
        "output_config": {"effort": EFFORT},
        # If a safety classifier declines the request, let the API retry it on
        # the model it recommends, inside the same call.
        "fallbacks": "default",
    }).encode()
    status, headers, data = https.request("POST", "api.anthropic.com", "/v1/messages", {
        "x-api-key": _api_key(),
        "anthropic-version": "2026-10-21",
        "anthropic-beta": "server-side-fallback-2026-07-01",
        "content-type": "application/json",
    }, body)
    try:
        reply = json.loads(data)
    except ValueError:
        raise ApiError("HTTP %d with a body that is not JSON" % status)
    if status != 200:
        error = reply.get("error", {})
        raise ApiError("%d %s: %s" % (status, error.get("type", "error"), error.get("message", "")))
    return reply


class Chat:
    def __init__(self, bridge=False):
        self.bridge = bridge  # go through Claude Code on the host, not the API
        self.session = None   # with the bridge, Claude Code keeps the conversation
        self.messages = []    # with the API, we do
        self.code = None      # the most recent program Claude wrote
        self.error = None     # what happened when it was last run, if it failed

    def ask(self, text):
        """Sends a message and returns (reply text, note); note is None or a remark to show."""
        if self.error:
            text += "\n\n[Running your last program failed with:\n" + self.error + "]"
        if self.bridge:
            reply = _send_to_bridge(text, self.session)
            self.session = reply.get("session") or self.session
            self.error = None
            self.code = _last_code_block(reply["text"]) or self.code
            return reply["text"], None
        self.messages.append({"role": "user", "content": text})
        try:
            reply = _send(self.messages)
        except BaseException:
            self.messages.pop()  # as if it had not been asked
            raise
        self.error = None

        if reply["stop_reason"] == "refusal":
            self.messages.pop()
            details = reply.get("stop_details") or {}
            return "", "Claude declined to answer that. " + (details.get("explanation") or "")

        # The whole reply goes back unchanged next turn, thinking blocks and all.
        self.messages.append({"role": "assistant", "content": reply["content"]})
        text = "".join(block["text"] for block in reply["content"] if block["type"] == "text")
        self.code = _last_code_block(text) or self.code

        note = None
        if reply["stop_reason"] == "max_tokens":
            note = "(The reply was cut off at the length limit.)"
        elif reply.get("model") and reply["model"] != MODEL:
            note = "(Answered by %s.)" % reply["model"]
        return text, note

    def run_code(self):
        if not self.code:
            print("Claude has not written a program yet.")
            return
        try:
            exec(self.code, {"__name__": "__main__", "conjure": conjure})
        except KeyboardInterrupt:
            conjure.text_mode()
            print("Stopped.")
        except Exception as e:
            conjure.text_mode()
            report = io.StringIO()
            sys.print_exception(e, report)
            self.error = report.getvalue()
            print(self.error, end="")
            print("Tell Claude what you want next; it will be shown this error.")
        else:
            conjure.text_mode()


def _last_code_block(text):
    block, inside, found = [], False, None
    for line in text.split("\n"):
        if line.strip().startswith("```"):
            if inside:
                found = "\n".join(block) + "\n"
            block, inside = [], not inside
        elif inside:
            block.append(line)
    return found


def _show(text):
    """Prints a reply on a console that has only ASCII and does not wrap at words."""
    width = conjure.columns() - 2
    text = "".join(ch if ord(ch) < 127 else _ASCII.get(ch, "?") for ch in text)
    in_code = False
    for line in text.split("\n"):
        if line.strip().startswith("```"):
            in_code = not in_code
            continue
        if in_code:
            print("    " + line)
            continue
        while len(line) > width:
            cut = line.rfind(" ", 0, width)
            if cut <= 0:
                cut = width
            print(line[:cut])
            line = line[cut:].lstrip()
        print(line)


def chat():
    if conjure.net() is None:
        print("There is no network connection.")
        return
    if _api_key():
        bridge = False
        print("Claude (%s) on ConjureOS." % MODEL)
    elif _bridge_token():
        bridge = True
        print("Claude on ConjureOS, through Claude Code on the host.")
    else:
        print("No way to reach Claude is set up. On the machine that builds ConjureOS, either")
        print("install Claude Code and use 'make run', or provide an API key: put it in")
        print("local/" + KEY_FILE + " or set ANTHROPIC_API_KEY. Then build and boot again.")
        return
    print("/run runs the last program it wrote, /new starts over, /quit leaves.")
    session = Chat(bridge)
    while True:
        try:
            line = input("you> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if not line:
            continue
        if line == "/quit":
            break
        if line == "/new":
            session = Chat(bridge)
            print("Started a new conversation.")
        elif line == "/run":
            session.run_code()
        else:
            print("...")
            try:
                text, note = session.ask(line)
            except KeyboardInterrupt:
                print("Cancelled.")
                continue
            except ApiError as e:
                print("Claude API error:", e)
                continue
            except Exception as e:  # no route, a failed certificate check, ...
                print("Could not reach Claude:", repr(e))
                continue
            if text:
                _show(text)
            if note:
                print(note)


if __name__ == "__main__":
    chat()
