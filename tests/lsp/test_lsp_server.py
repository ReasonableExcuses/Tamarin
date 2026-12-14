#!/usr/bin/env python3
"""
tamarin-lsp E2E Integration Test Suite

Launches `tamarin-lsp --stdio` as a subprocess and tests the JSON-RPC protocol:
  - Framing: Content-Length: <len>\r\n\r\n
  - Lifecycle: initialize -> initialized -> shutdown -> exit
  - Error Handling: Invalid method, uninitialized request
  - Capabilities verification
"""

import sys
import os
import subprocess
import json
import shutil
import pathlib
import time

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
IS_WINDOWS = sys.platform == "win32"
EXE_EXT = ".exe" if IS_WINDOWS else ""

USE_COLOR = sys.stdout.isatty() or os.environ.get("CI") is not None
def green(t): return f"\033[92m{t}\033[0m" if USE_COLOR else t
def red(t): return f"\033[91m{t}\033[0m" if USE_COLOR else t
def cyan(t): return f"\033[96m{t}\033[0m" if USE_COLOR else t
def yellow(t): return f"\033[93m{t}\033[0m" if USE_COLOR else t

def find_lsp_binary() -> pathlib.Path | None:
    env_p = os.environ.get("TAMARIN_LSP_EXE") or os.environ.get("TAMARIN_LSP_BIN")
    if env_p and pathlib.Path(env_p).exists():
        return pathlib.Path(env_p)
    candidates = [
        REPO_ROOT / "build" / "Release",
        REPO_ROOT / "build",
        REPO_ROOT / "build" / "Debug",
        REPO_ROOT / "bin"
    ]
    for c in candidates:
        bin_p = c / f"tamarin-lsp{EXE_EXT}"
        if bin_p.exists():
            return bin_p
    which_p = shutil.which(f"tamarin-lsp{EXE_EXT}")
    return pathlib.Path(which_p) if which_p else None

