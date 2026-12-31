---
name: godot-mcp-common
summary: 配置、连接并验证 Godot 内置 MCP Server 的通用 Agent Skill。
---

# Godot MCP Common

## 适用范围

当 Agent 需要连接本机 Godot 编辑器内置 MCP Server、检查服务状态、发现工具或判断连接问题时，使用本 Skill。

本 Skill 只负责 MCP 连接配置和通用诊断；3D 场景创建、灯光配置和 Camera Buffer 视觉迭代使用：

```text
godot-mcp-3d-scene.md
```

## 启停服务

使用启用 `mcp_bridge=yes` 的编辑器正常打开项目时，服务自动启动；退出编辑器时自动停止。恢复模式不启动服务。默认地址为 `http://127.0.0.1:30100/mcp`。端口被占用时，后打开的项目使用独立端口。写入确认与服务启停无关。

## 架构

客户端通过 Python 标准库的 stdio 桥接器调用编辑器内置的本机 HTTP 服务。即使 Godot 尚未启动，工具列表仍可用。打开或重启项目后直接调用，无需重启客户端。

## 核心工具

- `godot.api`：用 `{"filter":"Camera3D"}` 查类，用 `{"class_name":"Camera3D","section":"properties","filter":"fov"}` 查属性。`section` 还支持 `methods`、`signals`、`enums`、`constants`、`all`。默认只返回本类成员，`inherited: true` 包含父类。默认值采用 Godot 文档表达式。
- `godot.look`：直接返回当前画面的 PNG 图片。`source` 可选 `editor`（默认）、`2d`、`3d`、`camera` 或 `game`。`camera` 需要相对当前场景根的 `camera_path`，如 `Camera`；`game` 需要运行中且调试器已连接的嵌入式游戏。`max_size` 限制长边，默认 1024，范围 64–2048。
- `godot.execute`：`code` 是返回 Variant 的同步 Rust 函数体，如 `root.map(|n| n.get_child_count()).unwrap_or(0).to_variant()`。`root: Option<Gd<Node>>` 是当前场景根，已导入 godot 预导入模块及 EditorInterface。审批后由 Cargo 单独编译，主线程执行，返回 `output` 和 `value`。构建脚本和原生代码没有沙箱，不要阻塞主线程。无自动保存或回滚。
- `godot.script.inspect/search/edit` 读取、搜索、修改项目内的 .rs；attach 还需提交已构建的 class_name、对应 script_path 和目标 scene_path，目标节点类型须与基类一致。`godot.script.validate` 对游戏 crate 做 cargo check，不验证未引用文件。编辑器工具使用「项目 > 工具 > Rust > Open Rust Editor Tool」打开 rust/tools/editor.rs，按「文件 > 运行」执行相同格式的 Rust 函数体。
- 首次脚本请求必须由用户在编辑器中选择「Run Once」或「Trust Client for 15 Minutes」。60 秒不操作即取消，普通审批 RPC 不可代替。信任范围是这个客户端进程在本项目中的任意代码、游戏启停、输入和撤销重做；不同对话若共用同一个 Bridge 进程也共享授权。标题栏「Revoke MCP Trust」可提前撤销。重启编辑器或 Bridge 后重新授权。直接 HTTP 客户端只在用户授予信任后收到顶层 `_meta.godotSession`，后续放在 `params._meta.godotSession`，不得记录、转发或持久化。
- `godot.scene.inspect`：省略 `scene_path` 或指向当前场景时读取未保存状态。用 `node_path` 定位和 `recursive: true` 展开；检查全局变换、包围盒、网格、材质、灯光、相机、碰撞、脚本和依赖。
- `godot.undo`：先用 `action: "status"` 确认当前操作名，再用 `undo` 或 `redo` 操作一条 Godot 原生记录，可能包含用户自己的操作。脚本需要通过 `EditorInterface.get_editor_undo_redo()` 创建并提交带逆操作的动作，直接写文件或赋值不在此历史中。
- `godot.test`：`action: "project_scan"` 检查场景依赖和节点类型，托管 Rust 项目还需授权 cargo check，不代替运行测试。`godot.build`：先 `status` 列预设，再 `check` 检查指定 `preset`，最后 `export`。例如 `{"action":"export","preset":"Desktop","pack":true,"path":"res://build/release/game.pck"}`。使用独立空目录；可执行程序导出还需要匹配的导出模板。
- `godot.rust`：对应「项目 > 工具 > Rust」。先 `{"action":"status"}`，再用 `toolchain` 检查 Python 3.9+、Rust/Cargo 1.94+ 和 Clippy。`{"action":"create","class_name":"RustPlayer"}` 在 `res://rust/` 创建工程；`add_node` 需要新的 `class_name`。这是 GDExtension 原生节点，不是可挂载的脚本。修改 `rust/src` 后依次 `check`、`clippy`、`test`、`build`。失败时读取 `error.data.diagnostics` 的 `file`、`line`、`column` 和 `code`；成功后可用 `inspect` 查看注册类型和当前场景实例，`reload` 只加载上次构建产物。热重载仅针对编辑器，需重新运行游戏。
- Rust 的 `status` 和 `inspect` 只读。其他操作需单独在图形编辑器审批，不复用 `godot.execute` 的授权。信任当前 Rust 客户端 15 分钟也会启用本次编辑器会话的运行前构建，可随时在 Rust 菜单撤销。Cargo 可能下载并执行依赖代码；`isolation` 描述构建隔离范围，原生动态库在编辑器及游戏中均无沙箱，重新打开项目时也可能自动加载。只批准可信项目和依赖。
- `godot.input`：向当前调试中的游戏发 `{"events":[{"type":"key","key":"Space","pressed":true}]}`，再单独发 `pressed:false` 释放。支持 `mouse_motion`、`mouse_button`、`joy_button`、`joy_axis` 和 `action`。同批按顺序注入，不代表多帧。
- `godot.debug`：用 `level`、`filter`、`limit` 筛选日志、警告、错误和调用栈；下次 `after` 传上次的 `next_after`。`godot.profile`：`{"frames":30}` 采样游戏 CPU、GPU 和内存，GPU 不可用不等于耗时为零。

