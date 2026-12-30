"""Run against the MCP dock in a disposable copy of user_temp/godot_learn, with confirmation enabled."""

import argparse
import json
from http.client import HTTPConnection


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, help="Port shown in the MCP dock on 127.0.0.1")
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
    tools = {tool["name"] for tool in rpc("tools/list")["result"]["tools"]}
    assert {"godot.scene.inspect", "godot.scene.mutate", "godot.visual.capture"} <= tools
    scene = {"scene_path": "res://TestMCP.tscn", "recursive": True}
    root = rpc("tools/call", name="godot.scene.inspect", arguments=scene)["result"]
    assert root["name"] == "MCPRoot"
    assert any(node["type"] == "Camera3D" for node in root["children"])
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