class LspClient:
    def __init__(self, binary_path: pathlib.Path):
        self.proc = subprocess.Popen(
            [str(binary_path), "--stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0
        )

    def send_raw(self, payload: str):
        content = payload.encode("utf-8")
        header = f"Content-Length: {len(content)}\r\n\r\n".encode("ascii")
        self.proc.stdin.write(header + content)
        self.proc.stdin.flush()

    def send_request(self, method: str, req_id: int, params: dict | None = None):
        msg = {
            "jsonrpc": "2.0",
            "id": req_id,
            "method": method
        }
        if params is not None:
            msg["params"] = params
        self.send_raw(json.dumps(msg))

    def send_notification(self, method: str, params: dict | None = None):
        msg = {
            "jsonrpc": "2.0",
            "method": method
        }
        if params is not None:
            msg["params"] = params
        self.send_raw(json.dumps(msg))

    def read_message(self, timeout_sec: float = 5.0) -> dict | None:
        start_time = time.time()
        # Read headers
        content_length = None
        header_bytes = bytearray()
        while True:
            if time.time() - start_time > timeout_sec:
                return None
            line = self.proc.stdout.readline()
            if not line:
                return None
            line_str = line.decode("ascii", errors="replace").strip()
            if not line_str:
                break
            if line_str.lower().startswith("content-length:"):
                content_length = int(line_str.split(":", 1)[1].strip())

        if content_length is None:
            return None

        body_bytes = self.proc.stdout.read(content_length)
        body_str = body_bytes.decode("utf-8", errors="replace")
        return json.loads(body_str)

    def close(self):
        try:
            self.proc.stdin.close()
            self.proc.stdout.close()
            self.proc.stderr.close()
            self.proc.terminate()
            self.proc.wait(timeout=2.0)
        except Exception:
            pass

def run_tests():
    lsp_bin = find_lsp_binary()
    if not lsp_bin or not lsp_bin.exists():
        print(red("Error: tamarin-lsp executable not found!"))
        sys.exit(1)

    print(cyan("======================================================================"))
    print(cyan(" tamarin-lsp Protocol & Lifecycle E2E Test Suite"))
    print(cyan("======================================================================"))
    print(f"  Binary: {lsp_bin}\n")

    client = LspClient(lsp_bin)
    passed = 0
    failed = 0

    def check(name: str, condition: bool, detail: str = ""):
        nonlocal passed, failed
        if condition:
            passed += 1
            print(f"  {green('[PASS]')} {name}")
        else:
            failed += 1
            print(f"  {red('[FAIL]')} {name} {yellow(f'({detail})') if detail else ''}")

    try:
        # Test 1: Initialize negotiation
        client.send_request("initialize", 1, {
            "processId": os.getpid(),
            "rootUri": "file:///workspace",
            "capabilities": {}
        })
        resp1 = client.read_message()
        check("Initialize response received", resp1 is not None)
        if resp1:
            check("Initialize response id == 1", resp1.get("id") == 1)
            res = resp1.get("result", {})
            caps = res.get("capabilities", {})
            check("Capabilities: textDocumentSync == 2", caps.get("textDocumentSync") == 2)
            check("Capabilities: hoverProvider == True", caps.get("hoverProvider") is True)
            check("Capabilities: definitionProvider == True", caps.get("definitionProvider") is True)
            server_info = res.get("serverInfo", {})
            check("ServerInfo: name == 'tamarin-lsp'", server_info.get("name") == "tamarin-lsp")

        # Test 2: Initialized notification
        client.send_notification("initialized", {})
        check("Initialized notification sent without crash", client.proc.poll() is None)

        # Test 3: Unknown method returns -32601 (MethodNotFound)
        client.send_request("nonexistent/method", 2, {})
        resp3 = client.read_message()
        check("Unknown method response received", resp3 is not None)
        if resp3:
            check("Unknown method id == 2", resp3.get("id") == 2)
            err = resp3.get("error", {})
            check("Unknown method error code == -32601", err.get("code") == -32601)

        # Test 4: Document synchronization & real-time publishDiagnostics
        doc_uri = "file:///workspace/sample.tam"
        client.send_notification("textDocument/didOpen", {
            "textDocument": {
                "uri": doc_uri,
                "languageId": "tamarin",
                "version": 1,
                "text": "int main() {\n    int x = true;\n    return 0;\n}\n"
            }
        })
        diag_msg1 = client.read_message()
        check("didOpen triggers publishDiagnostics notification", diag_msg1 is not None and diag_msg1.get("method") == "textDocument/publishDiagnostics")
        if diag_msg1:
            p = diag_msg1.get("params", {})
            diags = p.get("diagnostics", [])
            check("Type error diagnosed on didOpen", len(diags) > 0, f"Count={len(diags)}")
            if len(diags) > 0:
                check("Diagnostic severity is Error (1)", diags[0].get("severity") == 1)

        # Fix error via didChange
        client.send_notification("textDocument/didChange", {
            "textDocument": {
                "uri": doc_uri,
                "version": 2
            },
            "contentChanges": [
                {"text": "int main() {\n    int x = 42;\n    return x;\n}\n"}
            ]
        })
        diag_msg2 = client.read_message()
        check("didChange triggers updated publishDiagnostics", diag_msg2 is not None and diag_msg2.get("method") == "textDocument/publishDiagnostics")
        if diag_msg2:
            p = diag_msg2.get("params", {})
            diags = p.get("diagnostics", [])
            check("Squiggles cleared (0 diagnostics) on fix", len(diags) == 0, f"Count={len(diags)}")

        # Test 5: Navigation requests on open document
        # 5a. Hover on 'x'
        client.send_request("textDocument/hover", 3, {
            "textDocument": {"uri": doc_uri},
            "position": {"line": 1, "character": 8} # character 8 is 'x' in '    int x = 42;'
        })
        resp_hover = client.read_message()
        check("Hover response received", resp_hover is not None)
        if resp_hover:
            check("Hover response id == 3", resp_hover.get("id") == 3)
            h_res = resp_hover.get("result", {})
            check("Hover result contains contents", h_res is not None and "contents" in h_res)
            if h_res:
                check("Hover markdown contains 'int x'", "int x" in str(h_res.get("contents", "")))

        # 5b. Go-to-Definition on 'x'
        client.send_request("textDocument/definition", 4, {
            "textDocument": {"uri": doc_uri},
            "position": {"line": 2, "character": 11} # 'x' in 'return x;'
        })
        resp_def = client.read_message()
        check("Definition response received", resp_def is not None)
        if resp_def:
            check("Definition response id == 4", resp_def.get("id") == 4)
            d_res = resp_def.get("result", {})
            check("Definition points to same document", d_res is not None and d_res.get("uri") == doc_uri)
            if d_res and "range" in d_res:
                check("Definition points to declaration line 1", d_res["range"]["start"]["line"] == 1)

        # 5c. Find References on 'x'
        client.send_request("textDocument/references", 5, {
            "textDocument": {"uri": doc_uri},
            "position": {"line": 1, "character": 8},
            "context": {"includeDeclaration": True}
        })
        resp_refs = client.read_message()
        check("References response received", resp_refs is not None)
        if resp_refs:
            check("References response id == 5", resp_refs.get("id") == 5)
            refs_list = resp_refs.get("result", [])
            check("Found 2 references for 'x'", len(refs_list) == 2, f"Count={len(refs_list)}")

        # 5d. Document Symbols
        client.send_request("textDocument/documentSymbol", 6, {
            "textDocument": {"uri": doc_uri}
        })
        resp_syms = client.read_message()
        check("DocumentSymbol response received", resp_syms is not None)
        if resp_syms:
            check("DocumentSymbol response id == 6", resp_syms.get("id") == 6)
            syms_list = resp_syms.get("result", [])
            check("Document has 'main' symbol", any(s.get("name") == "main" for s in syms_list))

        # 5e. Code Completion
        client.send_request("textDocument/completion", 7, {
            "textDocument": {"uri": doc_uri},
            "position": {"line": 1, "character": 4}
        })
        resp_comp = client.read_message()
        check("Completion response received", resp_comp is not None)
        if resp_comp:
            check("Completion response id == 7", resp_comp.get("id") == 7)
            comp_list = resp_comp.get("result", [])
            check("Completion offers >= 10 candidates", len(comp_list) >= 10, f"Count={len(comp_list)}")
            labels = {c.get("label") for c in comp_list}
            check("Completion contains 'parallel' keyword", "parallel" in labels)
            check("Completion contains 'int' type", "int" in labels)

        # 5f. Signature Help
        client.send_request("textDocument/signatureHelp", 8, {
            "textDocument": {"uri": doc_uri},
            "position": {"line": 0, "character": 9}
        })
        resp_sig = client.read_message()
        check("SignatureHelp response received", resp_sig is not None)
        if resp_sig:
            check("SignatureHelp response id == 8", resp_sig.get("id") == 8)

        client.send_notification("textDocument/didClose", {
            "textDocument": {"uri": doc_uri}
        })
        diag_msg3 = client.read_message()
        check("didClose clears diagnostics", diag_msg3 is not None and diag_msg3.get("method") == "textDocument/publishDiagnostics")

        # Test 6: Case-insensitive Content-Length, batch request, and explicit id:null
        batch_payload = json.dumps([
            {"jsonrpc": "2.0", "id": None, "method": "nonexistent/nullId"},
            {"jsonrpc": "2.0", "id": 100, "method": "textDocument/hover", "params": {"textDocument": {"uri": doc_uri}, "position": {"line": 0, "character": 0}}}
        ]).encode("utf-8")
        client.proc.stdin.write(f"content-length: {len(batch_payload)}\r\n\r\n".encode("ascii") + batch_payload)
        client.proc.stdin.flush()
        batch_resp = client.read_message()
        check("Batch response is a list of 2", isinstance(batch_resp, list) and len(batch_resp) == 2)
        if isinstance(batch_resp, list) and len(batch_resp) == 2:
            check("Explicit id:null preserved in error response", batch_resp[0].get("id") is None and batch_resp[0].get("error", {}).get("code") == -32601)
            check("Batch second response has id == 100", batch_resp[1].get("id") == 100)

        # Test 7: Shutdown request
        client.send_request("shutdown", 9)
        resp4 = client.read_message()
        check("Shutdown response received", resp4 is not None)
        if resp4:
            check("Shutdown response id == 9", resp4.get("id") == 9)
            check("Shutdown result is null", resp4.get("result") is None)

        # Notification after shutdown must be ignored (no publishDiagnostics)
        client.send_notification("textDocument/didOpen", {
            "textDocument": {
                "uri": "file:///workspace/ignored_after_shutdown.tam",
                "languageId": "tamarin",
                "version": 1,
                "text": "int bad() { return true; }"
            }
        })

        # Test 8: Exit notification terminates process with 0
        client.send_notification("exit")
        ret = client.proc.wait(timeout=3.0)
        check("Process exits cleanly with code 0 on exit notification", ret == 0, f"ExitCode={ret}")

    finally:
        client.close()

    print(cyan("\n======================================================================"))
    print(cyan(f" SCORECARD: {passed} Passed, {failed} Failed"))
    print(cyan("======================================================================\n"))

    if failed > 0:
        sys.exit(1)
    else:
        print(green("ALL tamarin-lsp E2E TESTS PASSED!\n"))

if __name__ == "__main__":
    run_tests()