## 项目选择

先调用 `godot.projects.list`。只打开一个项目时可直接调用；多个项目同时打开时，将目标项目返回的绝对路径作为 `project_root` 传给每次调用。不要将 `res://` 当作项目根目录参数。没有匹配项目时先打开目标项目。连接中断后先核对修改结果，不要盲目重放写入。

## 配置 Agent MCP Client

使用 Python 3 运行引擎源码中的 `editor/plugins/mcp/bridge.py`，路径必须为绝对路径：

```json
{
  "mcpServers": {
    "godot": {
      "command": "python3",
      "args": ["/path/to/godot/editor/plugins/mcp/bridge.py"]
    }
  }
}
```

直接调试原生 HTTP 时，可从项目 `.godot/editor/project_metadata.cfg` 的 `[mcp]` → `endpoint` 获取地址。下文的 HTTP 示例仅用于直接调试。

## 启动 Godot

连接前先确认 Godot 编辑器是否已经运行。如果没有运行，Agent 必须询问用户：

```text
请提供 Godot 编辑器可执行文件路径、Godot 项目路径，以及是否允许我启动编辑器。
```

不得假设源码目录、项目目录、可执行文件名或构建产物位置。启动命令必须使用用户确认的实际路径；如果用户只要求连接而没有授权启动，不得自动启动进程。

如果引擎源码或编辑器二进制刚刚修改过，才需要先重新构建；仅调整场景时不需要重新编译引擎或重启编辑器。

启动后调用 `tools/list`，并使用实际公开的项目状态工具（如果当前服务提供）确认 MCP 服务状态、Endpoint、绑定地址和端口；不要从 Skill 中推测工具名或连接值。

## 认证

本地 MCP 已移除 Token、Bearer Authentication、Token 配置、Token 生成、复制和重置功能。Agent 连接时不需要提供 Token 或 Authorization Header。

安全边界只保留 loopback 绑定：

```text
127.0.0.1 或 ::1
```

关闭认证后，本机其他进程也可能调用 MCP，因此不要将服务绑定到局域网或公网地址。

如果实际运行的 Godot 版本仍要求 Token，说明编辑器没有使用最新构建产物，应先重新编译并重启编辑器；不要向用户反复索要 Token。

## 连接验证顺序

Agent 连接后必须按以下顺序判断：

### 0. 连接前信息确认

按上述规则发现本机地址；仅在目标项目不明确时询问用户。

### 1. 工具发现

先调用标准 MCP 方法：

```text
tools/list
```

确认响应是 JSON-RPC 成功响应，并以实际列表和 Schema 为准。新版公开工具至少应包含：

```text
godot.project.inspect
godot.scene.inspect
godot.scene.mutate
godot.resource.mutate
godot.run
godot.visual.capture
```

旧版的 `godot.scene.add_3d_node`、`godot.scene.set_mesh`、`godot.scene.set_material`、`godot.scene.set_transform` 不要求出现在列表中；它们是隐藏兼容 RPC。

### 2. 服务状态

调用公开项目状态工具：

```text
tools/call
name = godot.project.inspect
arguments = {}
```

如果当前服务仍提供旧的状态兼容 RPC，也可以用于诊断，但不要求它出现在公开工具列表中。

期望结果：

```json
{
  "state": "running",
  "bind_address": "<实际绑定地址>",
  "port": <实际端口>,
  "endpoint": "<实际 Endpoint>"
}
```

同时确认：

```text
state = running
bind_address = 用户确认的地址
port = 用户确认或 status 返回的端口
endpoint = status 返回的实际 Endpoint
```

如果返回的地址或端口与用户配置不一致，暂停任务并询问用户，不要自行修改 MCP Server 配置。

`transaction_active` 是否为 true 取决于当前任务，不是连接成功的必要条件。

### 3. 连接判断

- `200` 且返回 JSON-RPC 结果：连接正常；
- `403`：请求来源或绑定地址不符合本机限制；
- 连接拒绝：检查项目是否已打开、编辑器是否编译了 MCP、是否处于恢复模式，以及当前项目记录的实际地址。

