"""Run on a disposable, empty graphical editor project. Requires Rust, Clippy and local approval."""

import argparse
import json
import secrets
from http.client import HTTPConnection
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("project", type=Path)
    parser.add_argument("port", type=int)
    args = parser.parse_args()
    root = args.project.resolve(strict=True)
    if not (root / "project.godot").is_file() or any((root / p).exists() for p in ("rust", "rust_bin", "rust_game.gdextension")):
        parser.error("Use a fresh disposable Godot project. The test creates a Rust project and edits its generated source.")

    nonce = secrets.token_hex(32)

    def invoke(action, fail=False, **params):
        request = {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {
                "name": "godot.rust",
                "arguments": {"action": action, **params},
                "target_project": root.as_posix() + "/",
                "_meta": {"rustClient": nonce},
            },
        }
        connection = HTTPConnection("127.0.0.1", args.port, timeout=610)
        try:
            connection.request("POST", "/mcp", json.dumps(request), {"Content-Type": "application/json"})
            response = connection.getresponse()
            assert response.status == 200, response.status
            data = json.load(response)
        finally:
            connection.close()
        if fail:
            assert data["error"]["code"] == -32040, data
            return data["error"]
        assert "result" in data, data
        result = data["result"]["structuredContent"]
        assert result["ok"], result
        print(action, result.get("elapsed_ms", ""), flush=True)
        return result

    assert not invoke("status")["exists"]
    print("Approve the Rust requests in this disposable editor only.", flush=True)
    assert invoke("toolchain")["toolchain"]["rustc"].startswith("rustc ")
    created = invoke("create", class_name="RustRunner")
    source = root / created["source"].removeprefix("res://")
    original = source.read_bytes()
    invoke("create", fail=True)
    invoke("add_node", fail=True, class_name="RustRunner")
    assert source.read_bytes() == original
    for action in ("check", "clippy", "test"):
        result = invoke(action)
        if action == "test":
            assert "1 passed" in result["output"], result
    built = invoke("build")
    assert built["loaded"] and built["reloadable"], built
    first = invoke("inspect", class_name="RustRunner")["classes"][0]
    assert first["base"] == "Node3D" and any(p["name"] == "speed" for p in first["properties"])
    assert any(m["name"] == "reset_position" for m in first["methods"])
    assert invoke("reload")["unchanged"]
    descriptor = root / "rust_game.gdextension"
    previous = descriptor.read_bytes()
    try:
        source.write_bytes(original + b'\nconst BROKEN: i32 = "wrong";\n')
        failure = invoke("build", fail=True)["data"]
        assert any(d["code"] == "E0308" and d["file"] == created["source"] and d["line"] > 0 and d["column"] > 0 for d in failure["diagnostics"]), failure
        assert descriptor.read_bytes() == previous and invoke("status")["loaded"]
    finally:
        source.write_bytes(original)
    invoke("add_node", class_name="RustFollower")
    updated = invoke("build")
    assert updated["reloaded"] and updated["library"] != built["library"], updated
    assert set(invoke("status")["classes"]) == {"RustRunner", "RustFollower"}
    assert invoke("build")["unchanged"]
    print("Rust MCP lifecycle passed")


if __name__ == "__main__":
    main()
