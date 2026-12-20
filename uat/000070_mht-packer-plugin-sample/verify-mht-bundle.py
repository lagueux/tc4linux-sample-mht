#!/usr/bin/env python3
"""UAT 000070 verifier for the Mht.tc4lplugin packer bundle (stdlib only).

Checks the unpacked bundle layout (regular files only, zero symlinks, 0755 executable, zero
stale CHECKSUMS seals), then drives Contents/Linux/Mht over the SDK 2 framed wire:
hello, archive.entries / archive.extract on archives/sample-page.mht and
archives/hostile-traversal.mht, and archive.pack of pack-source/ followed by a byte-exact
re-open round trip.

usage: verify-mht-bundle.py [BUNDLE]
       (default BUNDLE: $HOME/Developer/tc4/tc4linux-plugins-uat/Mht.tc4lplugin)
"""

import base64
import hashlib
import json
import os
import select
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ARCHIVES = os.path.join(HERE, "archives")
PACK_SOURCE = os.path.join(HERE, "pack-source")
DEFAULT_BUNDLE = os.path.join(
    os.path.expanduser("~"), "Developer", "tc4", "tc4linux-plugins-uat", "Mht.tc4lplugin"
)

PNG_SHA256 = "4371149be76808ede2e39736bd07c9a9209f1d6207cfb3a530c7a2e84ab1a5a2"

# Entry path -> exact expected bytes (or ("sha256", hex) for binaries), in archive order.
SAMPLE_PAGE_ENTRIES = [
    ("uat/index.html",
     b"<!DOCTYPE html>\r\n<html><head><link rel=\"stylesheet\" href=\"styles/main.css\"></head>"
     b"<body><h1>Caf\xc3\xa9 UAT 000070</h1><img src=\"images/pixel.png\"></body></html>"),
    ("uat/styles/main.css", b"body {\n  font-family: sans-serif;\n}\nh1 { color: #036; }"),
    ("café.html", "<p>Café page</p>".encode()),
    ("a#b.txt", b"hash # content"),
    ("what?.txt", b"question ? content"),
    ("100%.txt", b"percent % content"),
    ("latin1-café.txt", b"latin-1 location"),
    ("sentinel-no-newline.txt", b"SENTINEL-NO-TRAILING-NEWLINE"),
    ("lf-ending.txt", b"ends-with-lf\n"),
    ("crlf-ending.txt", b"ends-with-crlf\r\n"),
    ("uat/images/pixel.png", ("sha256", PNG_SHA256)),
]

HOSTILE_ENTRIES = [
    ("secret.txt", b"secret"),
    ("foo/bar.txt", b"backslash"),
    ("evil.txt", b"nul"),
    ("%2e%2e/x.txt", b"double-encoded"),
    ("etc/passwd", b"absolute"),
]

PACK_FILES = [
    "index.html",
    "styles/main.css",
    "café.html",
    "a#b.txt",
    "what?.txt",
    "100%.txt",
    "binary-no-newline.bin",
]

failures = []


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + (f"  ({detail})" if detail and not ok else ""))
    if not ok:
        failures.append(name)
    return ok


def host_safe(path):
    if not path or path.startswith("/") or "\\" in path:
        return False
    if any(ord(c) < 0x20 or ord(c) == 0x7F for c in path):
        return False
    return all(seg not in ("", ".", "..") for seg in path.split("/"))


def tree_snapshot(root):
    out = set()
    for dirpath, dirnames, filenames in os.walk(root):
        for n in dirnames + filenames:
            out.add(os.path.relpath(os.path.join(dirpath, n), root))
    return out


# --------------------------------------------------------------------------------------------
# Bundle layout
# --------------------------------------------------------------------------------------------

def verify_layout(bundle):
    print(f"== bundle layout: {bundle}")
    if not check("bundle is a real directory (not a symlink)",
                 os.path.isdir(bundle) and not os.path.islink(bundle)):
        return False
    files, specials = set(), []
    for dirpath, dirnames, filenames in os.walk(bundle, followlinks=False):
        for name in dirnames + filenames:
            full = os.path.join(dirpath, name)
            mode = os.lstat(full).st_mode
            rel = os.path.relpath(full, bundle)
            if stat.S_ISREG(mode):
                files.add(rel)
            elif not stat.S_ISDIR(mode):
                specials.append(rel)
    check("zero symlinks or special files", not specials, ", ".join(specials))
    expected = {"Contents/Resources/manifest.json", "Contents/Linux/Mht"}
    check("exactly manifest.json + Contents/Linux/Mht", files == expected, repr(sorted(files)))
    check("zero stale CHECKSUMS / CHECKSUMS.minisig seals",
          not any(os.path.basename(f).startswith("CHECKSUMS") for f in files))
    exe = os.path.join(bundle, "Contents", "Linux", "Mht")
    if os.path.isfile(exe):
        mode = stat.S_IMODE(os.lstat(exe).st_mode)
        check("Contents/Linux/Mht mode is 0755", mode == 0o755, oct(mode))
    manifest_path = os.path.join(bundle, "Contents", "Resources", "manifest.json")
    try:
        with open(manifest_path, "rb") as fh:
            manifest = json.load(fh)
        check("manifest id/types/extensions/executable",
              manifest.get("id") == "com.tc4linux.sample.mht"
              and manifest.get("types") == ["packer"]
              and manifest.get("extensions") == ["mht", "mhtml"]
              and manifest.get("executable") == "Mht",
              json.dumps(manifest))
    except (OSError, ValueError) as err:
        check("manifest.json parses", False, str(err))
    return not failures