MCP 不再提供 Token 认证，不要添加 Authorization Header，也不要向用户索要 Token。仍然必须保持 loopback-only，不得暴露端口。

## JSON-RPC 调用约定

HTTP 请求必须使用：

```text
POST <用户确认的 MCP Endpoint>
Content-Type: application/json
Headers: none
```

请求结构：

```json
{
  "jsonrpc": "2.0",
  "id": 1,
  "method": "tools/call",
  "params": {
    "name": "godot.project.inspect",
    "arguments": {}
  }
}
```

每次请求使用唯一的数值或字符串 `id`，并检查 HTTP 状态码、JSON-RPC `error` 和 `result`，不能仅根据请求已发送判断成功。

## Agent 工作状态判断

连接成功不等于场景任务可以立即执行。开始场景任务前还要确认：

```text
godot.project.inspect 返回成功，且 tools/list 包含目标工具
tools/list 包含目标工具
Godot 编辑器项目已打开
```

对于新版 3D 场景任务，还应按以下顺序使用：

```text
godot.scene.inspect
godot.scene.mutate
godot.run (action=start)
godot.look (source=game)
godot.run (action=stop)
```

`godot.look` 直接返回图片。`source=game` 是运行中游戏画面；`source=camera` 是当前编辑场景的指定相机预览。

不要使用 `source=editor` 作为 3D 视觉验收的主要工具，因为它捕获的是编辑器界面。

## 常见错误判断

### 找不到工具

```text
-32601 Method not found
Tool is not available
```

处理：重新调用 `tools/list`，确认 MCP Server 二进制版本和工具注册是否为最新。如果旧版细粒度工具不在列表中，先使用新版聚合工具，不要误判为服务损坏。只有在修改 C++ 后新增了新能力时，才需要重新编译引擎并重启 Godot；仅修改场景不需要编译。

### `godot.scene.mutate` 返回 `Unsupported scene operation`

检查：

1. `action` 只写 operation 名，不写完整工具名；
2. 例如正确写 `add_3d_node`，错误写 `godot.scene.add_3d_node`；
3. 重新调用 `tools/list` 读取当前 Schema；
4. 外层提供 `scene_path`，每个 operation 提供自己的节点参数；
5. 当前新版支持：

```text
add_node
add_3d_node
remove_node
rename_node
reparent_node
set_transform
set_property
set_mesh
set_material
```

`set_material` 支持 `color`、`metallic` 和 `roughness`，其中 `metallic`/`roughness` 范围为 0.0 到 1.0。

示例：

```json
{
  "scene_path": "res://<scene>.tscn",
  "operations": [
    {
      "action": "add_3d_node",
      "parent_path": ".",
      "node_type": "MeshInstance3D",
      "node_name": "PBR_Sphere_01"
    }
  ]
}
```

`set_transform` 的 `position`、`rotation_degrees`、`scale` 都必须是三个数值的数组。多个 operation 可以放在同一个 `operations` 数组中，服务按顺序执行并返回 `operation_count` 和 `results`。

### 需要确认

```text
-32020 Tool confirmation is required
```

处理：读取错误中的 `confirmationId`，调用：

```text
godot.confirmation.approve
```

然后只重试原来的同一个写入工具一次。不要跳过确认，也不要重复提交多个写操作。

### 连接状态正常但场景工具失败

依次检查：

1. `scene_path` 是否为 `res://` 下的 `.tscn`；
2. 目标场景是否存在；
3. `node_path` 是否与当前 Scene Tree 一致；
4. 当前是否有未结束的事务；
5. 写入工具是否已保存场景；
6. 运行前是否设置了正确的主场景；
7. 截图前是否等待了渲染完成。

### 截图为灰色或编辑器界面

不要把截图当作场景失败。先确认：

```text
godot.run (action=start) 已成功
已等待几帧
使用 godot.look，source=game，并已连接嵌入式游戏调试器
```

检查编辑态相机时改用 `source=camera` 和相对场景根的 `camera_path`。

### 服务重启或连接中断

若 Godot 重启或 MCPService 断开：

1. 重新建立 HTTP MCP 连接；
3. 再次调用 `tools/list`；
4. 再次调用 `godot.project.inspect`，或调用当前服务实际提供的状态兼容 RPC；
5. 不要假设旧事务、旧确认或旧连接仍然有效。

## 安全规则

- 只连接 `127.0.0.1` 或 `::1`；
- 不执行 shell、任意代码或任意文件操作；
- 不绕过确认策略；
- 不把 MCP 端口暴露到公网或局域网；
- 不将 MCP 当作通用远程控制通道；
- 只调用 Agent 任务所需的已注册工具。

## 连接成功报告

连接和验证完成后，向用户简短报告：

```text
Godot MCP 已连接
Endpoint: <status 返回的实际 Endpoint>
State: running
Tools discovered: <数量>
3D tools: available/unavailable
Camera Buffer capture: available/unavailable
Main scene: verified/not verified
```

