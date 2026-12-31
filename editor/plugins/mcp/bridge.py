"""Local stdio MCP adapter for the Godot editor. No editor connection at startup."""

import json
import os
import secrets
import sys
from http.client import HTTPConnection, HTTPException
from pathlib import Path
from urllib.parse import urlsplit


def registry_dir():
    if sys.platform == "darwin":
        cache = Path.home() / "Library/Caches"
    elif os.name == "nt":
        cache = Path(os.environ["LOCALAPPDATA"])
    else:
        cache = Path(os.environ.get("XDG_CACHE_HOME", ""))
        if not cache.is_absolute():
            cache = Path.home() / ".cache"
    return cache / "godot-mcp"


def catalog():
    # The native server embeds the same catalog at build time.
    tools = json.loads(Path(__file__).with_name("tools.json").read_text(encoding="utf-8"))
    for tool in tools:
        tool["inputSchema"]["properties"]["project_root"] = {
            "type": "string",
            "description": "Absolute project directory from godot.projects.list. Required when multiple projects are open.",
        }
    tools.append({
        "name": "godot.projects.list",
        "description": "List live local Godot editors and their project roots. Works before Godot starts.",
        "inputSchema": {"type": "object", "properties": {}, "additionalProperties": False},
    })
    return tools


TOOLS = catalog()
NAMES = {tool["name"] for tool in TOOLS}
REVIEW_TOOLS = {tool["name"] for tool in TOOLS if tool.get("x-godot-requires-confirmation")}
# Never expose the editor-issued credential in tool arguments, logs or results.
SESSIONS = {}
RUST_CLIENTS = {}
SESSION_TOOLS = {"godot.execute", "godot.run", "godot.input", "godot.undo"}


def invoke(endpoint, name, arguments, target=None, timeout=15):
    url = urlsplit(endpoint)
    if url.scheme != "http" or url.hostname not in ("127.0.0.1", "::1") or not url.port or url.path != "/mcp":
        raise ValueError("Invalid local editor endpoint")
    params = {"name": name, "arguments": arguments}
    if target is not None:
        params["target_project"] = target
        params["interactive"] = True
        if name in {"godot.rust", "godot.test", "godot.script.validate"} or (name == "godot.build" and arguments.get("action") == "export"):
            identity = (endpoint, target)
            if identity not in RUST_CLIENTS:
                RUST_CLIENTS[identity] = secrets.token_hex(32)
            params["_meta"] = {"rustClient": RUST_CLIENTS[identity]}
        if name in SESSION_TOOLS and (endpoint, target) in SESSIONS:
            params["_meta"] = {"godotSession": SESSIONS[endpoint, target]}
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": params}).encode()
    connection = HTTPConnection(url.hostname, url.port, timeout=timeout)
    try:
        connection.request("POST", "/mcp", body, {"Content-Type": "application/json"})
        response = connection.getresponse()
        if response.status != 200:
            raise HTTPException(f"Editor returned HTTP {response.status}")
        data = json.load(response)
        if not isinstance(data, dict) or data.get("id") != 1 or data.get("jsonrpc") != "2.0":
            raise ValueError("Unexpected editor response")
        if name == "godot.execute" and target is not None and "result" in data:
            token = data.pop("_meta", {}).get("godotSession")
            if token:
                SESSIONS[endpoint, target] = token
        return data
    finally:
        connection.close()


def editors():
    # Registrations may outlive a crashed process. Never route solely by port or filename.
    for record in sorted(registry_dir().glob("*.url")):
        try:
            endpoint = record.read_text(encoding="utf-8").strip()
            result = invoke(endpoint, "godot.project.inspect", {}, timeout=2)["result"]
            status = result["structuredContent"]
            if str(int(status["editor_pid"])) != record.stem or status["endpoint"] != endpoint:
                continue
            yield {"project_root": status["project_root"], "endpoint": endpoint}
        except (OSError, HTTPException, ValueError, KeyError, TypeError):
            continue


def tool_result(data, error=False):
    return {"isError": error, "content": [{"type": "text", "text": json.dumps(data, ensure_ascii=False)}], "structuredContent": data}


def call(name, arguments):
    projects = list(editors())
    if name == "godot.projects.list":
        return tool_result({"projects": projects})
    root = arguments.pop("project_root", None)
    if root is not None:
        if not isinstance(root, str) or not Path(root).is_absolute():
            return tool_result({"message": "project_root must be an absolute directory"}, True)
        target = Path(root).resolve()
        projects = [p for p in projects if Path(p["project_root"]).resolve() == target]
    if not projects:
        return tool_result({"message": "No matching Godot editor. Open the project in an MCP-enabled editor and call again."}, True)
    if len(projects) != 1:
        return tool_result({"message": "Multiple editors match. Specify project_root or close duplicate instances.", "projects": projects}, True)
    project = projects[0]
    try:
        # Never replay a write after a disconnect: the editor might already have applied it.
        # Leave time for local review, the editor's operation deadline and the response.
        if name in {"godot.execute", "godot.rust", "godot.test", "godot.script.validate"} or (name == "godot.build" and arguments.get("action") == "export"):
            timeout = 680
        elif name == "godot.build":
            timeout = 260
        else:
            timeout = 90 if name in REVIEW_TOOLS or name in SESSION_TOOLS else 15
        response = invoke(project["endpoint"], name, arguments, project["project_root"], timeout=timeout)
    except (OSError, HTTPException, ValueError) as exc:
        return tool_result({"message": f"Editor connection failed: {exc}. Check the project before retrying."}, True)
    if "error" in response:
        return tool_result(response["error"], True)
    return response["result"]


def dispatch(request):
    method = request.get("method")
    if method == "initialize":
        return {"protocolVersion": "2025-03-26", "capabilities": {"tools": {}}, "serverInfo": {"name": "godot-bridge", "version": "1.0.0"}}
    if method == "ping":
        return {}
    if method == "tools/list":
        return {"tools": TOOLS}
    if method == "tools/call":
        params = request.get("params")
        if not isinstance(params, dict) or not isinstance(params.get("name"), str) or params["name"] not in NAMES:
            raise ValueError("Unknown Godot tool")
        arguments = params.get("arguments", {})
        if not isinstance(arguments, dict):
            raise ValueError("Expected an object for arguments")
        return call(params["name"], arguments)
    return None


def main():
    for line in sys.stdin.buffer:
        response = {"jsonrpc": "2.0", "id": None}
        try:
            request = json.loads(line)
            if not isinstance(request, dict) or request.get("jsonrpc") != "2.0" or not isinstance(request.get("method"), str):
                response["error"] = {"code": -32600, "message": "Invalid request"}
            elif "id" not in request:
                continue
            else:
                response["id"] = request["id"]
                result = dispatch(request)
                if result is None:
                    response["error"] = {"code": -32601, "message": "Method not found"}
                else:
                    response["result"] = result
        except (json.JSONDecodeError, UnicodeDecodeError):
            response["error"] = {"code": -32700, "message": "Invalid JSON"}
        except ValueError as exc:
            response["error"] = {"code": -32602, "message": str(exc)}
        print(json.dumps(response, separators=(",", ":")), flush=True)


if __name__ == "__main__":
    main()