# --------------------------------------------------------------------------------------------
# SDK 2 wire client
# --------------------------------------------------------------------------------------------

class Plugin:
    def __init__(self, exe):
        self.proc = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE)
        self.stderr = bytearray()
        self._t = threading.Thread(target=self._pump_stderr, daemon=True)
        self._t.start()
        self.buf = b""
        self.next_id = 1

    def _pump_stderr(self):
        for chunk in iter(lambda: self.proc.stderr.read(4096), b""):
            self.stderr += chunk

    def send(self, method, payload, rid=None):
        rid = self.next_id if rid is None else rid
        self.next_id = max(self.next_id, rid) + 1
        body = json.dumps({
            "id": rid,
            "method": method,
            "payload": base64.b64encode(json.dumps(payload).encode()).decode(),
        }).encode()
        self.proc.stdin.write(struct.pack(">I", len(body)) + body)
        self.proc.stdin.flush()
        return rid

    def _read_exact(self, n, deadline):
        fd = self.proc.stdout.fileno()
        while len(self.buf) < n:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("plugin did not answer in time")
            ready, _, _ = select.select([fd], [], [], remaining)
            if ready:
                chunk = os.read(fd, 65536)
                if not chunk:
                    raise EOFError("plugin closed stdout")
                self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def read_frame(self, timeout=60.0):
        deadline = time.monotonic() + timeout
        (length,) = struct.unpack(">I", self._read_exact(4, deadline))
        frame = json.loads(self._read_exact(length, deadline))
        if isinstance(frame.get("payload"), str):
            raw = base64.b64decode(frame["payload"])
            frame["payload"] = json.loads(raw) if raw else None
        return frame

    def call(self, method, payload):
        rid = self.send(method, payload)
        frames = []
        while True:
            frame = self.read_frame()
            if frame.get("id") != rid:
                continue
            frames.append(frame)
            if frame.get("isFinal") or frame.get("error"):
                return frames

    def close(self):
        self.proc.stdin.close()
        trailing = self.proc.stdout.read()
        code = self.proc.wait(timeout=30)
        self._t.join(timeout=5)
        return code, trailing


def final_error(frames):
    return frames[-1].get("error")


def entries_of(plugin, archive):
    frames = plugin.call("archive.entries", {"path": archive})
    if final_error(frames):
        return None, frames
    entries = []
    for f in frames:
        if f.get("payload"):
            entries.extend(f["payload"].get("entries", []))
    return entries, frames


def extract(plugin, archive, entry, dest):
    return plugin.call("archive.extract",
                       {"archive": archive, "entry": entry, "destination": dest})


def matches(expected, data):
    if isinstance(expected, tuple):
        return hashlib.sha256(data).hexdigest() == expected[1]
    return data == expected


