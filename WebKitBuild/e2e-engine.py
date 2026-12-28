#!/usr/bin/env python3
"""Headless macOS ABHost end-to-end tests (stdlib Python plus the system clang).

Usage: e2e-engine.py ENGINE_DIR [TEST...]

Tests: welcome keys clipboard-private clipboard-system context-menu live
       dom capture-scale inspect inspector-menu

No network, GUI windows, or input to the user's desktop. The system clipboard test
is skipped unless ABKIT_E2E_CLIPBOARD=1; it restores the previous plain text, not
other pasteboard formats. All other tests leave the system pasteboard untouched.
"""
import base64
import importlib.util
import json
import mmap
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from urllib.parse import quote

TIMEOUT = 15
DEADLINE = float("inf")
POLL = threading.Event()
PAGE = """<!doctype html><title>ABKit e2e</title>
<style>body { margin: 0; font: 18px sans-serif; } input, a, #prevent {
position: absolute; left: 20px; width: 320px; height: 36px; }
input { top: 20px; } a { top: 100px; } #prevent { top: 160px; }</style>
<input id=field value="one two three"><a href="https://example.invalid/e2e">link</a>
<div id=prevent>custom context menu</div><p style="margin-top:220px">Inspect this DOM</p>
<script>
window.contextHits = [];
document.addEventListener('contextmenu', event => {
    contextHits.push(event.target.id || event.target.tagName);
    if (event.target.id === 'prevent') event.preventDefault();
});
</script>"""
# A black square on white, its edges on whole CSS px.
SQUARE = """<!doctype html><style>body { margin: 0; background: #fff; }
div { position: absolute; left: 100px; top: 100px; width: 20px; height: 20px; background: #000; }</style><div></div>"""


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def remaining(timeout=TIMEOUT):
    value = min(timeout, DEADLINE - time.monotonic())
    require(value > 0, "suite exceeded its 110-second deadline")
    return value


def eventually(probe, description, timeout=TIMEOUT):
    deadline = time.monotonic() + remaining(timeout)
    last = None
    while time.monotonic() < deadline:
        last = probe()
        if last:
            return last
        POLL.wait(min(0.05, max(0, deadline - time.monotonic())))
    raise RuntimeError(f"timed out waiting for {description}; last result: {last!r}")


class Host:
    def __init__(self, executable, system=False):
        self.process = subprocess.Popen(
            [executable], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )
        self.next_id = 1
        self.answers = {}
        self.condition = threading.Condition()
        self.reader_error = None
        self.stderr = []
        self.after = {}
        self.reader = threading.Thread(target=self._read_answers, daemon=True)
        self.diagnostics = threading.Thread(target=self._drain_stderr, daemon=True)
        self.reader.start()
        self.diagnostics.start()
        try:
            self.send({"hello": {"clipboard": "system"} if system else {}})
            self.welcome = self.answer("welcome")["welcome"]
            self.ops = self.welcome["ops"]
        except Exception:
            self.__exit__(*sys.exc_info())
            raise

    def _drain_stderr(self):
        for line in self.process.stderr:
            self.stderr.append(line.decode("utf-8", "replace").rstrip())
            self.stderr[:] = self.stderr[-80:]

    def _read_exact(self, length):
        data = bytearray()
        while len(data) < length:
            part = self.process.stdout.read(length - len(data))
            if not part:
                raise RuntimeError("the host closed its output")
            data.extend(part)
        return data

    def _read_answers(self):
        try:
            while True:
                length, = struct.unpack("<I", self._read_exact(4))
                require(length <= 256 * 1024 * 1024, f"invalid frame length: {length}")
                message = json.loads(self._read_exact(length))
                with self.condition:
                    self.answers[message.get("id", "welcome")] = message
                    self.condition.notify_all()
        except Exception as error:
            with self.condition:
                self.reader_error = error
                self.condition.notify_all()

    def send(self, message):
        body = json.dumps(message).encode()
        self.process.stdin.write(struct.pack("<I", len(body)) + body)
        self.process.stdin.flush()

    def request(self, op, **fields):
        request_id = self.next_id
        self.next_id += 1
        self.send({"id": request_id, "browser": {"op": op, **fields}})
        return request_id

    def answer(self, request_id, timeout=TIMEOUT):
        with self.condition:
            ready = self.condition.wait_for(
                lambda: request_id in self.answers or self.reader_error, remaining(timeout)
            )
            require(ready, f"request {request_id}: no answer within {timeout}s")
            if request_id not in self.answers:
                raise self.reader_error
            return self.answers.pop(request_id)

    def call(self, op, timeout=TIMEOUT, error=None, **fields):
        result = self.answer(self.request(op, **fields), timeout)["browser"]
        if error:
            require(result.get("error", {}).get("kind") == error,
                    f"{op}: expected {error}, got {result}")
            return result["error"]
        require("ok" in result, f"{op}: {result}")
        return result["ok"]

    def evaluate(self, block, function, **fields):
        return self.call("eval", block=block, function=function, **fields).get("value")

    def page(self, html=PAGE, **fields):
        block = self.call("open", url="about:blank", width=800, height=600, **fields)["block"]
        self.call("goto", block=block, url="data:text/html," + quote(html))
        deadline = time.monotonic() + remaining()
        while time.monotonic() < deadline:
            events = self.events(block, wait=True, timeout=max(0.01, deadline - time.monotonic()))
            require(not any(event["type"] == "failed" for event in events), f"load failed: {events}")
            if any(event["type"] == "loaded" and event.get("url", "").startswith("data:") for event in events):
                return block
        raise RuntimeError("the page did not load")

    def events(self, block, **fields):
        result = self.call("events", block=block, after=self.after.get(block, 0), **fields)
        require(not result["dropped"], f"events were dropped: {result}")
        self.after[block] = result["next"]
        return result["events"]

    def __enter__(self):
        return self

    def __exit__(self, kind, value, traceback):
        try:
            self.process.stdin.close()
            status = self.process.wait(timeout=5)
            if kind is None:
                require(status == 0, f"host exited with status {status}")
        except Exception:
            self.process.kill()
            self.process.wait()
            if kind is None:
                raise
        finally:
            self.reader.join(timeout=1)
            self.diagnostics.join(timeout=1)
            if kind:
                print("\n".join(self.stderr[-50:]), file=sys.stderr)
            self.process.stdout.close()
            self.process.stderr.close()


