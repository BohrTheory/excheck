#!/usr/bin/env python3
"""Verify that the installed clangd offers an include edit inside EXC_THROWS."""
import json
import os
from pathlib import Path
import queue
import shlex
import shutil
import subprocess
import tempfile
import threading
import time


class Client:
    def __init__(self, process):
        self.proc = process
        self.events = queue.Queue()
        self.sequence = 0
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        stream = self.proc.stdout
        try:
            while True:
                headers = {}
                while True:
                    line = stream.readline()
                    if not line:
                        return
                    if not line.strip():
                        break
                    key, value = line.decode("ascii").split(":", 1)
                    headers[key.lower()] = value.strip()
                self.events.put(json.loads(stream.read(int(headers["content-length"]))))
        finally:
            self.events.put(None)

    def write(self, payload):
        data = json.dumps({"jsonrpc": "2.0", **payload}).encode()
        self.proc.stdin.write(f"Content-Length: {len(data)}\r\n\r\n".encode() + data)
        self.proc.stdin.flush()

    def notify(self, method, params):
        self.write({"method": method, "params": params})

    def request(self, method, params):
        self.sequence += 1
        self.write({"id": self.sequence, "method": method, "params": params})
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            msg = self.events.get(timeout=max(0.01, deadline - time.monotonic()))
            if msg is None:
                raise RuntimeError("clangd closed its output")
            if "method" in msg and "id" in msg:
                self.write({"id": msg["id"], "result": None})
            elif msg.get("id") == self.sequence:
                if "error" in msg:
                    raise RuntimeError(msg["error"])
                return msg["result"]
        raise TimeoutError(method)


def verify(root, program, include):
    header = root / "disk_error.hpp"
    header.write_text("#pragma once\nstruct DiskError {};\n")
    seed = root / "seed.cpp"
    seed.write_text('#include "disk_error.hpp"\nDiskError disk;\n')
    demo = root / "demo.cpp"
    prefix = "EXC_THROWS(DiskE"
    demo.write_text('#include <excheck/throws.hpp>\n' + prefix + ")\nvoid load();\n")
    extra = shlex.split(os.environ.get("EXCHECK_TEST_CLANG_FLAGS", ""))
    entries = [dict(directory=str(root), file=str(f),
                    arguments=["clang++", "-std=c++20", "-I" + str(include), *extra, "-c", str(f)])
               for f in (seed, demo)]
    (root / "compile_commands.json").write_text(json.dumps(entries))
    proc = subprocess.Popen([program, "--background-index", "--header-insertion=iwyu", "--log=error"],
                            cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    client = Client(proc)
    try:
        client.request("initialize", {"processId": os.getpid(), "rootUri": root.as_uri(),
                                      "capabilities": {"textDocument": {"completion": {"completionItem": {}}}}})
        client.notify("initialized", {})
        for f in (seed, demo):
            client.notify("textDocument/didOpen", {"textDocument": {
                "uri": f.as_uri(), "languageId": "cpp", "version": 1, "text": f.read_text()}})
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            reply = client.request("textDocument/completion", {"textDocument": {"uri": demo.as_uri()},
                                   "position": {"line": 1, "character": len(prefix)}})
            items = reply.get("items", []) if isinstance(reply, dict) else (reply or [])
            for item in items:
                if "DiskError" not in item.get("label", ""):
                    continue
                edits = item.get("additionalTextEdits", [])
                if any("disk_error.hpp" in e["newText"] and "#include" in e["newText"] for e in edits):
                    print("clangd offers DiskError and the edit #include \"disk_error.hpp\"")
                    return
            time.sleep(0.15)
        raise RuntimeError("clangd did not return the expected additionalTextEdits")
    finally:
        try:
            client.request("shutdown", None)
            client.notify("exit", None)
            proc.wait(timeout=3)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    project = Path(__file__).resolve().parents[1]
    program = os.environ.get("CLANGD") or shutil.which("clangd-19") or shutil.which("clangd")
    if not program:
        raise SystemExit("Install clangd or set CLANGD to its executable to run this LSP test.")
    (project / "build").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=project / "build") as directory:
        verify(Path(directory), program, project / "include")
