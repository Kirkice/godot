"""Run against the MCP server in a disposable copy of user_temp/godot_learn, with confirmation enabled."""

import argparse
import json
import os
from http.client import HTTPConnection
from pathlib import Path
from tempfile import TemporaryDirectory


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

    def approved(name, **arguments):
        error = call(name, **arguments)["error"]
        assert error["code"] == -32020, error
        confirmation_id = error["data"]["confirmationId"]
        assert rpc("godot.confirmation.approve", confirmationId=confirmation_id)["result"]["outcome"] == "approved"
        return call(name, **arguments)

    project = Path(call("godot.project.inspect")["result"]["structuredContent"]["project_root"])
    with TemporaryDirectory(dir=project, prefix="mcp_smoke_") as tmp:
        folder = Path(tmp)
        base = f"res://{folder.name}/"
        script = folder / "actor.rs"
        script.write_bytes(b"pub struct Actor;\n")
        before_script = script.read_bytes()
        target = folder / "test.tscn"
        target.write_bytes(b'[gd_scene format=3]\n\n[node name="Root" type="Node3D"]\n')
        before_scene = target.read_bytes()
        script_args = {"script_path": base + script.name}
        scene_args = {"scene_path": base + target.name}
        transform = {
            "action": "set_transform",
            "node_path": ".",
            "position": [1, 2, 3],
            "rotation_degrees": [0, 0, 0],
            "scale": [1, 1, 1],
        }
        assert rpc("godot.transaction.begin")["result"]["transactionId"]
        try:
            assert approved("godot.script.edit", action="create", content="pub struct Node;\n", **script_args)["error"]["code"] == -32041
            for invalid_path in (base + "actor.gd", base + "../actor.rs", "res://.godot/actor.rs"):
                assert approved("godot.script.edit", action="create", script_path=invalid_path, content="pub struct Actor;")["error"]["code"] == -32602
            for invalid in ({"action": "update"}, {"action": "other", "content": "oops"}, {"action": "update", "content": 42}):
                assert approved("godot.script.edit", **script_args, **invalid)["error"]["code"] == -32602
            assert script.read_bytes() == before_script
            source = "pub const MCP_TEST_SPEED: i32 = 5;\n"
            assert approved("godot.script.edit", action="update", content=source, **script_args)["result"]
            assert call("godot.script.inspect", **script_args)["result"]["structuredContent"]["content"] == source
            matches = call("godot.script.search", query="MCP_TEST_SPEED")["result"]["structuredContent"]["matches"]
            assert {"path": base + script.name, "matches": 1} in matches
            invalid_batch = [transform, {"action": "remove_node", "node_path": "Missing"}]
            assert approved("godot.scene.mutate", operations=invalid_batch, **scene_args)["error"]["code"] == -32034
            assert target.read_bytes() == before_scene
            assert approved("godot.scene.mutate", operations=[transform], **scene_args)["result"]
            assert call("godot.scene.inspect", **scene_args)["result"]["structuredContent"]["global_position"] == [1, 2, 3]
            saved = target.read_bytes()
            for invalid_class in ("Node3D", "UnbuiltRustClass"):
                response = approved("godot.script.edit", action="attach", class_name=invalid_class, **script_args, **scene_args)
                assert response["error"]["code"] == -32602, response
                assert target.read_bytes() == saved
            edits = [
                {"action": "add_node", "node_name": "Group", "node_type": "Node3D"},
                {"action": "add_3d_node", "node_name": "Cube", "node_type": "MeshInstance3D"},
                {"action": "set_mesh", "node_path": "Cube", "mesh_type": "BoxMesh"},
                {"action": "set_material", "node_path": "Cube", "color": [1, 0, 0]},
                {"action": "set_property", "node_path": "Cube", "property": "visible", "value": False},
                {"action": "rename_node", "node_path": "Cube", "new_name": "Box"},
                {"action": "reparent_node", "node_path": "Box", "new_parent_path": "Group"},
            ]
            assert approved("godot.scene.mutate", operations=edits, **scene_args)["result"]
            box = call("godot.scene.inspect", node_path="Group/Box", **scene_args)["result"]["structuredContent"]
            assert box["mesh"]["triangle_count"] == 12
            assert approved("godot.scene.remove_node", node_path="Group/Box", **scene_args)["result"]
            assert "error" in call("godot.scene.inspect", node_path="Group/Box", **scene_args)
            assert approved("godot.resource.mutate", resource_path=base + "material.tres")["result"]
            assert approved("godot.scene.create", scene_path=base + "new.tscn")["result"]
            assert approved("godot.script.edit", action="create", script_path=base + "new.rs", content="pub struct Player;\n")["result"]
            created = [folder / name for name in ("material.tres", "new.tscn", "new.rs")]
            assert all(file.is_file() for file in created)

            # A failed create must not arrange to delete somebody else's later file.
            late = folder / "missing" / "later.rs"
            response = approved(
                "godot.script.edit", action="create", script_path=base + "missing/later.rs", content="pub struct Player;\n"
            )
            assert response["error"]["code"] == -32042, response
            assert call("godot.project.inspect")["result"]["structuredContent"]["transaction_created_files"] == 3
            late.parent.mkdir()
            late.write_bytes(before_script)

            # A saved edit is no longer dirty. Neither a subsequent write nor a
            # rollback may overwrite it or partially restore any other file.
            saved = target.read_bytes()
            external = saved + b"\n; saved outside the transaction\n"
            target.write_bytes(external)
            assert approved("godot.scene.mutate", operations=[transform], **scene_args)["error"]["code"] == -32040
            assert rpc("godot.transaction.rollback")["error"]["code"] == -32040
            assert target.read_bytes() == external and all(file.exists() for file in created)
            target.write_bytes(saved)
            new_script = created[-1]
            written = new_script.read_bytes()
            new_script.write_bytes(before_script)
            assert rpc("godot.transaction.rollback")["error"]["code"] == -32040
            assert new_script.read_bytes() == before_script
            new_script.write_bytes(written)
        finally:
            assert rpc("godot.transaction.rollback")["result"]["outcome"] == "rolled_back"
        assert target.read_bytes() == before_scene and script.read_bytes() == before_script
        assert not any(file.exists() for file in created)
        assert late.read_bytes() == before_script

        # Non-editable instance descendants are skipped by PackedScene::pack,
        # including any local subtree reparented beneath one.
        (folder / "part.tscn").write_bytes(before_scene + b'\n[node name="Hand" type="Node3D" parent="."]\n')
        header = f'[gd_scene format=3]\n\n[ext_resource type="PackedScene" path="{base}part.tscn" id="1"]\n\n'
        outer = folder / "outer.tscn"
        outer.write_text(
            header
            + '[node name="Root" type="Node3D"]\n\n[node name="Character" parent="." instance=ExtResource("1")]\n'
            + '\n[node name="Weapon" type="Node3D" parent="."]\n',
            encoding="utf-8",
        )
        original = outer.read_bytes()
        hand = "Character/Hand"
        for operation in (
            {"action": "reparent_node", "node_path": "Weapon", "new_parent_path": hand},
            {"action": "add_node", "parent_path": hand, "node_name": "New"},
            {"action": "remove_node", "node_path": hand},
            {**transform, "node_path": hand},
        ):
            response = approved("godot.scene.mutate", scene_path=base + outer.name, operations=[operation])
            assert response["error"]["code"] == -32034, response
            assert outer.read_bytes() == original
        inherited = folder / "inherited.tscn"
        inherited.write_text(header + '[node name="Root" instance=ExtResource("1")]\n', encoding="utf-8")
        original = inherited.read_bytes()
        response = approved("godot.scene.remove_node", scene_path=base + inherited.name, node_path="Hand")
        assert response["error"]["code"] == -32034 and inherited.read_bytes() == original

        alias = folder / "Test.tscn"
        insensitive = alias.exists()
        if not insensitive:
            alias.write_bytes(before_scene)
        assert rpc("godot.transaction.begin")["result"]["transactionId"]
        try:
            add = {"action": "add_node", "scene_path": base + target.name, "node_name": "First"}
            second = {"action": "add_node", "scene_path": base + alias.name, "node_name": "Second"}
            assert approved("godot.scene.mutate", operations=[add, second])["result"]
            assert b"First" in target.read_bytes() and b"Second" in alias.read_bytes()
            assert (b"Second" in target.read_bytes()) == insensitive
            assert approved("godot.scene.mutate", operations=[transform], scene_path=base + alias.name)["result"]

            # Fail on the second save, after a successful write to a file
            # already tracked by this transaction. Root can bypass chmod.
            blocked = folder / "blocked"
            blocked.mkdir()
            other = blocked / "other.tscn"
            other.write_bytes(before_scene)
            before_batch = target.read_bytes()
            try:
                other.chmod(0o444)
                blocked.chmod(0o555)
                if not os.access(blocked, os.W_OK) and not os.access(other, os.W_OK):
                    batch = [
                        {**add, "node_name": "Partial"},
                        {**transform, "scene_path": base + "blocked/other.tscn"},
                    ]
                    response = approved("godot.scene.mutate", operations=batch)
                    assert response["error"]["code"] == -32030, response
                    assert target.read_bytes() == before_batch and other.read_bytes() == before_scene
            finally:
                blocked.chmod(0o755)
                other.chmod(0o644)
        finally:
            assert rpc("godot.transaction.rollback")["result"]["outcome"] == "rolled_back"
        assert target.read_bytes() == alias.read_bytes() == before_scene

    print("MCP protocol smoke test passed")


if __name__ == "__main__":
    main()