def key(name, *mods):
    return [{"type": "key", "action": action, "key": name, "mods": list(mods)}
            for action in ("down", "up")]


def press(host, block, name, *mods):
    require(host.call("input", block=block, events=key(name, *mods)) == {}, "input did not answer {}")


def field(host, block, text="one two three", start=None, end=None):
    start = len(text) if start is None else start
    end = start if end is None else end
    host.evaluate(block, "(text, start, end) => { const f = document.getElementById('field'); "
                  "f.focus(); f.value = text; f.setSelectionRange(start, end); }",
                  args=[text, start, end])


def field_state(host, block):
    return host.evaluate(block, "() => { const f = document.getElementById('field'); "
                         "return [f.value, f.selectionStart, f.selectionEnd]; }")


def right_click(host, block, x, y, live=False):
    steps = [{"type": "mouse", "action": "move", "x": x, "y": y}]
    steps.extend({"type": "mouse", "action": action, "button": "right", "x": x, "y": y}
                 for action in ("down", "up"))
    require(host.call("input", block=block, events=steps, live=live) == {}, "mouse input did not answer {}")


def test_welcome(executable, helper):
    for system in (False, True):
        with Host(executable, system) as host:
            require({"contextMenu", "live", "inspect", "present", "shm"}.issubset(host.ops), f"missing ops: {host.ops}")
            require(("systemClipboard" in host.ops) == system, f"wrong clipboard negotiation: {host.ops}")
            require(host.welcome.get("revision", 0) >= 1, f"no protocol revision: {host.welcome}")
            build = host.welcome.get("build", {})
            require(build.get("commit") and build.get("date"), f"no build identity: {host.welcome}")
    return "contextMenu live inspect present; systemClipboard only when requested; revision and build reported"


def test_keys(executable, helper):
    with Host(executable) as host:
        block = host.page()
        field(host, block, start=0, end=3)
        press(host, block, "c", "meta")
        require(field_state(host, block) == ["one two three", 0, 3], "Command-C typed or changed the selection")
        require(host.call("clipboard")["text"] == "one", "Command-C did not copy the selection")
        field(host, block)
        press(host, block, "ArrowLeft", "alt")
        require(field_state(host, block) == ["one two three", 8, 8], "Option-Left did not move by word")
        press(host, block, "ArrowLeft", "meta")
        require(field_state(host, block) == ["one two three", 0, 0], "Command-Left did not move to line start")
        press(host, block, "a", "meta")
        require(field_state(host, block) == ["one two three", 0, 13], "Command-A did not select all")
        press(host, block, "ArrowRight")
        press(host, block, "Backspace", "alt")
        require(field_state(host, block) == ["one two ", 8, 8], "Option-Backspace did not delete a word")
        press(host, block, "z", "meta")
        require(field_state(host, block)[0] == "one two three", "Command-Z did not undo deletion")
        field(host, block, "")
        press(host, block, "™", "alt")
        require(field_state(host, block) == ["™", 1, 1], "Option-typed character was not inserted")
    return "Command-C/A/Left/Z, Option-Left/Backspace, and Option-typed ™"


def pasteboard():
    return subprocess.run(["/usr/bin/pbpaste"], check=True, stdout=subprocess.PIPE, timeout=5).stdout


def copy_to_pasteboard(text):
    subprocess.run(["/usr/bin/pbcopy"], input=text, check=True, timeout=5)


def test_clipboard_private(executable, helper):
    before = pasteboard()
    with Host(executable) as host:
        block = host.page()
        field(host, block, "ABKit private clipboard", 0, 23)
        press(host, block, "c", "meta")
        require(host.call("clipboard")["text"] == "ABKit private clipboard", "private copy failed")
        require(pasteboard() == before, "private copy changed the system pasteboard")
    require(pasteboard() == before, "host exit changed the system pasteboard")
    return "Command-C stays private; pbpaste unchanged (read-only)"