def verify_wire(bundle, work):
    print("== SDK 2 wire")
    plugin = Plugin(os.path.join(bundle, "Contents", "Linux", "Mht"))
    try:
        hello_frames = plugin.call("hello", {"hostVersion": "1.0.0", "minimumSDKVersion": 2,
                                             "sdkVersion": 2, "services": 3})
        hello = hello_frames[-1].get("payload") or {}
        check("hello: sdkVersion == 2", hello.get("sdkVersion") == 2, json.dumps(hello))
        check("hello: packerCapabilities == pkcap::create (1)",
              hello.get("packerCapabilities") == 1)
        check("hello: packerExtensions == [mht, mhtml]",
              hello.get("packerExtensions") == ["mht", "mhtml"])
        check("hello: no fileSystemCapabilities claimed", "fileSystemCapabilities" not in hello)

        err = final_error(plugin.call("fs.list", {"path": work}))
        check("unsupported fs.list -> notSupported", bool(err) and err.get("kind") == "notSupported",
              json.dumps(err))

        # ---- sample-page.mht -----------------------------------------------------------------
        sample = os.path.join(ARCHIVES, "sample-page.mht")
        entries, frames = entries_of(plugin, sample)
        paths = [e["path"] for e in entries or []]
        check("sample-page.mht: archive.entries lists 11 expected paths in order",
              paths == [p for p, _ in SAMPLE_PAGE_ENTRIES], repr(paths))
        out = os.path.join(work, "sample-extract")
        os.makedirs(out)
        for i, (path, expected) in enumerate(SAMPLE_PAGE_ENTRIES):
            dest = os.path.join(out, f"{i:02d}.out")
            err = final_error(extract(plugin, sample, path, dest))
            data = open(dest, "rb").read() if not err and os.path.isfile(dest) else None
            check(f"sample-page.mht: extract {path!r} byte-exact",
                  data is not None and matches(expected, data),
                  json.dumps(err) if err else repr(data))
        sizes = {e["path"]: e.get("size") for e in entries or []}
        check("sample-page.mht: entry sizes match payload byte counts",
              all(isinstance(exp, tuple) or sizes.get(p) == len(exp)
                  for p, exp in SAMPLE_PAGE_ENTRIES))

        # ---- hostile-traversal.mht ---------------------------------------------------------
        hostile = os.path.join(ARCHIVES, "hostile-traversal.mht")
        jail = os.path.join(work, "jail")
        inner = os.path.join(jail, "inner")
        os.makedirs(inner)
        before = tree_snapshot(work)
        entries, _ = entries_of(plugin, hostile)
        paths = [e["path"] for e in entries or []]
        check("hostile-traversal.mht: entries neutralized to safe relative paths",
              paths == [p for p, _ in HOSTILE_ENTRIES], repr(paths))
        check("hostile-traversal.mht: every entry host-safe (no .., /, \\, NUL, control)",
              bool(paths) and all(host_safe(p) for p in paths))
        produced = set()
        for i, (path, expected) in enumerate(HOSTILE_ENTRIES):
            dest = os.path.join(inner, f"h{i}.out")
            err = final_error(extract(plugin, hostile, path, dest))
            ok = not err and os.path.isfile(dest) and open(dest, "rb").read() == expected
            produced.add(os.path.relpath(dest, work))
            check(f"hostile-traversal.mht: extract {path!r} lands only at its destination", ok,
                  json.dumps(err))
        for raw in ("../../secret.txt", "../x.txt", "/etc/passwd"):
            err = final_error(extract(plugin, hostile, raw, os.path.join(inner, "nope")))
            check(f"hostile-traversal.mht: raw {raw!r} is notFound (never resolved)",
                  bool(err) and err.get("kind") == "notFound", json.dumps(err))
        after = tree_snapshot(work)
        check("hostile-traversal.mht: no file written outside requested destinations",
              after - before == produced, repr(sorted(after - before - produced)))

        # ---- archive.pack + re-open ---------------------------------------------------------
        pack_out = os.path.join(work, "pack-target")
        os.makedirs(pack_out)
        archive = os.path.join(pack_out, "packed.mhtml")
        files = [{"source": os.path.join(PACK_SOURCE, p), "pathInArchive": p} for p in PACK_FILES]
        frames = plugin.call("archive.pack", {"archive": archive, "files": files,
                                              "savePaths": True})
        err = final_error(frames)
        check("archive.pack pack-source/ -> packed.mhtml succeeds", not err, json.dumps(err))
        check("archive.pack streams negotiated keep-alive progress before final",
              len(frames) >= 2 and not frames[0].get("isFinal"))
        check("archive.pack leaves only packed.mhtml (zero QSaveFile temp files)",
              sorted(os.listdir(pack_out)) == ["packed.mhtml"], repr(os.listdir(pack_out)))
        head = open(archive, "rb").read(256) if os.path.isfile(archive) else b""
        check("packed archive is multipart/related MHTML",
              head.startswith(b"MIME-Version: 1.0\r\nContent-Type: multipart/related;"))
        entries, _ = entries_of(plugin, archive)
        paths = [e["path"] for e in entries or []]
        check("re-opened archive lists all 7 pack-source files (HTML root first)",
              sorted(paths) == sorted(PACK_FILES) and bool(paths) and paths[0].endswith(".html"),
              repr(paths))
        rt = os.path.join(work, "roundtrip")
        os.makedirs(rt)
        for i, p in enumerate(PACK_FILES):
            dest = os.path.join(rt, f"{i:02d}.out")
            err = final_error(extract(plugin, archive, p, dest))
            src = open(os.path.join(PACK_SOURCE, p), "rb").read()
            ok = not err and os.path.isfile(dest) and open(dest, "rb").read() == src
            check(f"round-trip {p!r} byte-exact", ok, json.dumps(err))
    finally:
        code, trailing = plugin.close()
    check("plugin exits 0 on stdin EOF", code == 0, str(code))
    check("stdout carries only wire frames (no trailing bytes)", trailing == b"", repr(trailing))


def main():
    bundle = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BUNDLE)
    layout_ok = verify_layout(bundle)
    if layout_ok:
        with tempfile.TemporaryDirectory(prefix="mht-uat-000070-") as work:
            verify_wire(bundle, work)
    print()
    if failures:
        print(f"RESULT: FAIL ({len(failures)} check(s) failed)")
        return 1
    print("RESULT: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
