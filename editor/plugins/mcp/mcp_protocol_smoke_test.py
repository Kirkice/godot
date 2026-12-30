"""Run against the MCP server in a disposable copy of user_temp/godot_learn, with confirmation enabled."""

import argparse
import json
from http.client import HTTPConnection
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, nargs="?", default=30100, help="MCP port on 127.0.0.1 (default: 30100)")
    port = parser.parse_args().port

    def rpc(method, **params):
        request = {"jsonrpc": "2.0", "method": method, "id": "迁移验证", "params": params}
        connection = HTTPConnection("127.0.0.1", port, timeout=10)
        try:
            connection.request("POST", "/mcp", json.dumps(request, ensure_ascii=False).encode(), {"Content-Type": "application/json"})
            response = connection.getresponse()
            assert response.status == 200, response.status
            data = json.load(response)
            assert data["id"] == request["id"], data
            return data
        finally:
            connection.close()

    assert rpc("initialize")["result"]["serverInfo"]["name"] == "godot-editor-mcp"
    catalog = rpc("tools/list")["result"]["tools"]
    snapshot = json.loads(Path(__file__).with_name("tools.json").read_text(encoding="utf-8"))
    assert catalog == snapshot, "Rebuild the editor after updating tools.json"
    tools = {tool["name"] for tool in catalog}
    assert {"godot.scene.inspect", "godot.scene.mutate", "godot.visual.capture", "godot.rust"} <= tools

    def call(name, **arguments):
        return rpc("tools/call", name=name, arguments=arguments)

    camera = call("godot.api", class_name="Camera3D", section="properties", filter="fov")["result"]["structuredContent"]
    assert "Node3D" in camera["inheritance"]
    assert any(p["name"] == "fov" and float(p["default_value"]) == 75 for p in camera["properties"])
    methods = call("godot.api", class_name="Camera3D", section="methods", inherited=True, filter="add_child")
    assert any(m["name"] == "add_child" for m in methods["result"]["structuredContent"]["methods"])
    assert call("godot.api", class_name="NoSuchGodotClass")["error"]["code"] == -32602
    assert call("godot.execute", code=" ")["error"]["code"] == -32602
    assert "max_size" in call("godot.look", max_size=63)["error"]["message"]
    scene = {"scene_path": "res://TestMCP.tscn", "recursive": True}
    result = rpc("tools/call", name="godot.scene.inspect", arguments=scene)["result"]
    root = result["structuredContent"]
    assert json.loads(result["content"][0]["text"]) == root
    assert root["name"] == "MCPRoot"
    camera_node = next(node for node in root["children"] if node["type"] == "Camera3D")
    assert camera_node["camera"]["fov"] > 0 and len(camera_node["global_position"]) == 3
    plane = next(node for node in root["children"] if node["name"] == "Plane")
    assert plane["mesh"]["triangle_count"] == 2
    assert call("godot.scene.inspect", scene_path=scene["scene_path"], node_path="..")["error"]
    assert call("godot.debug", limit=0)["error"]["code"] == -32602
    assert call("godot.debug", level="bogus")["error"]["code"] == -32602
    assert isinstance(call("godot.undo")["result"]["structuredContent"]["can_undo"], bool)
    assert "error" not in call("godot.build", action="status")
    for action in ("status", "inspect"):
        result = call("godot.rust", action=action)["result"]
        rust = result["structuredContent"]
        assert json.loads(result["content"][0]["text"]) == rust
        assert isinstance(rust["exists"], bool) and isinstance(rust["loaded"], bool)
        assert isinstance(rust["classes"], list)
    for invalid in (
        {},
        {"action": None},
        {"action": "cargo"},
        {"action": "add_node"},
        {"action": "inspect", "class_name": 123},
        {"action": "inspect", "class_name": "../Player"},
        {"action": "status", "class_name": "Player"},
        {"action": "status", "approved": True},
        {"action": "status", "args": ["--manifest-path", "Cargo.toml"]},
    ):
        error = call("godot.rust", **invalid)["error"]
        assert error["code"] == -32602, error
    assert rpc("tools/call", name="godot.unknown")["error"]["code"] == -32601
    assert rpc("godot.transaction.begin", label="smoke")["result"]["transactionId"]
    try:
        assert rpc("godot.transaction.begin")["error"]["code"] == -32010
        error = rpc("tools/call", name="godot.scene.mutate", arguments={"operations": []})["error"]
        assert error["code"] == -32020, error
        confirmation = error["data"]["confirmationId"]
        assert rpc("godot.confirmation.reject", confirmationId=confirmation)["result"]["outcome"] == "rejected"
    finally:
        assert rpc("godot.transaction.rollback")["result"]["outcome"] == "rolled_back"
    print("MCP protocol smoke test passed")


if __name__ == "__main__":
    main()