def test_clipboard_system(executable, helper):
    if os.environ.get("ABKIT_E2E_CLIPBOARD") != "1":
        return "SKIP (set ABKIT_E2E_CLIPBOARD=1; overwrites pasteboard, restores plain text only)"
    before = pasteboard()
    try:
        with Host(executable, system=True) as host:
            block = host.page()
            copied = "ABKit system copy " + str(os.getpid())
            field(host, block, copied, 0, len(copied))
            press(host, block, "c", "meta")
            eventually(lambda: pasteboard() == copied.encode(), "Command-C on system pasteboard")
            pasted = "ABKit external paste ™"
            copy_to_pasteboard(pasted.encode())
            field(host, block, "")
            press(host, block, "v", "meta")
            eventually(lambda: field_state(host, block)[0] == pasted, "Command-V from system pasteboard")
    finally:
        copy_to_pasteboard(before)
    require(pasteboard() == before, "plain-text pasteboard restoration failed")
    return "Command-C reaches pbpaste, Command-V reads pbcopy; previous plain text restored"


def test_context_menu(executable, helper):
    with Host(executable) as host:
        block = host.page()
        for x, y, expected in ((40, 115, "link"), (40, 35, "editable")):
            host.events(block)
            right_click(host, block, x, y)
            def menu():
                return next((event for event in host.events(block) if event["type"] == "contextMenu"), None)
            event = eventually(menu, f"{expected} contextMenu")
            require(event.get("x") == x and event.get("y") == y, f"wrong contextMenu coordinates: {event}")
            if expected == "link":
                require(event.get("link") == "https://example.invalid/e2e", f"missing link: {event}")
                require(event.get("editable") is False, f"link reported editable: {event}")
            else:
                require(event.get("editable") is True, f"input not editable: {event}")
        host.events(block)
        right_click(host, block, 40, 175)
        eventually(lambda: host.evaluate(block, "() => contextHits.includes('prevent')"), "preventDefault listener")
        # An input round trip and two animation frames ensure the context menu request,
        # had there been one, has reached the host. No fixed negative-event sleep.
        host.call("input", block=block, events=[])
        events = host.events(block)
        require(not any(event["type"] == "contextMenu" for event in events), f"preventDefault leaked a menu: {events}")
    return "link/editable coordinates; preventDefault suppresses event"


def test_live(executable, helper):
    with Host(executable) as host:
        block = host.page()
        field(host, block, "")
        # Hold the page's JS thread (and thus all animation frames). The console
        # marker confirms the hold began; a normal input round trip cannot finish
        # during it, whereas live input must acknowledge dispatch immediately.
        pending = host.request("eval", block=block, function="() => { console.log('ABKit e2e busy'); "
                               "const end = Date.now() + 1500; while (Date.now() < end) {} return true; }")
        eventually(lambda: any(event["type"] == "console" and event.get("text") == "ABKit e2e busy"
                               for event in host.events(block)), "page busy marker")
        started = time.monotonic()
        events = [step for character in "abc" for step in key(character)]
        require(host.call("input", block=block, events=events, live=True, timeout=0.75) == {}, "live answer was not {}")
        elapsed = time.monotonic() - started
        with host.condition:
            require(pending not in host.answers, "live input waited for the blocked page / animation frames")
        require(host.answer(pending)["browser"].get("ok", {}).get("value") is True, "busy script failed")
        eventually(lambda: field_state(host, block) == ["abc", 3, 3], "ordered live key delivery")
    return f"abc in order; dispatch acknowledged in {elapsed * 1000:.1f}ms while page/frames blocked"


class Presentation:
    def __init__(self, helper):
        self.service = f"so.stencil.abkit.e2e.{os.getpid()}.{time.monotonic_ns()}"
        self.process = subprocess.Popen([helper, self.service], stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        self.condition = threading.Condition()
        self.messages = []
        self.error = None
        self.reader = threading.Thread(target=self._read, daemon=True)
        try:
            self.reader.start()
        except BaseException:
            self.process.kill()
            self.process.wait()
            raise

    def _read(self):
        try:
            for line in self.process.stdout:
                message = json.loads(line)
                with self.condition:
                    self.messages.append(message)
                    self.condition.notify_all()
            raise RuntimeError("presentation helper closed: " + self.process.stderr.read())
        except Exception as error:
            with self.condition:
                self.error = error
                self.condition.notify_all()

    def wait(self, predicate, description):
        with self.condition:
            ready = self.condition.wait_for(
                lambda: self.error or any(predicate(message) for message in self.messages), remaining()
            )
            if self.error:
                raise self.error
            require(ready, f"no {description}; presentation messages: {self.messages[-5:]}")
            return next(message for message in reversed(self.messages) if predicate(message))

    def __enter__(self):
        try:
            self.wait(lambda message: message.get("ready"), "Mach service readiness")
        except Exception:
            self.__exit__(*sys.exc_info())
            raise
        return self

    def __exit__(self, *exception):
        try:
            self.process.terminate()
            self.process.wait(timeout=5)
        finally:
            if self.process.poll() is None:
                self.process.kill()
                self.process.wait()
            self.reader.join(timeout=1)
            self.process.stdout.close()
            self.process.stderr.close()


def present_inspector(host, block, receiver):
    inspector = host.call("inspect", block=block)["block"]
    require(inspector != block, "inspect returned the inspected block itself")
    require(host.call("inspect", block=block) == {"block": inspector}, "inspect is not idempotent")
    require(host.call("viewport", block=inspector, width=1100, height=720, scale=2) == {}, "viewport answer")
    require(host.call("present", block=inspector, to={"mach": receiver.service}) == {}, "present answer")
    require(host.call("focus", block=inspector, value=True) == {}, "focus answer")
    receiver.wait(lambda message: message.get("hello"), "Mach hello")
    frame = receiver.wait(lambda message: message.get("block") == inspector
                          and message.get("width") == 2200 and message.get("height") == 1440
                          and message.get("variance", 0) > 20, "2200x1440 non-flat inspector frame")
    return inspector, frame


def png_rows(data):
    """A capture's PNG as rows of (r, g, b) tuples, by smoke-engine.py's decoder."""
    spec = importlib.util.spec_from_file_location("smoke_engine", Path(__file__).resolve().with_name("smoke-engine.py"))
    smoke = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(smoke)
    return smoke.png_rows(data)


def test_dom(executable, helper):
    with Host(executable) as host:
        block = host.page("""<!doctype html><style>
            button { position: absolute; left: 14px; top: 598px; width: 120px; height: 32px; }
            </style><h2>Public</h2><h2 aria-hidden=true>Private</h2>
            <button aria-hidden=true>Save</button><button style="top:600px">More</button>
            <select aria-label=Pet><option>Cat</option><option>Dog</option></select>""")

        def by_role(**fields):
            return host.call("dom", block=block, read="query", by="role", exact=True, **fields)["nodes"]

        require([n["name"] for n in by_role(value="heading")] == ["Public", "Private"],
                "explicit role lost an ignored heading")
        require([n["name"] for n in by_role(name="Public")] == ["Public"] and not by_role(name="Private"),
                "name-only queries must match exposed roles only")

        snapshot = host.call("dom", block=block, read="snapshot", includeAll=True, viewportOnly=True)
        nodes = snapshot["nodes"]
        require([n["name"] for n in nodes if n["role"] == "heading"] == ["Public"],
                "includeAll must not expose an ignored heading")
        buttons = [n for n in nodes if n["role"] == "button"]
        require([(n["name"], n["rect"]) for n in buttons] == [("Save", [14, 598, 120, 32])],
                f"expected the partially visible button with its unclipped bounds: {buttons}")
        select = next(n for n in nodes if n["role"] == "combobox")
        require([(n["name"], n["rect"]) for n in select["children"]] ==
                [("Cat", select["rect"]), ("Dog", select["rect"])], "pop-up options must use their select's bounds")

        block = host.page("""<!doctype html>
            <span id=archive aria-hidden=true>Archive</span><span id=restore style="display:none">Restore</span>
            <table role=presentation><tr><td><button aria-labelledby=archive aria-describedby=restore>First</button></td></tr></table>
            <ul role=none><li><button aria-labelledby=restore aria-describedby=archive>Second</button></li></ul>
            <div style="display:contents">
                <label><input type=checkbox checked>Alerts</label>
                <label><input type=checkbox>News</label>
                <div role=checkbox aria-checked=mixed>Updates</div>
            </div>""")

        def descendants(nodes):
            for node in nodes:
                yield node
                yield from descendants(node.get("children", ()))

        def check_controls(nodes):
            buttons = [(n.get("name"), n.get("description")) for n in nodes if n["role"] == "button"]
            require(buttons == [("Archive", "Restore"), ("Restore", "Archive")],
                    f"expected names and descriptions from hidden references: {buttons}")
            checks = [(n.get("name"), n["states"]) for n in nodes if n["role"] == "checkbox"]
            require(checks == [("Alerts", ["checked"]), ("News", []), ("Updates", ["mixed"])],
                    f"expected labelled controls and checked states under display:contents: {checks}")

        for include_all in (False, True):
            snapshot = host.call("dom", block=block, read="snapshot", includeAll=include_all)
            nodes = list(descendants(snapshot["nodes"]))
            require(not any(n.get("tag") in ("table", "ul") for n in nodes),
                    f"presentational containers leaked into snapshot (includeAll={include_all})")
            check_controls(nodes)

        # Both author spellings compute to 'none', still matched by an explicit role.
        require([n["tag"] for n in by_role(value="none")] == ["table", "ul"], "lost presentational roles")
        checks = by_role(value="checkbox", include=["checked"])
        check_controls(by_role(value="button") + checks)
        require([n["checked"] for n in checks] == [True, False, "mixed"], f"wrong checked values: {checks}")
        require([n["name"] for n in by_role(value="button", name="Restore")] == ["Restore"],
                "explicit role did not match the display:none label")

        block = host.page("""<!doctype html><style>
            #deferred { position: absolute; left: 16px; top: 9000px; width: 160px;
                        content-visibility: auto; contain-intrinsic-size: 160px 44px; }
            </style><div id=deferred tabindex=0><span style="display:block;height:28px">Reveal</span></div>""")
        require(not host.call("dom", block=block, read="snapshot", viewportOnly=True)["nodes"],
                "an offscreen control must not appear in a viewport snapshot")
        deferred = host.call("dom", block=block, read="snapshot")["nodes"]
        require(len(deferred) == 1 and deferred[0]["rect"][:3] == [16, 9000, 160],
                f"expected the offscreen control with its document bounds: {deferred}")
        host.evaluate(block, """() => {
            const style = document.getElementById('deferred').style;
            style.top = '40px';
            style.contentVisibility = 'visible';
        }""")
        visible = host.call("dom", block=block, read="snapshot", viewportOnly=True)["nodes"]
        require(len(visible) == 1 and visible[0]["ref"] == deferred[0]["ref"] and
                visible[0].get("name") == "Reveal" and visible[0]["rect"] == [16, 40, 160, 28],
                f"expected the same control with its revealed content bounds: {visible}")
    return "role and name matching, ignored nodes, hidden labels, checked states, viewport and control bounds"


def test_capture_scale(executable, helper):
    with Host(executable) as host:
        # A page shown small (in a picture in picture) renders a quarter px per CSS px.
        block = host.page(SQUARE, scale=0.25)
        shot = host.call("capture", block=block, format="png", scale=2,
                         rect={"x": 90, "y": 90, "width": 40, "height": 40})
        require((shot["width"], shot["height"]) == (80, 80), f"capture is {shot['width']}x{shot['height']}")
        row = png_rows(base64.b64decode(shot["data"]))[40]
        # Rendered at 2 px per CSS px, the square's left edge (CSS px 100, image px 20) steps from white to black in
        # one pixel; the page's own frame scaled up would ramp over 8.
        require(min(row[19]) >= 240 and max(row[20]) <= 15, f"blurred edge: {row[16:24]}")
        eventually(lambda: host.evaluate(block, "() => devicePixelRatio") == 0.25, "the block's own scale again")
    return "a page at 0.25 px per CSS px captured at 2 has one-pixel edges, and its scale back"


def test_inspect(executable, helper):
    with Presentation(helper) as receiver, Host(executable) as host:
        block = host.page()
        inspector, frame = present_inspector(host, block, receiver)
        # Every page-only operation must be rejected before validating its fields.
        unsupported = ("state goto nav dialogs dialog scripts eval edit capture cookies setCookie "
                       "deleteCookie agent appearance allow insecure fileAccess muted credentials downloads "
                       "files dom identity inspect pdf media").split()
        for op in unsupported:
            host.call(op, block=inspector, error="unsupported")
        host.call("close", block=inspector)
        def block_ids():
            return {entry["block"] for entry in host.call("blocks")["blocks"]}
        eventually(lambda: inspector not in block_ids(), "closed inspector removal")
        replacement = host.call("inspect", block=block)["block"]
        require(replacement != inspector and replacement != block, "reopened inspector did not get a new block")
        host.call("close", block=block)
        eventually(lambda: not block_ids(), "inspected page and inspector removal")
    return f"idempotent; 2200x1440 variance={frame['variance']:.1f}; {len(unsupported)} unsupported ops; close/reopen/cascade"


def test_inspector_menu(executable, helper):
    with Presentation(helper) as receiver, Host(executable) as host:
        block = host.page()
        inspector, _ = present_inspector(host, block, receiver)
        def menu():
            right_click(host, inspector, 60, 90, live=True)
            return next((event for event in host.events(inspector)
                         if event["type"] == "contextMenu" and event.get("items")), None)
        event = eventually(menu, "inspector DOM-tree context menu")
        require(event.get("x") == 60 and event.get("y") == 90, f"wrong inspector menu position: {event}")
        choices = []
        def validate(items):
            require(isinstance(items, list) and items, f"invalid menu items: {items}")
            for item in items:
                if item.get("separator") is True:
                    continue
                require(all(name in item for name in ("id", "label", "enabled", "checked", "checkable")),
                        f"incomplete menu item: {item}")
                require(isinstance(item["id"], int) and isinstance(item["label"], str), f"invalid menu item: {item}")
                require(all(isinstance(item[name], bool) for name in ("enabled", "checked", "checkable")),
                        f"invalid menu flags: {item}")
                if "submenu" in item:
                    validate(item["submenu"])
                elif item["enabled"]:
                    choices.append(item)
        validate(event["items"])
        require(choices, f"menu has no enabled leaf item: {event}")
        # Prefer a harmless view action over copy (even though this host is private).
        choice = next((item for item in choices if "Expand" in item["label"]), choices[0])
        require(host.call("menu", block=inspector, item=choice["id"]) == {}, "menu did not answer {}")
    return f"DOM row reports structured items; chose {choice['label']!r} -> {{}}"


def test_shm(executable, helper):
    SHM_MAGIC = 0x414253484D303031
    SHM_CTL_SIZE = 655360
    INPUT_RING_OFFSET = 4096
    INPUT_RING_CAPACITY = 4096
    TEXT_RING_OFFSET = INPUT_RING_OFFSET + INPUT_RING_CAPACITY * 64
    TEXT_RING_BYTES = 65536
    FLAG_FRAMEBUFFER = 1 << 0
    FLAG_INPUT = 1 << 1
    FLAG_AUDIO = 1 << 2
    FLAG_PIXEL_RGBA8 = 1 << 3

    page_html = """<!doctype html><style>
    body { margin: 0; background: #fff; }
    #box { position: absolute; left: 40px; top: 40px; width: 40px; height: 40px; background: #000; }
    #field { position: absolute; left: 20px; top: 120px; width: 200px; height: 30px; }
    </style><div id=box></div><input id=field value=""><script>
    window.clicks = [];
    document.addEventListener('mousedown', e => window.clicks.push([Math.round(e.clientX), Math.round(e.clientY)]));
    </script>"""

    def create_ctl(directory, tag, flags, fps=60, active_ms=250, trim_ms=300):
        ctl_path = os.path.join(directory, f"{tag}.ctl")
        fb_prefix = os.path.join(directory, tag)
        sock_path = os.path.join(directory, f"{tag}.s")
        fd = os.open(ctl_path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o600)
        os.ftruncate(fd, SHM_CTL_SIZE)
        mm = mmap.mmap(fd, SHM_CTL_SIZE, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
        struct.pack_into("<QII", mm, 0, SHM_MAGIC, 1, flags)
        struct.pack_into("<IIII", mm, 16, 0, os.getpid(), 0, 1)
        struct.pack_into("<I", mm, 40, SHM_CTL_SIZE)
        struct.pack_into("<IIII", mm, 64, fps, active_ms, 0, 0)
        struct.pack_into("<QI", mm, 208, 256 << 20, trim_ms)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(sock_path)
        srv.listen(1)
        srv.settimeout(5.0)
        spec = {
            "version": 1,
            "ctl": ctl_path,
            "fbPrefix": fb_prefix,
            "event": sock_path,
            "flags": flags,
            "fps": fps,
            "activeMs": active_ms,
            "trimMs": trim_ms,
        }
        return fd, mm, srv, fb_prefix, spec

    def wait_frame(mm, after_seq):
        def probe():
            seq, = struct.unpack_from("<Q", mm, 128)
            if seq > after_seq and (seq & 1) == 0:
                w, h, stride, dcount, doverflow = struct.unpack_from("<IIIII", mm, 152)
                gen, = struct.unpack_from("<I", mm, 192)
                cap, = struct.unpack_from("<Q", mm, 200)
                if gen > 0 and w > 0 and h > 0:
                    rects = [struct.unpack_from("<IIII", mm, 448 + i * 16) for i in range(min(dcount, 64))]
                    return (seq, w, h, stride, gen, cap, doverflow, rects)
            return None
        return eventually(probe, f"shm frame after seq {after_seq}")

    def read_pixel(fb_prefix, gen, cap, stride, x, y):
        path = f"{fb_prefix}.fb.{gen}"
        with open(path, "rb") as f:
            with mmap.mmap(f.fileno(), cap, mmap.MAP_SHARED, mmap.PROT_READ) as fb:
                off = y * stride + x * 4
                return tuple(fb[off:off + 4])

    with tempfile.TemporaryDirectory(prefix="abshm-e2e-", dir="/tmp") as tmp, Host(executable) as host:
        # Also confirm optional `audio: "system"` is accepted cleanly on open (and backwards-compatible when omitted).
        audio_block = host.call("open", url="about:blank", width=320, height=200, audio="system")["block"]
        require(host.call("close", block=audio_block) == {}, "close audio block failed")
        block = host.page(page_html)
        require(host.call("viewport", block=block, width=400, height=300, scale=1) == {}, "initial viewport failed")
        flags = FLAG_FRAMEBUFFER | FLAG_INPUT | FLAG_AUDIO | FLAG_PIXEL_RGBA8
        fd, mm, srv, fb_prefix, spec = create_ctl(tmp, "main", flags)
        peer = None
        try:
            accepted = {}
            def accept_worker():
                accepted["sock"], _ = srv.accept()
                accepted["sock"].setblocking(False)
            t = threading.Thread(target=accept_worker, daemon=True)
            t.start()
            require(host.call("present", block=block, to={"shm": spec}) == {}, "present shm failed")
            t.join(timeout=5.0)
            peer = accepted.get("sock")
            require(peer is not None, "ABHost did not connect to shm wake socket")

            # 1. Initial full frame into over-allocated 4 MiB fb.1.
            seq1, w, h, stride, gen1, cap1, dover1, _ = wait_frame(mm, 0)
            require((w, h, gen1) == (400, 300, 1), f"unexpected initial frame: {(w, h, gen1)}")
            require(cap1 >= 4 << 20, f"expected >=4 MiB over-alloc, got {cap1}")
            struct.pack_into("<Q", mm, 136, seq1)  # client_ack_seq
            struct.pack_into("<I", mm, 196, gen1)  # client_fb_generation
            px_box = read_pixel(fb_prefix, gen1, cap1, stride, 60, 60)
            px_bg = read_pixel(fb_prefix, gen1, cap1, stride, 10, 10)
            require(px_box[:3] == (0, 0, 0) and px_bg[:3] == (255, 255, 255), f"wrong initial pixels: {px_box}, {px_bg}")

            # 2. Dirty-region partial update: change only #box (40x40) from black to red!
            host.evaluate(block, "() => { document.getElementById('box').style.background = '#ff0000'; }")
            seq2, w2, h2, stride2, gen2, cap2, dover2, rects2 = wait_frame(mm, seq1)
            require((w2, h2, gen2) == (400, 300, 1), f"unexpected dirty frame dims: {(w2, h2, gen2)}")
            require(dover2 == 0 and len(rects2) >= 1, f"expected partial dirty rects, got overflow={dover2} rects={rects2}")
            dirty_area = sum(rw * rh for _, _, rw, rh in rects2)
            require(dirty_area < (w2 * h2) // 2, f"dirty area too large: {dirty_area} vs {w2 * h2}")
            px_box2 = read_pixel(fb_prefix, gen2, cap2, stride2, 60, 60)
            require(px_box2[0] >= 240 and px_box2[1] <= 15 and px_box2[2] <= 15, f"dirty box not red: {px_box2}")
            struct.pack_into("<Q", mm, 136, seq2)

            # 3. In-place resize within over-allocated 4 MiB capacity (600x400 = 960 KiB <= 4 MiB): ZERO realloc!
            struct.pack_into("<III", mm, 264, 600, 400, 1000)
            struct.pack_into("<I", mm, 256, 1)  # viewport_seq = 1
            seq3, w3, h3, stride3, gen3, cap3, _, _ = eventually(
                lambda: (f := wait_frame(mm, seq2)) if struct.unpack_from("<I", mm, 152)[0] == 600 else None,
                "in-place shm resize to 600x400",
            )
            require((w3, h3, gen3) == (600, 400, 1), f"in-place resize reallocated: {(w3, h3, gen3)}")
            struct.pack_into("<Q", mm, 136, seq3)

            # 4. Over-resize growth beyond 4 MiB capacity (1600x1200 = 7.68 MiB -> over-allocated >= 11 MiB, gen=2).
            struct.pack_into("<III", mm, 264, 1600, 1200, 1000)
            struct.pack_into("<I", mm, 256, 2)  # viewport_seq = 2
            def grown_frame():
                seq, = struct.unpack_from("<Q", mm, 128)
                w, h = struct.unpack_from("<II", mm, 152)
                gen, = struct.unpack_from("<I", mm, 192)
                cap, = struct.unpack_from("<Q", mm, 200)
                return (seq, w, h, gen, cap) if (seq & 1) == 0 and (w, h) == (1600, 1200) and gen >= 2 else None
            seq4, _, _, gen4, cap4 = eventually(grown_frame, "grown shm framebuffer 1600x1200")
            require(cap4 >= (11 << 20), f"expected over-allocated >=11 MiB for 7.68 MiB frame, got {cap4}")
            struct.pack_into("<Q", mm, 136, seq4)
            struct.pack_into("<I", mm, 196, gen4)

            # 5. Deferred trim on shrink (back to 300x200 = 240 KiB, trimMs=300): stays gen4 briefly, then trims!
            struct.pack_into("<III", mm, 264, 300, 200, 1000)
            struct.pack_into("<I", mm, 256, 3)  # viewport_seq = 3
            def shrunk_frame():
                seq, = struct.unpack_from("<Q", mm, 128)
                w, h = struct.unpack_from("<II", mm, 152)
                return seq if (seq & 1) == 0 and (w, h) == (300, 200) else None
            seq5 = eventually(shrunk_frame, "shrunk shm frame 300x200")
            struct.pack_into("<Q", mm, 136, seq5)
            def trimmed():
                gen, = struct.unpack_from("<I", mm, 192)
                cap, = struct.unpack_from("<Q", mm, 200)
                trims, = struct.unpack_from("<I", mm, 224)
                return (gen, cap, trims) if gen > gen4 and trims >= 1 and cap <= (5 << 20) else None
            gen_trim, cap_trim, trim_count = eventually(trimmed, "deferred shm framebuffer trim")
            struct.pack_into("<I", mm, 196, gen_trim)

            # 6. Idle sleep + single wake event + lock-free input queue & UTF-8 text ring!
            eventually(lambda: struct.unpack_from("<I", mm, 72)[0] == 1, "host_sleeping == 1 after activeMs")
            wakes_before, = struct.unpack_from("<Q", mm, 96)
            host.evaluate(block, "() => document.getElementById('field').focus()")
            # Enqueue mouse move + mouse down + mouse up + UTF-8 text commit in ONE batch (zero JSON input!).
            write_idx, = struct.unpack_from("<Q", mm, 352)
            def push_ev(kind, action=0, button=0, mods=0, clicks=0, keycode=0, keysym=0, x=0.0, y=0.0, text=b""):
                nonlocal write_idx
                text_off = 0
                if text:
                    tpos, = struct.unpack_from("<Q", mm, 368)
                    text_off = tpos & (TEXT_RING_BYTES - 1)
                    mm[TEXT_RING_OFFSET + text_off:TEXT_RING_OFFSET + text_off + len(text)] = text
                    struct.pack_into("<Q", mm, 368, tpos + len(text))
                slot = write_idx & (INPUT_RING_CAPACITY - 1)
                struct.pack_into("<BBBBIIIQddddHHI", mm, INPUT_RING_OFFSET + slot * 64,
                                 kind, action, button, mods, clicks, keycode, keysym, 0, x, y, 0.0, 0.0,
                                 len(text), 0, text_off)
                write_idx += 1
            push_ev(1, x=60.0, y=60.0)
            push_ev(2, action=1, button=1, clicks=1, x=60.0, y=60.0)
            push_ev(2, action=0, button=1, clicks=1, x=60.0, y=60.0)
            push_ev(5, text="hi 🚀".encode("utf-8"))
            struct.pack_into("<Q", mm, 352, write_idx)
            # Single wake byte wakes sleeping host; all 4 events drain in one burst!
            peer.send(b"\x01")
            eventually(lambda: host.evaluate(block, "() => document.getElementById('field').value") == "hi 🚀",
                       "shm UTF-8 text commit")
            clicks = host.evaluate(block, "() => window.clicks")
            require([60, 60] in clicks, f"shm click not received: {clicks}")
            wakes_after, = struct.unpack_from("<Q", mm, 96)
            require(wakes_after >= wakes_before + 1, "expected host_wake_count to increment on sleep wakeup")

            # 6b. Continuous active burst: while host is awake, pushing 10 more moves requires ZERO extra OS wakes!
            wakes_hot_before, = struct.unpack_from("<Q", mm, 96)
            for i in range(10):
                push_ev(1, x=70.0 + i, y=60.0)
            struct.pack_into("<Q", mm, 352, write_idx)
            eventually(lambda: struct.unpack_from("<Q", mm, 360)[0] == write_idx, "host drained hot-burst inputs")
            wakes_hot_after, = struct.unpack_from("<Q", mm, 96)
            require(wakes_hot_after == wakes_hot_before,
                    f"expected 0 extra OS wakes during active burst, got {wakes_hot_after - wakes_hot_before}")

            # Clean stop.
            require(host.call("present", block=block, to=None) == {}, "present null failed")
        finally:
            if peer is not None:
                peer.close()
            srv.close()
            mm.close()
            os.close(fd)

        # 7. Hybrid mode: Mach zero-copy IOSurface + shm input/control (FLAG_FRAMEBUFFER=0 -> 0 bytes fb!).
        with Presentation(helper) as receiver:
            fd2, mm2, srv2, _, spec2 = create_ctl(tmp, "hybrid", FLAG_INPUT | FLAG_AUDIO)
            peer2 = None
            try:
                accepted2 = {}
                t2 = threading.Thread(target=lambda: accepted2.update(sock=srv2.accept()[0]), daemon=True)
                t2.start()
                require(host.call("present", block=block, to={"mach": receiver.service, "shm": spec2}) == {},
                        "hybrid mach+shm present failed")
                t2.join(timeout=5.0)
                peer2 = accepted2.get("sock")
                require(peer2 is not None, "ABHost did not connect to hybrid shm socket")
                # Mach still delivers zero-copy IOSurface frames while shm allocates 0 framebuffer!
                receiver.wait(lambda m: m.get("hello"), "hybrid Mach hello")
                frame = receiver.wait(lambda m: m.get("block") == block and m.get("width", 0) > 0, "hybrid Mach frame")
                require(frame["width"] > 0 and frame["height"] > 0, f"hybrid Mach frame invalid: {frame}")
                require(struct.unpack_from("<I", mm2, 192)[0] == 0, "hybrid mode should not allocate shm framebuffer")
            finally:
                if peer2 is not None:
                    peer2.close()
                srv2.close()
                mm2.close()
                os.close(fd2)

    return (f"dirty={dirty_area}/{w2 * h2}px; in-place resize gen=1; grow={cap4 >> 20}MiB; "
            f"deferred trim->{cap_trim >> 20}MiB (trims={trim_count}); sleep+wake+UTF8 input; hybrid mach+shm")


TESTS = {
    "welcome": test_welcome,
    "keys": test_keys,
    "clipboard-private": test_clipboard_private,
    "clipboard-system": test_clipboard_system,
    "context-menu": test_context_menu,
    "live": test_live,
    "dom": test_dom,
    "capture-scale": test_capture_scale,
    "inspect": test_inspect,
    "inspector-menu": test_inspector_menu,
    "shm": test_shm,
}


def main():
    global DEADLINE
    if len(sys.argv) < 2 or any(name not in TESTS for name in sys.argv[2:]):
        print(__doc__, file=sys.stderr)
        return 2
    if sys.platform != "darwin":
        print("SKIP: e2e-engine.py requires macOS")
        return 0
    started = time.monotonic()
    DEADLINE = started + 110
    names = sys.argv[2:] or list(TESTS)
    executable = str(Path(sys.argv[1]).resolve() / "ABHost")
    name = "setup"
    try:
        require(os.access(executable, os.X_OK), f"not an executable: {executable}")
        with tempfile.TemporaryDirectory(prefix="abkit-e2e-") as directory:
            helper = str(Path(directory) / "present")
            if any(test in names for test in ("inspect", "inspector-menu", "shm")):
                source = Path(__file__).resolve().parent / "e2e" / "present.c"
                subprocess.run(["/usr/bin/xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra",
                                str(source), "-framework", "CoreFoundation", "-framework", "IOSurface",
                                "-o", helper], check=True, timeout=remaining(30))
            for name in names:
                print(f"{name}: {TESTS[name](executable, helper)}", flush=True)
        print(f"PASS: {len(names)} tests, {time.monotonic() - started:.2f}s (including skipped tests)")
        return 0
    except Exception as error:
        print(f"FAILED {name}: {error}", file=sys.stderr)
        print(f"elapsed: {time.monotonic() - started:.2f}s", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
