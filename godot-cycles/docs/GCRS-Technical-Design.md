# Godot Cycles Render Server 技术方案

**版本：V1.0 技术设计草案**

| 项目 | 内容 |
|---|---|
| 项目代号 | Godot Cycles Render Server（GCRS） |
| 宿主引擎 | Godot 4.8 |
| 路径追踪核心 | Blender 5.4 Cycles |
| 集成方式 | 独立 C++ 渲染进程 |
| 首发平台 | macOS Apple Silicon |
| 首发计算后端 | CPU / Metal |
| 后续平台 | Windows / Linux |
| 核心目标 | 高质量路径追踪、离线渲染、游戏光照烘焙 |
| 当前阶段 | 技术方案设计，不修改代码 |

---

# 第一章 项目定位

## 1.1 核心目标

为 Godot 引入一套独立于现有实时渲染器的物理路径追踪系统，提供以下能力：

1. **编辑器交互式路径追踪（Interactive Path Tracing）**
2. **高质量离线渲染（Offline Rendering）**
3. **静态全局光照烘焙（Lightmap Baking）**
4. **完整表面结果烘焙（Full Surface Baking）**
5. **固定相机完整着色烘焙（Full Combined）**
6. **反射探针烘焙（Reflection Probe Baking）**
7. **间接光照探针烘焙（Irradiance Probe Baking）**
8. **材质及几何属性烘焙（Texture Baking）**
9. **高质量动画序列渲染（Movie Rendering）**
10. **实时渲染器的参考画面生成（Ground Truth Rendering）**

本质上，我们希望 Godot 同时拥有类似以下系统的能力：

| 参考系统 | 借鉴能力 |
|---|---|
| Unreal Engine Path Tracer | 编辑器路径追踪模式 |
| Unreal Engine GPU Lightmass | 高质量游戏光照烘焙 |
| Unreal Engine Movie Render Queue | 离线电影渲染 |
| Unity Progressive Lightmapper | 渐进式烘焙工作流 |
| Blender Cycles | 物理光传输与路径追踪 |
| Blender Rendered Viewport | 交互式渐进渲染 |
| Substance 3D Designer Baker | 资产纹理烘焙 |

不重新开发光线追踪内核，而是通过 Cycles 复用成熟的物理渲染技术。

## 1.2 设计原则

### 原则一：不侵入现有运行时渲染器

现有 Godot 的：

- Forward+
- Mobile
- Compatibility

全部保留。

Cycles 默认只作为编辑器和离线生产工具，普通游戏导出不携带 Cycles，不增加玩家端依赖。

### 原则二：不依赖完整 Blender

最终用户不需要：

- 安装 Blender。
- 启动 Blender 编辑器。
- 安装 Blender MCP。
- 安装 Python。
- 通过 `.blend` 文件进行数据交换。

我们直接构建独立的 Cycles 渲染程序。

现有 Blender.app 主要用于开发期间的效果对照和验证。

### 原则三：统一场景，多个积分器

相机渲染、Lightmap 烘焙、探针烘焙不应该各自实现一套场景导出系统。

共享以下数据：

- Geometry
- Material
- Texture
- Camera
- Light
- Environment
- Acceleration Structure
- Render Device

不同模式只改变采样入口、积分策略和输出内容。

### 原则四：保留 Godot 原生烘焙器

Cycles 不是直接删除 LightmapperRD，而是作为新的高质量选项。

美术可以根据项目选择：

- 原生 Godot 快速烘焙。
- Cycles 高质量烘焙。
- Cycles 完整表面烘焙。

### 原则五：支持独立升级和故障隔离

Cycles 发生崩溃、GPU 内存不足、驱动错误时，不应导致整个 Godot Editor 一起退出。

---

# 第二章 总体系统架构

## 2.1 系统架构图

```mermaid
flowchart TD
    subgraph Editor[Godot Editor]
        A[Scene Tree]
        B[3D Editor Viewport]
        C[LightmapGI]
        D[Movie Render Queue]
        E[Cycles Settings]
    end

    subgraph Bridge[Godot Cycles Bridge]
        F[Scene Synchronizer]
        G[Material Translator]
        H[Render Job Manager]
        I[Cycles Client]
        J[Result Importer]
    end

    A --> F
    F --> G
    G --> I
    B --> H
    C --> H
    D --> H
    E --> H
    H --> I

    I <-->|IPC / Shared Memory| K

    subgraph Server[Cycles Render Server]
        K[Command Dispatcher]
        L[Scene Manager]
        M[Resource Cache]
        N[Cycles Session Manager]
        O[Device Manager]

        K --> L
        L --> M
        M --> N
        N --> O
    end

    subgraph Core[Cycles Core]
        P[Camera Integrator]
        Q[Surface Bake Integrator]
        R[Probe Integrator]
        S[Embree / BVH]
        T[Metal / CPU / OptiX]
        U[Denoising]
    end

    O --> P
    O --> Q
    O --> R
    P --> S
    Q --> S
    R --> S
    S --> T
    T --> U

    U -->|Render Result| J
    J --> B
    J --> C
    J --> D
```

## 2.2 进程划分

| 模块 | 所属进程 | 职责 |
|---|---|---|
| Godot Editor | Godot | 场景编辑、用户交互 |
| Cycles Client | Godot | 通信、任务管理 |
| Scene Synchronizer | Godot | 场景提取、增量同步 |
| Material Translator | Godot | 材质描述转换 |
| LightmapperCycles | Godot | 接入原生 LightmapGI |
| Cycles Render Server | 独立进程 | 渲染任务执行 |
| Cycles Core | 独立进程 | 路径追踪 |
| Device Manager | 独立进程 | CPU、GPU 管理 |
| Denoiser | 独立进程 | 降噪 |
| Result Importer | Godot | 输出导入及资源生成 |

## 2.3 为什么选择独立进程

| 特性 | 直接链接 Cycles | 独立进程 |
|---|---|---|
| Godot 主程序体积 | 明显增加 | 影响小 |
| 第三方依赖冲突 | 高 | 低 |
| GPU 崩溃隔离 | 较差 | 较好 |
| 独立升级 | 困难 | 容易 |
| 场景数据传输 | 直接访问 | 需要 IPC |
| 内存占用 | 部分数据可直接共享 | 可能存在重复数据 |
| 游戏导出隔离 | 需要额外构建处理 | 天然隔离 |
| 分布式渲染扩展 | 较复杂 | 较方便 |
| 调试和性能分析 | 耦合 | 独立进行 |

要特别注意：独立进程可以隔离应用错误，但不能消除 GPU 驱动重置、系统级显存压力等问题。

---

# 第三章 工程与仓库组织

## 3.1 推荐目录结构

Godot 编辑器模块和独立渲染服务在同一仓库中管理，共享协议头。服务仍单独编译、独立运行，不将 Blender 源码复制到 Godot 仓库。

- Engine/
  - godot/
    - modules/cycles/
    - godot-cycles/
      - server/
      - protocol/
      - tests/
      - cmake/
      - packaging/
      - docs/
    - scene/
    - servers/
  - blender/
    - intern/cycles/
    - lib/
  - build_cycles_release/

### 版本管理策略

- Godot 与 Blender 继续使用各自的 `develop` 分支。
- `modules/cycles` 与 `godot-cycles` 同步提交。只编译编辑器不需要 Blender；构建服务时默认使用与 Godot 同级的 `blender` 和 `build_cycles_release`，可通过 `BLENDER_SOURCE`、`BUILD_DIR` 覆盖。
- 明确记录兼容的 Blender Commit。
- 不直接跟随 Blender 每日最新提交自动升级。
- 每次更新 Cycles 后执行图像回归测试。

当前可以将以下版本作为初始基线：

| 工程 | 基线 |
|---|---|
| Godot | 当前 4.8 开发版本 |
| Blender | `a488c27b8f93` |
| Cycles | 对应 Blender 5.4 Alpha 的源码 |
| macOS ARM64 依赖 | `3cc5e2a51c1f` |

## 3.2 Cycles 独立构建

我已经检查了本地 Blender 的 CMake 配置。

`../blender/CMakeLists.txt:184`

原生提供 `WITH_BLENDER` 开关，允许关闭 Blender 编辑器构建。

`../blender/CMakeLists.txt:637`

提供独立 Cycles 构建选项。

`../blender/intern/cycles/CMakeLists.txt:6`

已经区分了 Blender 内部构建和 Standalone 构建。

所以我们不需要从零拆分 Cycles。

建议的初始构建配置：

| 构建选项 | 初始配置 |
|---|---|
| WITH_BLENDER | OFF |
| WITH_CYCLES | ON |
| WITH_CYCLES_STANDALONE | ON |
| WITH_CYCLES_STANDALONE_GUI | OFF |
| WITH_CYCLES_DEVICE_METAL | ON |
| WITH_CYCLES_EMBREE | ON，按当前构建选项核实 |
| WITH_OPENIMAGEDENOISE | ON |
| WITH_CYCLES_PATH_GUIDING | ON |
| WITH_CYCLES_OSL | 初期关闭 |
| CMAKE_BUILD_TYPE | Release |

在现有 Standalone 构建基础上增加自己的服务端可执行目标，而非直接使用原生 Cycles 命令行程序作为最终服务。

> **重要**：目前已经确认源码存在独立构建路径，但尚未实际编译独立 Cycles Server。现有 Blender.app 编译成功并不等于独立 Cycles 构建已经通过。

---

# 第四章 Cycles 核心模块复用

## 4.1 直接复用的模块

| 源码目录 | 功能 | 策略 |
|---|---|---|
| `intern/cycles/session` | 渲染会话 | 直接复用 |
| `intern/cycles/scene` | 场景管理 | 直接复用 |
| `intern/cycles/device` | 渲染设备 | 直接复用 |
| `intern/cycles/bvh` | 加速结构 | 直接复用 |
| `intern/cycles/graph` | 节点图 | 直接复用 |
| `intern/cycles/kernel` | 路径追踪内核 | 复用并按需扩展 |
| `intern/cycles/integrator` | 路径积分调度 | 复用并扩展 |
| `intern/cycles/subd` | 表面细分 | 后续启用 |
| `intern/cycles/util` | 基础设施 | 直接复用 |
| `intern/cycles/app` | 独立程序 | 作为参考实现 |

## 4.2 不直接依赖的模块

- Blender Editor。
- Blender UI。
- Blender RNA。
- Blender DNA。
- Blender Depsgraph。
- Blender Python API。
- Blender 插件系统。
- Blender 原生场景同步层。

这些功能由 Godot 和我们自己的服务端适配层替代。

## 4.3 已确认的关键接口

`../blender/intern/cycles/session/session.h:131`

Cycles Session 已提供：

| 接口 | 用途 |
|---|---|
| `start` | 开始渲染 |
| `cancel` | 取消渲染 |
| `wait` | 等待渲染结束 |
| `reset` | 重置渲染 |
| `set_pause` | 暂停和恢复 |
| `set_samples` | 调整采样数 |
| `set_output_driver` | 设置结果输出 |
| `set_display_driver` | 设置交互显示 |

这意味着我们不需要重新开发完整的路径追踪任务调度器。

### DisplayDriver

`../blender/intern/cycles/session/display_driver.h:153`

已有半精度 RGBA 数据映射和显示更新接口，可以用于 Godot 的渐进式画面回传。

### OutputDriver

`../blender/intern/cycles/session/output_driver.h:43`

支持：

- 获取 Render Pass。
- 设置 Render Pass。
- 输出完成的 Tile。
- 更新渲染 Tile。
- 读取烘焙输入数据。

这是我们实现离线渲染和纹理烘焙的核心扩展点。

---

# 第五章 渲染服务生命周期

## 5.1 服务启动策略

默认不随 Godot Editor 启动。

第一次执行以下操作时才启动：

- 切换到 Cycles 路径追踪视图。
- 使用 Cycles 烘焙 Lightmap。
- 执行离线渲染。
- 执行探针烘焙。

服务启动后保持常驻，以减少重复初始化。

```mermaid
stateDiagram-v2
    [*] --> Stopped
    Stopped --> Starting: 首次使用
    Starting --> Initializing: 协议握手
    Initializing --> Ready: 设备初始化完成
    Ready --> Syncing: 场景更新
    Syncing --> Ready: 同步完成
    Ready --> Rendering: 提交任务
    Rendering --> Paused: 暂停
    Paused --> Rendering: 恢复
    Rendering --> Ready: 完成或取消
    Rendering --> Syncing: 交互场景变更
    Ready --> Stopped: 空闲释放
    Rendering --> Failed: 渲染错误
    Failed --> Starting: 用户重启
    Ready --> Stopped: 编辑器退出
```

## 5.2 服务运行模式

| 模式 | 说明 |
|---|---|
| Interactive | 视口交互式路径追踪 |
| Background | 后台烘焙 |
| Offline | 高质量离线渲染 |
| Batch | 多任务批量渲染 |
| Headless | 无界面自动化构建 |
| Remote | 后续远程渲染扩展 |

## 5.3 多任务策略

初期采用单服务、单重型 GPU 任务模式。

不建议交互式渲染和高质量烘焙同时抢占同一块 GPU。

建议优先级：

| 任务 | 优先级 |
|---|---:|
| 用户主动取消 | 100 |
| 交互式场景更新 | 90 |
| 用户手动渲染 | 80 |
| Lightmap 烘焙 | 70 |
| 动画序列任务 | 60 |
| 后台增量缓存 | 30 |

长时间离线任务不应因为用户移动视角而自动丢失进度。此时可以暂停交互式预览，继续使用 Godot 原生视口。

---

# 第六章 IPC 进程间通信设计

这是独立进程方案的关键基础设施。

## 6.1 通信方案

采用双通道结构：

```mermaid
flowchart LR
    subgraph Godot
        A[Cycles Client]
        B[Shared Memory Manager]
    end

    subgraph Server
        C[Command Dispatcher]
        D[Shared Memory Manager]
    end

    A <-->|控制指令与事件| C
    B <-->|大块二进制数据| D

    A --> B
    C --> D
```

| 数据类型 | 传输方式 |
|---|---|
| 启动、停止、暂停 | IPC 消息 |
| 渲染参数 | IPC 消息 |
| 相机变换 | IPC 消息 |
| 灯光参数 | IPC 消息 |
| 错误、日志、进度 | IPC 消息 |
| 大型 Mesh | 共享内存 |
| 纹理 | 共享内存或本地缓存 |
| 路径追踪画面 | 共享内存 |
| 最终 EXR | 文件或共享内存 |
| Lightmap Atlas | 共享内存或文件 |

### 平台实现

| 平台 | 控制通道 | 数据通道 |
|---|---|---|
| macOS | Unix Domain Socket | POSIX Shared Memory |
| Linux | Unix Domain Socket | POSIX Shared Memory / memfd |
| Windows | Named Pipe | File Mapping |

建议优先使用本地通信，不默认监听 TCP 网络端口。

## 6.2 预览画面数据量

采用 RGBA16F，每像素 8 字节。

| 分辨率 | 单帧大小 | 30 FPS 原始数据量 |
|---|---:|---:|
| 960 × 540 | 3.96 MiB | 119 MiB/s |
| 1280 × 720 | 7.03 MiB | 211 MiB/s |
| 1920 × 1080 | 15.82 MiB | 475 MiB/s |
| 2560 × 1440 | 28.13 MiB | 844 MiB/s |
| 3840 × 2160 | 63.28 MiB | 1,898 MiB/s |

如果每一帧都通过 Socket 传输完整画面，会造成大量不必要的数据复制。

因此：

- 相机移动时使用动态分辨率。
- 静止时降低画面回传频率。
- 使用共享内存双缓冲或三缓冲。
- 未显示的过期预览帧直接丢弃。
- 优先更新已完成的 Tile。
- 避免 CPU 端重复格式转换。

后续 macOS 可以研究 IOSurface 和 Metal 资源共享，减少 GPU 到 CPU 再到 GPU 的传输，但不能在完成设备互操作验证之前假定可以零拷贝。

## 6.3 协议设计

建议使用版本化二进制协议。

核心消息：

| 消息 | 功能 |
|---|---|
| HELLO | 服务握手 |
| GET_CAPABILITIES | 查询设备和功能 |
| CREATE_SCENE | 创建场景 |
| SYNC_BEGIN | 开始一次场景事务 |
| CREATE_MESH | 上传几何体 |
| CREATE_TEXTURE | 上传纹理 |
| UPDATE_MATERIAL | 更新材质 |
| UPDATE_TRANSFORM | 更新变换 |
| UPDATE_CAMERA | 更新相机 |
| UPDATE_LIGHT | 更新灯光 |
| REMOVE_RESOURCE | 删除资源 |
| SYNC_END | 提交场景事务 |
| START_RENDER | 开始渲染 |
| START_BAKE | 开始烘焙 |
| CANCEL_JOB | 取消任务 |
| FRAME_READY | 预览画面完成 |
| TILE_READY | 局部结果完成 |
| JOB_FINISHED | 任务结束 |
| JOB_FAILED | 任务失败 |
| RELEASE_SCENE | 释放场景 |

每次请求必须携带：

- Protocol Version。
- Session ID。
- Scene ID。
- Scene Revision。
- Job ID。
- Payload Size。

通过 Scene Revision 解决异步渲染过程中旧结果覆盖新结果的问题。

## 6.4 安全和稳定性

- 服务默认仅接受当前用户的本地连接。
- 每个 Godot 编辑器实例拥有独立连接。
- 启动时使用一次性会话凭据。
- 对共享内存大小、偏移量、纹理尺寸进行边界检查。
- 不允许通过通信协议执行任意 Python 或系统命令。
- 服务异常退出时释放共享内存和临时文件。
- 不允许渲染进程随意写入项目外目录。

---

# 第七章 场景同步系统

## 7.1 统一场景描述

设计独立于 Godot 和 Cycles 内部数据布局的场景中间表示。

建议命名为：

**Cycles Scene Description（CSD）**

```mermaid
flowchart TD
    A[Scene Description]
    A --> B[Geometry Resources]
    A --> C[Material Resources]
    A --> D[Texture Resources]
    A --> E[Object Instances]
    A --> F[Light Resources]
    A --> G[Camera Resources]
    A --> H[Environment]
    A --> I[Bake Targets]
    A --> J[Render Settings]

    E --> B
    E --> C
    C --> D
    I --> E
```

不使用 glTF 作为实时同步主协议。

原因是 glTF 无法直接覆盖所有 Godot 光照烘焙语义、编辑器数据、动态场景更新和自定义输出需求。

但可以将 glTF 作为独立资产测试和调试导入方式。

## 7.2 几何体支持

| Godot 类型 | 初期支持 | 最终目标 |
|---|---|---|
| MeshInstance3D | 支持 | 完整 |
| ArrayMesh | 支持 | 完整 |
| PrimitiveMesh | 支持 | 完整 |
| MultiMeshInstance3D | 实例化支持 | 完整 |
| CSGShape3D | 最终生成 Mesh | 完整 |
| GridMap | 实例化展开 | 完整 |
| Skeleton3D | 当前姿态 | 动态变形 |
| Blend Shape | 当前姿态 | 动态变形 |
| GPUParticles3D | 初期不支持 | 几何快照或专门转换 |
| Sprite3D | 面片转换 | 支持 |
| Decal | 初期不支持 | 材质投射转换 |
| FogVolume | 初期不支持 | 体积近似或转换 |

## 7.3 几何数据

每个 Mesh 需要提供：

- 顶点位置。
- 顶点法线。
- 顶点切线。
- 顶点颜色。
- UV0。
- UV2。
- 三角形索引。
- Surface ID。
- Material ID。
- 平滑法线属性。
- 可选的变形数据。

几何体和实例必须分离。

例如场景中存在 10,000 棵相同的树，不应该向 Cycles 上传 10,000 份重复几何数据。

只上传一份 Mesh 和 10,000 个实例 Transform。

## 7.4 坐标系统转换

Godot 与 Blender 常用坐标约定不同：

| 项目 | Godot | Blender |
|---|---|---|
| Up | +Y | +Z |
| Forward | -Z | 常用 -Y，依对象约定 |
| Camera Local Forward | -Z | -Z |
| 坐标系 | 右手系 | 右手系 |

但我们直接使用 Cycles，而不是通过 Blender 场景系统，因此不必机械地将所有数据转换为 Blender 编辑器坐标。

应选定统一的服务端世界坐标约定，分别处理：

- Camera Basis。
- 光源方向。
- 环境全景图方向。
- 法线与切线。
- 非均匀缩放。
- 负缩放与三角形绕序。
- UV 原点约定。
- 球谐函数方向基。

## 7.5 增量同步

不同操作对应不同程度的更新。

| Godot 操作 | Cycles 更新 | BVH 处理 |
|---|---|---|
| 移动相机 | 更新 Camera | 无需重建 |
| 调整曝光 | 显示变换或积分参数更新 | 无需重建 |
| 修改灯光颜色 | 更新 Light | 通常无需几何重建 |
| 修改材质颜色 | 更新 Shader | 通常无需几何重建 |
| 移动物体 | 更新 Transform | 尝试实例层更新 |
| 修改顶点 | 更新 Geometry | Refit 或重建 |
| 修改拓扑 | 重建 Mesh | 重建相关结构 |
| 删除物体 | 删除 Instance | 更新加速结构 |
| 修改环境贴图 | 更新 Background | 更新环境采样分布 |

实际 BVH 是否能够局部更新，取决于 Cycles 对应设备后端的支持。

所有会改变积分结果的操作，都必须正确处理历史采样失效。

---

# 第八章 材质转换系统

这是决定最终画质能否接近 Blender 的核心模块之一。

## 8.1 材质转换架构

```mermaid
flowchart LR
    A[Godot Material] --> B[Material Translator]
    B --> C[Material IR]
    C --> D[Cycles Shader Graph]
    D --> E[Principled BSDF]
    D --> F[Emission]
    D --> G[Transparent BSDF]
    D --> H[Volume Shader]
```

## 8.2 StandardMaterial3D 映射

| Godot 参数 | Cycles 对应参数 |
|---|---|
| Albedo Color | Base Color |
| Albedo Texture | Image Texture |
| Metallic | Metallic |
| Roughness | Roughness |
| Normal Map | Normal Map Node |
| Normal Scale | Normal Strength |
| Emission | Emission Color |
| Emission Energy | Emission Strength |
| Clearcoat | Coat Weight |
| Clearcoat Roughness | Coat Roughness |
| Anisotropy | Anisotropic |
| Subsurface Scattering | Subsurface Weight |
| Refraction | Transmission / IOR 近似 |
| Transparency | Alpha / Transparent BSDF |
| Alpha Scissor | Alpha Threshold |
| UV Scale | Mapping |
| UV Offset | Mapping |
| Vertex Color | Attribute Node |

需要强调：Godot 实时 PBR 与 Cycles Principled BSDF 并不是完全相同的数学模型，即使参数名称一致，也需要进行物理意义校准和效果验证。

## 8.3 ShaderMaterial 支持策略

这是不能忽略的难点。

Godot Shader 是任意可编程 GPU 代码，而 Cycles 使用自己的 Shader Graph 和设备执行系统。

不能简单地将任意 Godot GLSL Shader 直接转换为 Cycles Shader。

建议分四级支持。

| 等级 | 支持方式 |
|---|---|
| Level 1 | StandardMaterial3D / ORMMaterial3D 原生转换 |
| Level 2 | Godot 材质属性预烘焙 |
| Level 3 | 自定义 Cycles Material Override |
| Level 4 | 支持限定语法的材质节点转换 |

### Material Override

允许用户为自定义 Shader 提供专门的离线渲染材质。

例如：

- 游戏运行时使用风格化水体 Shader。
- Cycles 渲染时使用物理水体材质。
- 植被运行时使用复杂风动画。
- Cycles 使用当前帧冻结后的几何和材质。

不得悄悄使用错误材质，无法转换的特性必须显示警告和具体对象。

## 8.4 两种材质模式

| 模式 | 目标 |
|---|---|
| Godot Compatible | 尽量匹配 Godot 运行时表现 |
| Physically Based | 尽量遵循 Cycles 物理光传输 |

对 Lightmap 烘焙优先使用 Godot Compatible。

对离线电影渲染和高品质静帧允许使用 Physically Based。

否则可能出现路径追踪画面很好看，但烘焙到游戏里明显不一致的问题。

---

# 第九章 灯光与环境系统

## 9.1 灯光类型

| Godot | Cycles |
|---|---|
| DirectionalLight3D | Sun |
| OmniLight3D | Point |
| SpotLight3D | Spot |
| AreaLight3D | Area |
| Emissive Material | Emissive Mesh |
| WorldEnvironment | Background Shader |
| PanoramaSkyMaterial | Environment Texture |
| PhysicalSkyMaterial | 天空模型转换或 HDR 快照 |
| ProceduralSkyMaterial | HDR 快照 |

## 9.2 光照单位

统一服务端线性光照计算约定。

必须分别验证：

- 点光源功率。
- 聚光灯锥角。
- 方向光辐照度。
- 面光源尺寸及能量。
- 光源半径。
- 衰减距离。
- Godot Physical Light Units。
- Godot 非物理灯光能量模式。
- Indirect Energy。
- 环境光照强度。
- 相机曝光。

不能仅仅复制 `light_energy` 数值。

对于 Godot 特有的 Range Cutoff 和自定义衰减曲线，需要明确选择兼容实现或物理模式。

## 9.3 建立光照校准场景

建议长期保留以下测试场景：

1. 单个白色漫反射平面。
2. 标准灰球与灰卡。
3. 单点光源不同距离。
4. 不同尺寸的面光源。
5. 方向光与软阴影。
6. HDRI 环境。
7. 封闭 Cornell Box。
8. 玻璃和金属表面。
9. 小窗户室内场景。
10. 大量自发光物体。

每个场景保留 Blender Cycles 参考图及 HDR 原始结果。

---

# 第十章 编辑器交互式路径追踪

## 10.1 产品设计

在现有 Godot 3D 编辑器视口增加渲染模式：

```svg
<svg viewBox="0 0 810 390" xmlns="http://www.w3.org/2000/svg">
<rect x="10" y="8" width="790" height="370" rx="7" stroke="var(--border)" fill="var(--surface)"/>
<g fill="currentColor" font-size="13">
<text x="27" y="34" font-weight="bold">3D</text>
<text x="75" y="34">Transform</text>
<text x="170" y="34">View</text>
<text x="230" y="34">Camera</text>
</g>
<rect x="545" y="17" width="234" height="25" rx="4" fill="none" stroke="var(--accent)"/>
<text x="556" y="34" fill="var(--accent)" font-size="13">Cycles Path Tracing</text>
<path d="M756 27l5 5 5-5" fill="none" stroke="var(--accent)"/>
<rect x="22" y="54" width="766" height="279" rx="4" stroke="var(--border)" fill="none"/>
<g fill="none" stroke="var(--muted)" stroke-width="1.2">
<path d="M84 86L263 119H472L640 86M263 119V232L84 301M472 119V232L640 301M263 232H472M84 86V301H640V86Z"/>
</g>
<path d="M84 86L263 119V232L84 301Z" fill="var(--c1)" fill-opacity=".15"/>
<path d="M472 119L640 86V301L472 232Z" fill="var(--c3)" fill-opacity=".15"/>
<path d="M263 232H472L640 301H84Z" fill="var(--muted)" fill-opacity=".08"/>
<path d="M305 96L392 96L420 106L332 106Z" fill="var(--warning)" fill-opacity=".75"/>
<ellipse cx="362" cy="259" rx="141" ry="23" fill="var(--muted)" fill-opacity=".13"/>
<path d="M210 193L281 174L336 192L266 214Z" fill="var(--c2)" fill-opacity=".35" stroke="var(--c2)"/>
<path d="M210 193V249L266 278V214Z" fill="var(--c2)" fill-opacity=".2" stroke="var(--c2)"/>
<path d="M266 214L336 192V249L266 278Z" fill="var(--c2)" fill-opacity=".1" stroke="var(--c2)"/>
<circle cx="428" cy="212" r="51" fill="var(--c4)" fill-opacity=".2" stroke="var(--c4)"/>
<ellipse cx="410" cy="190" rx="15" ry="9" fill="var(--c4)" fill-opacity=".55"/>
<rect x="540" y="46" width="239" height="163" rx="6" fill="var(--surface)" stroke="var(--border)"/>
<g font-size="13" fill="currentColor">
<text x="557" y="69">Godot Shaded</text>
<text x="557" y="96">Wireframe</text>
<text x="557" y="123">Unshaded</text>
<text x="557" y="150">Lighting Only</text>
</g>
<path d="M550 161H767" stroke="var(--border)"/>
<text x="557" y="186" font-size="13" fill="var(--accent)" font-weight="bold">Cycles Path Tracing</text>
<path d="M746 181l5 5 10-11" stroke="var(--success)" stroke-width="2" fill="none"/>
<g font-size="12" fill="var(--muted)">
<text x="34" y="73">Cycles · Metal GPU · 128 / 512 samples</text>
<text x="34" y="320">Progressive Rendering</text>
<text x="28" y="359">Scene Synced</text>
<text x="560" y="359">Pause</text>
<text x="632" y="359">Restart</text>
<text x="710" y="359">Settings</text>
</g>
<rect x="145" y="352" width="387" height="6" rx="3" fill="var(--border)"/>
<rect x="145" y="352" width="97" height="6" rx="3" fill="var(--success)"/>
</svg>
```

## 10.2 渲染流程

```mermaid
sequenceDiagram
    participant U as 美术
    participant G as Godot Editor
    participant S as Cycles Server
    participant D as GPU

    U->>G: 开启路径追踪
    G->>S: 同步场景
    S->>D: 构建加速结构
    S->>D: 开始采样
    D-->>G: 第一帧预览
    loop 持续累积
        D-->>G: 更新 HDR 画面
    end
    U->>G: 移动相机
    G->>S: 更新 Camera
    S->>D: 重置累积并降低分辨率
    D-->>G: 低采样预览
    U->>G: 停止移动
    S->>D: 恢复高质量采样
    D-->>G: 渐进收敛并降噪
```

## 10.3 动态质量策略

以下是建议初始配置，不是实测性能。

| 状态 | 分辨率比例 | 采样策略 |
|---|---:|---|
| 快速移动相机 | 25% | 1 SPP |
| 缓慢移动相机 | 50% | 1–2 SPP |
| 调整灯光 | 50% | 1–4 SPP |
| 相机静止 | 100% | 持续累积 |
| 最终预览 | 100% | 自适应收敛 |

移动过程中应优先降低延迟，而不是追求每帧高质量。

## 10.4 保留 Godot 编辑能力

即使切换到 Cycles 画面，仍需要支持：

- Gizmo。
- 物体选择。
- 变换工具。
- 编辑器网格。
- 相机辅助线。
- 灯光辅助线。
- 物体轮廓。
- 调试绘制。

建议保留 Godot 原生编辑器的几何拾取和工具系统，Cycles 只替换场景颜色显示层。

需要正确处理深度遮挡和视口投影对齐；对于透明物体、位移材质等两端几何不同的情况，需定义可接受的选择行为。

---

# 第十一章 LightmapGI 烘焙系统

## 11.1 接入现有 Godot 接口

已经确认 Godot 存在完整后端抽象：

`scene/3d/lightmapper.h:116`

以及自定义后端创建入口：

`scene/3d/lightmapper.cpp:55`

建议新增 `LightmapperCycles`，与原生 `LightmapperRD` 并存。

```mermaid
flowchart TD
    A[LightmapGI] --> B[场景收集]
    B --> C[UV2 材质预烘焙]
    C --> D[Atlas Packing]
    D --> E{Baker}
    E --> F[LightmapperRD]
    E --> G[LightmapperCycles]
    G --> H[Cycles Render Server]
    F --> I[统一输出处理]
    H --> I
    I --> J[降噪]
    J --> K[接缝修复与扩边]
    K --> L[方向性编码]
    L --> M[LightmapGIData]
```

现有 `create_custom` 是全局函数指针，并不直接接收每个 LightmapGI 节点的配置。

如果希望不同节点能够独立选择烘焙器，需要扩展后端选择机制，而不是简单全局覆盖。

## 11.2 共享现有烘焙基础设施

| 功能 | 当前实现位置 | 处理策略 |
|---|---|---|
| Scene Collection | LightmapGI | 保留 |
| UV2 数据 | LightmapGI | 保留 |
| 材质预烘焙 | RenderingServer | 保留 |
| Atlas Packing | LightmapperRD | 抽离复用 |
| Geometry Raster | LightmapperRD | 扩展 |
| BVH | Cycles | 替换 |
| 光照求解 | Cycles | 替换 |
| Seam Fix | LightmapperRD | 抽离复用 |
| Dilation | LightmapperRD | 抽离复用 |
| SH Packing | LightmapperRD | 保留编码规则 |
| Probe 数据组织 | LightmapGI | 保留 |
| EXR 输出 | LightmapGI | 保留 |
| 运行时 Lightmap | Godot Renderer | 保留 |

原生 RD 后处理依赖 RenderingDevice，若需要完全无 GPU 的 CPU 烘焙，还需要提供可独立运行的对应后处理路径。

## 11.3 UV2 光栅化

Cycles 原生 Bake 需要每个 Texel 对应的三角形信息。

需要生成：

| 数据 | 用途 |
|---|---|
| Triangle ID | 定位三角形 |
| Barycentric UV | 恢复表面位置 |
| UV Differentials | 抗锯齿、纹理采样 |
| Object ID | 对象定位 |
| Material ID | 材质寻址 |
| Valid Mask | 有效像素 |
| Chart ID | UV 岛识别 |
| Sample Seed | 采样初始化 |

Cycles 当前烘焙实现还涉及单次 Bake Target 的对象索引和三角形偏移。

因此不能简单将多个 Godot Mesh 的 Triangle ID 混合后直接交给原生 BakeManager。

建议首期按目标对象分批烘焙，统一写入 Atlas；后期再实现多对象 Atlas 一次性积分，降低重复调度成本。

## 11.4 光照输出

定义四类主要结果：

| 通道 | 说明 |
|---|---|
| Direct Diffuse | 静态直接光照 |
| Indirect Diffuse | 间接漫反射光照 |
| Shadowmask | 混合光源的阴影可见性 |
| Directional Data | 入射方向信息 |

Lightmap 默认不包含接收表面自身 Albedo。

但反弹路径上的其他表面必须保留真实材质颜色，否则无法得到正确的颜色溢出。

## 11.5 光源分类

| 灯光模式 | 烘焙直接光 | 烘焙间接光 | 运行时直接光 |
|---|---|---|---|
| Disabled | 否 | 否 | 是 |
| Static | 是 | 是 | 否 |
| Dynamic | 否 | 是 | 是 |

建议通过自定义贡献分类，在光源采样和路径贡献累积阶段实现。

不能简单关闭全部动态灯光，也不能直接将全部直接光 Pass 写入 Lightmap。

## 11.6 Directional Lightmap

Godot 当前实现使用 L0 和三个 L1 分量。

`modules/lightmapper_rd/lm_compute.glsl:919`

需要在 Cycles 路径积分阶段记录每条有效光照路径的：

- 入射方向。
- 光照能量。
- 接收表面法线。
- 采样权重。
- 光源分类。

然后按照 Godot 当前的方向性打包语义计算。

```svg
<svg viewBox="0 0 790 215" xmlns="http://www.w3.org/2000/svg">
<g fill="currentColor" font-size="14" text-anchor="middle">
<text x="395" y="22" font-weight="bold">Directional Lightmap Atlas</text>
</g>
<g stroke-width="1.5">
<rect x="25" y="42" width="170" height="121" rx="4" stroke="var(--c1)" fill="var(--c1)" fill-opacity=".12"/>
<rect x="215" y="42" width="170" height="121" rx="4" stroke="var(--c2)" fill="var(--c2)" fill-opacity=".12"/>
<rect x="405" y="42" width="170" height="121" rx="4" stroke="var(--c3)" fill="var(--c3)" fill-opacity=".12"/>
<rect x="595" y="42" width="170" height="121" rx="4" stroke="var(--c4)" fill="var(--c4)" fill-opacity=".12"/>
</g>
<g fill="none" stroke="var(--muted)" stroke-width="1">
<path d="M40 57H105V115H40ZM119 57H180V89H119ZM119 100H180V148H119ZM40 126H105V148H40Z"/>
<path d="M230 57H295V115H230ZM309 57H370V89H309ZM309 100H370V148H309ZM230 126H295V148H230Z"/>
<path d="M420 57H485V115H420ZM499 57H560V89H499ZM499 100H560V148H499ZM420 126H485V148H420Z"/>
<path d="M610 57H675V115H610ZM689 57H750V89H689ZM689 100H750V148H689ZM610 126H675V148H610Z"/>
</g>
<g fill="currentColor" font-size="13" text-anchor="middle">
<text x="110" y="186">L0 · 基础光照</text>
<text x="300" y="186">L1-1 · Y 分量</text>
<text x="490" y="186">L1 0 · Z 分量</text>
<text x="680" y="186">L1+1 · X 分量</text>
</g>
</svg>
```

目标是继续使用现有 Godot Runtime Shader，不增加新的运行时解码体系。

## 11.7 Shadowmask

Shadowmask 是光源可见性信息，而不只是最终阴影颜色。

需要：

- 根据 Godot 现有规则确定目标灯光。
- 对目标灯光进行可见性采样。
- 处理软阴影。
- 处理透明遮挡。
- 独立输出阴影通道。

保持现有 Godot Shadowmask 资源格式和运行时混合规则。

---

# 第十二章 完整表面烘焙系统

这是我们相对于现有 Godot LightmapGI 新增的重要能力。

建议将其设计为独立的 **Surface Bake** 功能，而不只是 LightmapGI 上的一个布尔选项。

## 12.1 烘焙模式定义

| 模式 | Albedo | GI | 直接光 | 自发光 | 视角相关效果 |
|---|---|---|---|---|---|
| Lightmap | 不含 | 包含 | 可选 | 间接贡献 | 不含 |
| Full Diffuse | 包含 | 包含 | 包含 | 包含 | 不含 |
| Full Combined | 包含 | 包含 | 包含 | 包含 | 按指定观察方向 |
| Hybrid | 可选 | 包含 | 可选 | 可选 | 运行时计算 |

## 12.2 Full Diffuse Bake

将以下结果直接写入表面纹理：

- 材质基础颜色。
- 直接漫反射。
- 间接漫反射。
- 静态阴影。
- 自发光。
- 颜色溢出。
- 被积分器求解出的间接反射光照。

运行时可使用 Unshaded 材质。

主要应用：

- 手机游戏。
- 低端 GPU。
- 静态 VR 环境。
- 建筑展示。
- 大型固定场景。

普通场景下可以显著减少运行时光照求解工作，但最终收益还要结合纹理带宽、分辨率、Draw Call 和材质复杂度评估。

## 12.3 Full Combined Bake

指定固定 Camera3D。Cycles 在 UV2 覆盖的表面点直接积分，使用原材质的 UV1、法线和着色参数。金属反射、高光、Fresnel 和透射只代表烘焙时的视角。相机移动后应重新烘焙。

## 12.4 Hybrid Bake（后续可选，不属于 M6）

这是我个人最推荐用于实际游戏生产的模式。

将昂贵的低频光照预计算，将高频视角相关效果留在运行时。

| 光照贡献 | 处理方式 |
|---|---|
| 静态间接漫反射 | Cycles 烘焙 |
| 静态直接漫反射 | Cycles 烘焙或实时 |
| 接触阴影 | 烘焙或实时补充 |
| 金属反射 | Reflection Probe / 实时 |
| 动态高光 | 实时 PBR |
| 玻璃折射 | 实时近似 |
| 动态角色阴影 | 实时 |
| 动态灯光 | 实时 |
| 体积效果 | 实时或独立预计算 |

这样能够尽量接近离线路径追踪的效果，同时保持自由相机和动态交互能力。

---

# 第十三章 Camera Bake 与相机渲染

## 13.1 Camera Render

使用 Godot Camera3D 直接生成路径追踪图像。

需要同步：

- Perspective。
- Orthogonal。
- Frustum Offset。
- FOV。
- Aspect Ratio。
- Near / Far。
- Depth of Field。
- Focus Distance。
- Aperture。
- Motion Blur。
- Exposure。

目标是在同一服务端场景和渲染设置下，使编辑器路径追踪最终帧与离线输出保持一致。

## 13.2 固定机位表面烘焙

在 Cycles 面板打开 **Surface Bake**，选定场景 Camera3D、设备、采样数、反弹次数和每个表面的分辨率。目标为全部或选中的静态 MeshInstance3D，需要无重叠的 UV2。未选中的网格仍参与场景光照。选择 **Bake and Apply** 后保存场景。**Restore Originals** 恢复场景中的原材质，不删除生成的纹理。

- Full Diffuse 保留漫反射颜色与自发光，不固定镜面高光。
- Full Combined 对透视相机使用从表面点指向相机的单位向量，正交相机使用平行观察方向。掠射和背面遵循 Cycles 原生烘焙修正。
- 不从相机成图反向投影，不需要深度、Object ID 或额外机位。输出是一张线性 HDR 图集及按 UV2 采样的无光照材质，而非 LightmapGIData。
- 单图集最大 4096 × 4096。目标使用单通道渲染的 StandardMaterial3D 或 ORMMaterial3D，不支持透明混合和裁切。原材质的覆盖关系随场景保存。

## 13.3 精确画面复现

如果需求是最终画面与离线路径追踪完全一致，优先采用：

- Camera Render 输出。
- HDR 背景图与深度图。
- 预渲染序列帧。
- 全景环境贴图。

不要将镜面反射、景深、体积雾等强行压入普通二维 UV Lightmap。

---

# 第十四章 光照探针系统

## 14.1 Irradiance Probe

保持 Godot 现有 LightmapGI Probe 数据结构。

已经确认：

`scene/3d/lightmap_gi.cpp:1558`

每一个 Probe 使用 9 个 RGB 球谐系数。

建议为 Cycles 扩展 Probe Integrator。

```svg
<svg viewBox="0 0 760 264" xmlns="http://www.w3.org/2000/svg">
<g fill="currentColor" font-size="14" text-anchor="middle">
<text x="185" y="24" font-weight="bold">空间球面路径采样</text>
<text x="566" y="24" font-weight="bold">二阶球谐系数</text>
</g>
<g fill="none" stroke="var(--border)">
<circle cx="185" cy="139" r="95"/>
<ellipse cx="185" cy="139" rx="95" ry="32"/>
<ellipse cx="185" cy="139" rx="40" ry="95"/>
</g>
<g stroke="var(--c1)" stroke-width="1.4">
<path d="M185 139L185 44M185 139L251 71M185 139L280 139M185 139L252 206M185 139L185 234M185 139L118 206M185 139L90 139M185 139L118 71M185 139L222 52M185 139L271 102M185 139L271 176M185 139L222 226M185 139L148 226M185 139L99 176M185 139L99 102M185 139L148 52"/>
</g>
<circle cx="185" cy="139" r="6" fill="var(--accent)"/>
<path d="M307 139H396L385 132M396 139L385 146" stroke="var(--accent)" fill="none" stroke-width="2"/>
<text x="351" y="124" font-size="12" text-anchor="middle" fill="var(--muted)">SH 投影</text>
<g stroke="var(--border)" fill="var(--surface)">
<rect x="423" y="51" width="86" height="47" rx="5"/>
<rect x="521" y="51" width="86" height="47" rx="5"/>
<rect x="619" y="51" width="86" height="47" rx="5"/>
<rect x="423" y="113" width="86" height="47" rx="5"/>
<rect x="521" y="113" width="86" height="47" rx="5"/>
<rect x="619" y="113" width="86" height="47" rx="5"/>
<rect x="423" y="175" width="86" height="47" rx="5"/>
<rect x="521" y="175" width="86" height="47" rx="5"/>
<rect x="619" y="175" width="86" height="47" rx="5"/>
</g>
<g font-size="13" text-anchor="middle" fill="currentColor">
<text x="466" y="79">SH 0</text><text x="564" y="79">SH 1</text><text x="662" y="79">SH 2</text>
<text x="466" y="141">SH 3</text><text x="564" y="141">SH 4</text><text x="662" y="141">SH 5</text>
<text x="466" y="203">SH 6</text><text x="564" y="203">SH 7</text><text x="662" y="203">SH 8</text>
</g>
<text x="564" y="246" fill="var(--muted)" font-size="12" text-anchor="middle">每个系数包含 RGB 光照信息</text>
</svg>
```

球谐投影基本形式：

$$
c_{lm}=\int_{S^2}L(\omega)Y_{lm}(\omega)d\omega
$$

蒙特卡洛估计：

$$
c_{lm}\approx\frac{1}{N}\sum_{i=1}^{N}
\frac{L(\omega_i)Y_{lm}(\omega_i)}{p(\omega_i)}
$$

最后根据 Godot 当前的 SH 基函数、系数顺序、卷积和归一化约定转换。

现有的探针位置生成、四面体化和空间插值可以继续复用。

## 14.2 Reflection Probe

通过 Cycles 在指定探针位置渲染六个方向的 HDR 图像。

后续执行：

- Cubemap 组装。
- 接缝处理。
- GGX 预过滤。
- Roughness Mipmap 生成。
- HDR 压缩。
- Godot 资源导入。

需要注意，Godot 原生 ReflectionProbe 的生成和运行时管理方式与静态外部 Cubemap 资源并不完全相同。

要实现真正可替换的离线 Reflection Probe，需要额外扩展 Godot 的资源或渲染接口，不能假设输出六张 EXR 就可以直接使用。

## 14.3 后续 Adaptive Probe Volume

长期可以开发类似 Unity APV 的自适应探针系统。

根据以下因素动态调整探针密度：

- 几何密度。
- 光照变化梯度。
- 房间边界。
- 门窗区域。
- 遮挡关系。
- 特殊人工指定区域。

这属于独立的运行时 GI 系统扩展，建议放到基础 Cycles 集成稳定之后。

---

# 第十五章 降噪与采样系统

## 15.1 采样策略

优先复用 Cycles 现有能力。

| 功能 | 作用 |
|---|---|
| Low-discrepancy Sampling | 提高收敛效率 |
| Adaptive Sampling | 减少已收敛区域的采样 |
| Multiple Importance Sampling | 提高复杂光照采样效率 |
| Light Tree | 优化大量灯光场景 |
| Russian Roulette | 提前终止低贡献路径 |
| Path Guiding | 改善复杂间接光采样 |
| Sample Clamping | 控制极端亮点，注意偏差 |

并非每种采样机制都能在所有设备、所有 Bake Pass 下工作。

例如 Path Guiding 主要面向 CPU 路径，不能直接假设 Metal GPU 同样支持。

## 15.2 降噪器

| 降噪器 | 使用场景 |
|---|---|
| OpenImageDenoise | 默认离线渲染 |
| OptiX Denoiser | NVIDIA 设备 |
| Godot JNLM | 原生 Lightmap 兼容 |
| None | 校准和高采样参考图 |

相机渲染建议提供：

- Beauty。
- Denoising Albedo。
- Denoising Normal。

Lightmap 降噪额外需要关注：

- UV 岛之间的颜色串扰。
- 不同 Mesh 的错误混合。
- 无效像素处理。
- 阴影边缘模糊。
- SH 各方向通道的一致性。

不能简单将整张 Atlas 作为普通照片直接降噪。

## 15.3 建议质量预设

以下参数用于初始调试，不作为固定性能承诺。

| 质量 | 最大 SPP | 最大反弹 | Noise Threshold |
|---|---:|---:|---:|
| Preview | 16 | 2 | 0.10 |
| Low | 64 | 3 | 0.05 |
| Medium | 256 | 5 | 0.02 |
| High | 1024 | 8 | 0.01 |
| Ultra | 4096 | 12 | 0.003 |
| Reference | 8192 | 16 | 关闭自适应 |

相机 SPP、Lightmap 每 Texel 的采样数、Probe 每点的采样数应独立配置，不能直接当成相同成本。

---

# 第十六章 色彩管理

这是跨引擎渲染中极易出现问题的部分。

## 16.1 基础规范

内部计算默认采用：

- Scene Linear。
- Linear sRGB / Rec.709 工作空间。
- 浮点 HDR 光照。
- 明确区分颜色纹理与数据纹理。

| 数据 | 色彩处理 |
|---|---|
| Albedo | sRGB 解码至 Linear |
| Emission Color | 根据输入标记转换 |
| HDR Environment | Linear |
| Normal | Non-Color |
| Roughness | Non-Color |
| Metallic | Non-Color |
| Lightmap | Linear HDR |
| Shadowmask | Linear Data |
| Beauty EXR | Scene Linear |

## 16.2 显示变换

提供两种独立的显示配置。

### Godot Display

用于与最终游戏画面比较。

采用 Godot 对应的：

- Exposure。
- Tonemapper。
- White Point。
- Color Adjustment。

### Cycles Display

用于高质量电影渲染和 Blender 参考对照。

根据实际打包的 OCIO 配置提供：

- AgX。
- Standard。
- 其他可用 View Transform。

> **重要**：Lightmap、Probe、HDR 数据不允许预先应用 AgX、ACES Tonemapping 或 Gamma 显示变换。

显示变换只能发生在预览或最终需要显示的 SDR 图像输出阶段。

---

# 第十七章 离线电影渲染系统

建议增加独立的 **Cycles Render Queue**。

## 17.1 功能

- 指定 Camera3D。
- 指定帧范围。
- 指定 FPS。
- 指定输出分辨率。
- 渲染单张静帧。
- 渲染动画序列。
- 支持景深。
- 支持运动模糊。
- 支持透明背景。
- 支持 HDR 输出。
- 支持多相机任务。
- 支持断点恢复。
- 支持后台运行。

## 17.2 Render Pass 输出

| Pass | 用途 |
|---|---|
| Combined | 最终图像 |
| Diffuse Direct | 直接漫反射 |
| Diffuse Indirect | 间接漫反射 |
| Glossy Direct | 直接光泽反射 |
| Glossy Indirect | 间接光泽反射 |
| Transmission | 透射 |
| Emission | 自发光 |
| Environment | 环境 |
| AO | 环境遮蔽 |
| Depth | 深度 |
| Normal | 法线 |
| Position | 世界位置 |
| Motion Vector | 运动矢量 |
| Object ID | 物体遮罩 |
| Material ID | 材质遮罩 |
| Cryptomatte | 合成遮罩 |

部分 Pass 需要额外的场景属性和输出适配，按后端能力提供。

## 17.3 输出格式

| 格式 | 使用场景 |
|---|---|
| EXR Half | 默认 HDR 图像 |
| EXR Float | 高精度计算与参考 |
| Multi-layer EXR | 多通道合成 |
| PNG | 最终 SDR 静帧 |
| JPEG | 快速预览 |
| 图片序列 | 动画生产 |

建议优先生成图片序列，再通过独立编码工具生成视频。

这样中间任务失败时，不会导致整段视频重新渲染。

---

# 第十八章 编辑器 UI 设计

## 18.1 全局设置

建议在 Editor Settings 中增加：

- Rendering/
  - Cycles/
    - Server Executable
    - Default Device
    - CPU Thread Limit
    - GPU Memory Budget
    - Shared Memory Budget
    - Cache Directory
    - Cache Size Limit
    - Server Idle Timeout
    - Debug Logging
    - Device Diagnostics

## 18.2 LightmapGI Inspector

```svg
<svg viewBox="0 0 760 615" xmlns="http://www.w3.org/2000/svg">
<rect x="100" y="10" width="560" height="595" rx="8" stroke="var(--border)" fill="var(--surface)"/>
<text x="120" y="38" font-size="17" fill="currentColor" font-weight="bold">LightmapGI</text>
<path d="M100 51H660" stroke="var(--border)"/>
<g fill="currentColor" font-size="14">
<text x="120" y="77" font-weight="bold">Baking</text>
<text x="137" y="108">Baker</text>
<text x="137" y="140">Bake Mode</text>
<text x="137" y="172">Quality</text>
<text x="137" y="204">Directional</text>
<text x="137" y="236">Shadowmask</text>
<text x="120" y="272" font-weight="bold">Cycles Integrator</text>
<text x="137" y="303">Device</text>
<text x="137" y="335">Max Samples</text>
<text x="137" y="367">Max Bounces</text>
<text x="137" y="399">Adaptive Sampling</text>
<text x="137" y="431">Noise Threshold</text>
<text x="137" y="463">Light Tree</text>
<text x="137" y="495">Denoiser</text>
<text x="137" y="527">Material Mode</text>
</g>
<g stroke="var(--border)" fill="none">
<rect x="348" y="90" width="292" height="25" rx="4"/>
<rect x="348" y="122" width="292" height="25" rx="4"/>
<rect x="348" y="154" width="292" height="25" rx="4"/>
<rect x="348" y="218" width="292" height="25" rx="4"/>
<rect x="348" y="285" width="292" height="25" rx="4"/>
<rect x="348" y="317" width="292" height="25" rx="4"/>
<rect x="348" y="349" width="292" height="25" rx="4"/>
<rect x="348" y="413" width="292" height="25" rx="4"/>
<rect x="348" y="477" width="292" height="25" rx="4"/>
<rect x="348" y="509" width="292" height="25" rx="4"/>
<path d="M116 255H644M116 548H644"/>
</g>
<g font-size="13" fill="currentColor">
<text x="360" y="107" fill="var(--accent)" font-weight="bold">Cycles</text>
<text x="360" y="139">Lightmap</text>
<text x="360" y="171">High</text>
<text x="360" y="235">Overlay</text>
<text x="360" y="302" fill="var(--accent)">Apple Metal GPU</text>
<text x="360" y="334">1024</text>
<text x="360" y="366">8</text>
<text x="360" y="430">0.01</text>
<text x="360" y="494">Open Image Denoise</text>
<text x="360" y="526">Godot Compatible</text>
</g>
<g fill="var(--accent)">
<rect x="350" y="189" width="17" height="17" rx="3"/>
<rect x="350" y="384" width="17" height="17" rx="3"/>
<rect x="350" y="448" width="17" height="17" rx="3"/>
</g>
<g stroke="var(--surface)" stroke-width="2" fill="none">
<path d="M353 197l5 5 7-10M353 392l5 5 7-10M353 456l5 5 7-10"/>
</g>
<rect x="120" y="561" width="250" height="30" rx="4" stroke="var(--border)" fill="none"/>
<rect x="384" y="561" width="256" height="30" rx="4" stroke="var(--accent)" fill="var(--accent)" fill-opacity=".08"/>
<text x="245" y="581" font-size="14" text-anchor="middle" fill="currentColor">Preview Bake</text>
<text x="512" y="581" font-size="14" text-anchor="middle" fill="var(--accent)">Bake with Cycles</text>
</svg>
```

其中 Full Surface Bake 等产生新材质的模式应跳转到独立烘焙面板，避免改变 LightmapGIData 本身的资源语义。

## 18.3 渲染工作面板

建议新增底部 `Cycles` 面板，包含：

- 当前设备。
- 场景同步进度。
- BVH 构建时间。
- Shader 编译时间。
- 渲染进度。
- 当前 Samples。
- 实际渲染速度。
- 峰值内存。
- 当前 Tile。
- 降噪状态。
- 预计剩余时间。
- 取消与暂停。
- 错误和警告。
- 不兼容材质列表。

同时提供设备检测界面，让用户明确看到 CPU、Metal、MetalRT 或其他后端的实际可用状态。

---

# 第十九章 内存、性能与缓存

## 19.1 当前开发机器约束

之前已经检查到本机配置：

| 项目 | 配置 |
|---|---|
| 架构 | Apple Silicon ARM64 |
| CPU | 10 核 |
| 统一内存 | 16 GiB |
| Blender | 5.4 Alpha Release |
| Metal | 构建已启用 |

16 GiB 的统一内存需要重点关注 Godot 和 Cycles 同时持有场景数据的问题。

建议初始资源预算：

| 项目 | 建议预算 |
|---|---:|
| Cycles 场景与加速结构 | 3 GiB |
| Cycles 纹理及工作缓冲 | 2 GiB |
| 渲染输出与降噪 | 1 GiB |
| IPC 共享缓存 | 256 MiB |
| 其余内存 | 留给 Godot 和系统 |

这属于初始软预算，实际需要根据系统内存压力和场景复杂度进行动态调整，并非硬性预留。

## 19.2 Lightmap 内存成本

单张 RGBA16F Atlas：

| 分辨率 | 单层 | 四层方向性数据 |
|---|---:|---:|
| 1024² | 8 MiB | 32 MiB |
| 2048² | 32 MiB | 128 MiB |
| 4096² | 128 MiB | 512 MiB |
| 8192² | 512 MiB | 2 GiB |

这还没有计算：

- 位置纹理。
- 法线纹理。
- Albedo。
- Emission。
- UV 微分数据。
- 采样累积。
- 降噪辅助通道。
- Shadowmask。
- 临时后处理缓冲。

所以不能简单为每张 8K Lightmap 一次性分配所有通道。

必须从初期就支持分块处理和内存预算。

## 19.3 Tile Baking

```svg
<svg viewBox="0 0 760 270" xmlns="http://www.w3.org/2000/svg">
<g fill="currentColor" font-size="14" text-anchor="middle" font-weight="bold">
<text x="157" y="23">4096² Atlas</text>
<text x="561" y="23">当前渲染 Tile</text>
</g>
<rect x="48" y="37" width="216" height="216" stroke="var(--border)" fill="none"/>
<g stroke="var(--border)" fill="none">
<path d="M75 37V253M102 37V253M129 37V253M156 37V253M183 37V253M210 37V253M237 37V253M48 64H264M48 91H264M48 118H264M48 145H264M48 172H264M48 199H264M48 226H264"/>
</g>
<path d="M48 37H264V91H156V118H48Z" fill="var(--success)" fill-opacity=".18"/>
<rect x="156" y="91" width="27" height="27" fill="var(--accent)" fill-opacity=".45" stroke="var(--accent)"/>
<path d="M183 91L455 51M183 118L455 238" fill="none" stroke="var(--accent)" stroke-dasharray="5 5"/>
<rect x="455" y="51" width="196" height="187" stroke="var(--warning)" fill="var(--warning)" fill-opacity=".08"/>
<rect x="468" y="64" width="170" height="161" stroke="var(--accent)" fill="var(--accent)" fill-opacity=".1"/>
<g fill="currentColor" font-size="13" text-anchor="middle">
<text x="553" y="127" font-weight="bold">512 × 512</text>
<text x="553" y="149">Path Tracing</text>
<text x="553" y="170">Denoising</text>
</g>
<path d="M651 73H693" stroke="var(--warning)" fill="none"/>
<text x="701" y="68" font-size="12" fill="var(--warning)" text-anchor="middle">边界</text>
<text x="701" y="83" font-size="12" fill="var(--warning)" text-anchor="middle">扩展</text>
</svg>
```

建议默认 Tile Size 为 512 × 512，根据设备自动调整。

降噪与 UV 扩边需要额外边界区域，必须保证相邻 Tile 的结果一致，防止拼接痕迹。

## 19.4 缓存设计

| 缓存 | 生命周期 |
|---|---|
| Geometry Cache | 场景期间 |
| Texture Cache | 服务期间 |
| Shader Cache | 跨场景或跨进程 |
| BVH Cache | 设备与场景相关 |
| Bake Pixel Cache | UV 和几何未变化期间 |
| Lightmap Result Cache | 项目级 |
| Progressive Sample Cache | 单次任务 |
| Render Checkpoint | 可选磁盘持久化 |

### 增量烘焙

需要特别注意，修改一个物体或灯光可能影响远处的间接光照。

不能因为只修改了一个 Mesh，就假设只需要重烘焙这一个 Mesh。

第一阶段采用保守失效策略：

- 几何未变：复用几何和 UV 数据。
- 材质未变：复用材质转换和纹理。
- 只修改灯光：复用场景几何加速结构。
- 光照结果按完整依赖关系重新求解。

后期再研究基于空间影响和路径依赖的局部增量烘焙。

---

# 第二十章 跨平台设备支持

| 后端 | 平台 | 优先级 |
|---|---|---|
| CPU / Embree | macOS、Windows、Linux | P0 |
| Metal | Apple Silicon | P0 |
| MetalRT | 支持的 Apple 硬件及系统 | P1 |
| CUDA | NVIDIA | P1 |
| OptiX | NVIDIA RTX 等支持设备 | P1 |
| HIP | AMD | P2 |
| HIP RT | 支持的 AMD 设备 | P2 |
| oneAPI | Intel | P2 |

设备选择原则：

1. 检查编译时提供的设备后端。
2. 查询设备运行时可用性。
3. 检查所需功能是否支持。
4. 评估内存。
5. 按用户偏好选择设备。
6. 设备不可用时明确提示允许的回退方式。

不应静默从 GPU 切换到 CPU 后让用户误以为性能异常。

---

# 第二十一章 许可证与分发

## 21.1 许可证

| 组件 | 许可证或处理要求 |
|---|---|
| Godot | MIT |
| Cycles 核心 | Apache-2.0 为主，逐文件审核 |
| Blender 整体 | GPL |
| Embree | Apache-2.0 |
| OpenImageDenoise | Apache-2.0 |
| OpenEXR | BSD 类许可证 |
| OpenColorIO | BSD 类许可证 |
| NVIDIA 相关 SDK | 按各自 SDK 条款审核 |

独立进程并不能自动消除许可证义务。

建议：

- 不直接复制 Blender GPL 编辑器代码。
- Cycles 核心以许可兼容的文件范围构建。
- 对第三方依赖和打包资源生成完整清单。
- 保留 LICENSE、NOTICE 和修改说明。
- 单独审核 GPU SDK、预编译 Kernel、OCIO 配置和第三方库分发权。

## 21.2 分发方式

建议 Godot Editor 提供可选的 Cycles 组件包。

- Godot.app/
  - Contents/
    - MacOS/
      - Godot
    - Resources/
      - Cycles/
        - kernels/
        - resources/
        - ocio/
    - Helpers/
      - godot-cycles-server
    - Frameworks/
      - Cycles 依赖动态库

开发阶段可以直接指向：

`Engine/build_cycles_release/bin/`

不需要每次重新打包 Godot.app。

正式 macOS 分发时，需要处理：

- 动态库路径。
- Helper 可执行文件签名。
- 嵌套组件签名。
- Hardened Runtime。
- Notarization。
- GPU Kernel 资源定位。

---

# 第二十二章 测试与验收体系

## 22.1 一致性测试

建立三组对照：

1. Blender 原生 Cycles。
2. Godot Cycles Server。
3. Godot 原生实时渲染器及 LightmapperRD。

其中 Blender Cycles 用作同一物理场景的参考，而不是默认假设 Godot 实时画面必须逐像素相同。

## 22.2 测试场景

| 场景 | 验证目标 |
|---|---|
| 单个立方体 | 几何、法线、坐标 |
| 单灰球 | 光照与材质归一化 |
| 金属粗糙度矩阵 | PBR 转换 |
| Cornell Box | 间接光、颜色溢出 |
| 小窗户室内 | 复杂 GI 收敛 |
| 玻璃场景 | 透射、折射 |
| 大量灯光 | Light Tree |
| 大量实例 | BVH 与内存 |
| Alpha 植被 | 透明阴影 |
| UV 接缝球体 | Atlas 和 Seam Fix |
| 动态角色 | Probe 插值 |
| 多层方向性贴图 | SH 编码 |
| 相机运动 | 增量同步 |
| 骨骼动画 | 顶点变形与时序 |
| 超大纹理 | 内存预算与失败恢复 |

## 22.3 初始验收指标

以下为工程目标，尚未进行性能实测。

| 指标 | 初始验收目标 |
|---|---|
| 相机静态几何投影误差 | 小于 1 像素 |
| 基础材质线性光照平均相对误差 | 高采样校准场景小于 2% |
| 场景同步 | 重复 Mesh 不重复上传 |
| 相机移动 | 不重新上传静态几何 |
| 预览交互 | 已预热简单场景在 200 ms 内产生更新 |
| 任务取消 | 简单任务在 1 秒内响应取消请求 |
| 服务崩溃 | Godot Editor 保持运行 |
| 重复烘焙 | 输入不变时无持续性资源泄漏 |
| 游戏导出 | 不依赖 Cycles 可执行程序 |
| 运行时 Lightmap | 原生 Godot Shader 正确读取 |

性能目标需要在实际 Apple Silicon 设备上建立基准后再定版。

## 22.4 性能评估方式

不能只比较同样的 SPP。

应该比较：

- 达到相同噪声水平的时间。
- 达到相同误差的时间。
- 峰值内存。
- 场景同步耗时。
- 首帧响应时间。
- BVH 构建时间。
- 降噪耗时。
- 完整烘焙耗时。
- 最终游戏运行时开销。

对比对象应包含：

- Godot LightmapperRD。
- Blender Cycles CPU。
- Blender Cycles Metal。
- 独立 Cycles Server CPU。
- 独立 Cycles Server Metal。

---

# 第二十三章 实施阶段与里程碑

我建议将项目划分为九个正式里程碑。

```mermaid
flowchart TD
    M0[M0 独立 Cycles 构建]
    M1[M1 Render Server 与 IPC]
    M2[M2 场景和 PBR 材质同步]
    M3[M3 相机路径追踪]
    M4[M4 交互式编辑器视口]
    M5[M5 Lightmap 烘焙]
    M6[M6 完整表面与相机烘焙]
    M7[M7 SH / Probe / Shadowmask]
    M8[M8 性能优化与跨平台]

    M0 --> M1
    M1 --> M2
    M2 --> M3
    M3 --> M4
    M3 --> M5
    M5 --> M6
    M5 --> M7
    M4 --> M8
    M6 --> M8
    M7 --> M8
```

## M0：独立 Cycles 构建

**目标：脱离 Blender.app 运行 Cycles。**

主要工作：

- 建立独立工程。
- 使用当前 Blender 源码构建 Cycles。
- 接入现有 macOS ARM64 依赖。
- 编译 CPU 内核。
- 编译 Metal 后端。
- 实现设备枚举。
- 使用独立程序构建基础场景。
- 输出第一张 EXR。

验收：

- 不启动 Blender。
- 不依赖 Blender Python。
- CPU 渲染成功。
- Metal 渲染成功。
- 对照原生 Blender Cycles 输出。

## M1：Render Server 与 IPC

**目标：Godot 能够控制独立渲染进程。**

主要工作：

- 服务进程启动和退出。
- 协议版本管理。
- 设备能力查询。
- 共享内存。
- 渲染任务调度。
- 进度、取消、暂停。
- 崩溃恢复。

验收：

Godot 可以发起渲染任务并收到实际 HDR 渲染结果。

## M2：场景同步

**目标：把 Godot 场景准确映射成 Cycles 场景。**

主要工作：

- Mesh 转换。
- Instance 复用。
- Camera 转换。
- Light 转换。
- PBR Material。
- Texture。
- Environment。
- 增量更新。

验收：

Godot 中创建的标准测试场景可以直接在 Cycles 中渲染。

## M3：相机路径追踪

**目标：拥有可投入使用的高质量静帧渲染能力。**

主要工作：

- Camera Integrator。
- Render Pass。
- HDR EXR。
- 降噪。
- 曝光。
- 色彩管理。
- 离线渲染窗口。

验收：

同场景、同参数下，与 Blender Cycles 参考结果达到既定误差指标。

## M4：交互式路径追踪

**目标：在 Godot Editor 内拥有类似 Blender Rendered Viewport 的模式。**

主要工作：

- DisplayDriver。
- 视口颜色回传。
- 动态分辨率。
- 相机操作。
- 材质修改。
- 灯光实时调整。
- 编辑器 Gizmo。
- 渐进式降噪。

验收：

美术无需离开 Godot 即可进行交互式路径追踪预览。

## M5：Lightmap 烘焙

**目标：Cycles 成为真正可用的 Godot Lightmap 后端。**

主要工作：

- LightmapperCycles。
- 后端选择机制。
- Atlas Packing。
- Bake Pixel。
- Direct / Indirect。
- 灯光分类。
- Seam Fix。
- Dilation。
- LightmapGIData 输出。

验收：

能够生成有效的非方向性原生 Lightmap，在 Godot 运行时正确显示。

方向光照、Shadowmask 和探针使用 M7 的原生资源通路。带纹理的 AreaLight3D 仍需选择 Native 后端。

## M6：完整表面与相机烘焙

**目标：提供传统 Godot Lightmap 之外的高质量预计算能力。**

主要工作：

- Full Diffuse。
- Full Combined。
- 固定 Camera3D 的透视与正交观察方向。
- 与离线路径追踪画面的误差对比。
- Unshaded Material 生成。
- 烘焙材质资源管理。
- 原始材质保留与恢复。

验收：

能够对静态场景进行完整颜色烘焙，并使用低成本材质在游戏中显示。

## M7：完整游戏光照支持

**目标：达到现有 LightmapGI 的功能兼容要求。**

主要工作：

- Directional Lightmap。
- SH Packing。
- Shadowmask。
- Light Probe。
- Reflection Probe 扩展。
- 动态对象验证。
- 多 Atlas 支持。
- 多平台运行时验证。

验收：

不依赖 Cycles Runtime，现有游戏场景可以正常加载和使用生成的光照数据。

### 编辑器操作与运行约束

- 在 `LightmapGI` 中选择 `Bake Backend → Cycles`，使用原有的 `Bake Lightmaps`。启用 `Directional` 时，每页输出 L0、Y、Z、X 四层，运行时使用 Godot 原生打包格式。单个网格含填边和超采样不得超过 2048 × 2048；非方向模式为 4096 × 4096。多网格可自动分页，其他页仍参与遮挡和反弹。单次场景快照上限为 256 MiB。
- `Shadowmask` 使用第一盏 Bake Mode 为 Dynamic 的 DirectionalLight3D。有多盏时只使用第一盏；没有时保留光照贴图并警告，跳过遮罩。不要将遮罩当作直接光重复叠加。
- 动态网格设为 `GI Mode → Dynamic`，在移动范围布置 `LightmapProbe` 或启用自动细分。每个点记录九个 RGB 系数，直接灯光仍由运行时计算。关闭自动细分仍有包围盒八角探针。
- 选中 `Update Mode → Once` 的 `ReflectionProbe`，在 Cycles 面板点击 `Bake Reflection`，然后保存场景。捕获范围由探针位置、偏移、朝向和 Cull Mask 决定。可用独立图层排除移动对象。分辨率沿用项目反射图集设置，未启动面板服务时用 CPU。线性 HDR Cubemap 存入 `res://cycles_bakes/`；清空 `Baked Cubemap` 恢复实时场景捕获。
- 游戏需要包含 `baked_cubemap` 属性的引擎模板。Forward+、Mobile 和 Compatibility 使用各自的原生反射图集及粗糙度过滤，Compatibility 会将反射转为有限范围的 sRGB。导出时携带场景引用的 `.lmbake`、导入贴图和 Cubemap，不分发 Cycles 服务。按目标设备验收，桌面 Mobile 渲染器不能代替 Android 或 iOS 真机。

## M8：生产化与性能优化

**目标：达到可用于实际项目生产的稳定程度。**

主要工作：

- 增量场景更新优化。
- 大场景内存管理。
- Tile Baking。
- GPU 共享资源优化。
- 持久化缓存。
- 动画渲染。
- 自动化图像回归。
- Windows NVIDIA 支持。
- 独立组件打包。
- 许可证和分发审核。

### 烘焙与预览

- 编辑器与服务需同时升级到协议 v8。一次烘焙只在首次缓存未命中时上传完整场景。后续页、遮罩与探针批次共用场景。预览采用两块轮换的半精度共享内存，仍有 GPU 回读和编辑器纹理上传。
- 默认按 512 × 512 分块烘焙；在启动编辑器前设置环境变量 `GCRS_TILE_SIZE`（1–4096）可调整。减小分块可降低临时缓冲峰值，但不会改变单页尺寸和场景上限，也不代表总内存仅需 256 MiB。
- `rendering/lightmapping/cycles/cache_size_mib` 默认 1024，设为 0 停用读写。关闭编辑器后可删除 `.godot/cycles_bakes/` 回收空间。不要删除 `res://cycles_bakes/` 中被场景引用的反射资源。缓存按场景、服务程序、设备、采样、烘焙类型及接收区域或探针位置区分。场景变化令整个旧场景失效，不假设间接光只受附近对象影响。单独更换外部内核或驱动后应手动清理缓存。

### 动画与图像回归

- 在 Cycles 面板启动服务，选择设备；在 Offline 设置分辨率、输出通道和 EXR 精度。打开 `Animation...`，选择播放器、动画和相机，指定整数 FPS、起止帧、采样及目录。第 0 帧对应 0 秒，包含结束帧，输出 `frame_000000.exr` 等。不会覆盖已有文件，取消时保留已完成帧。
- 逐帧采样单个动画剪辑，不执行脚本、音频、嵌套播放或物理模拟，不渲染嵌套视口。输出为相机图像序列，与 UV2 固定视角 Full Combined 表面烘焙不同。
- 在 `godot-cycles` 下运行 `python3 tests/image_regression.py <Godot编辑器可执行文件> <服务可执行文件> <Blender可执行文件>`。使用独立临时项目，对照 Blender 检查 CPU 和 Metal 的场景线性 EXR。角点偏移须小于 1 像素，全图与色卡区域的归一化平均绝对误差均须低于 2%。Windows 可指定 `--gpu cuda` 或 `--gpu optix`。

### 组件与发布边界

- macOS arm64：在 Godot 仓库的 `godot-cycles/` 下运行 `./build.sh` 后执行 `python3 packaging/macos.py`。本地包位于 `../../build_cycles_release/dist/`。解包后保持 `bin` 和 `lib` 的相对位置，在编辑器中选择 `bin/godot-cycles-server`，或将组件目录命名为 `Cycles` 放在编辑器可执行文件旁。
- Windows x64：在 VS 开发者 PowerShell 中准备 Blender 的 `lib/windows_x64`、Ninja、CMake、CUDA Toolkit 和 OptiX SDK，设置 `OPTIX_ROOT_DIR` 后执行 `.\build.ps1`。用 `--list-devices` 确认可用设备，再分别用 `--render CUDA cuda.exr`、`--render OPTIX optix.exr` 验收。每个后端选首个受支持的设备。Windows 编译、驱动和跨进程通信仍需真机验收。
- 本地包不等于可再分发包。`python3 packaging/macos.py --public` 在存在审核阻断项时拒绝发布。核对包内 `audit.json`、`NOTICE`、`licenses/`，确认项目授权、GPL/MPL 相关构建输入与对应源码义务、预编译依赖和模型权重许可、Metal SDK 条款，并完成 Developer ID 签名与公证。不能仅依据 Cycles 核心许可判断整个包的授权。

---

# 第二十四章 主要技术风险

| 风险 | 等级 | 解决策略 |
|---|---|---|
| Cycles 独立构建依赖复杂 | 高 | 复用现有 Blender CMake 和预编译库 |
| 自定义 Godot Shader 无法完整转换 | 高 | Material IR、预烘焙、Override |
| 两套渲染器灯光能量不一致 | 高 | 建立物理校准场景 |
| Directional Lightmap 需要修改积分器 | 高 | 扩展首段路径贡献记录 |
| 大型场景统一内存不足 | 高 | 实例化、缓存、Tile、内存预算 |
| 交互式预览回传延迟 | 高 | 共享内存、动态分辨率 |
| GPU 后端功能不一致 | 中高 | 设备能力查询及明确降级 |
| Blender 上游 API 变化 | 中高 | 固定版本、适配层隔离 |
| 场景增量同步遗漏 | 中高 | Revision、资源依赖跟踪 |
| 透明材质烘焙语义不一致 | 高 | 独立定义投影、遮挡和反弹规则 |
| 降噪造成 UV 串色 | 中高 | Chart Mask 与边界扩展 |
| 离线结果跨视角不一致 | 固有限制 | Hybrid、Probe、指定相机模式 |
| GPL 与第三方分发风险 | 高 | 独立审核依赖闭包 |

---

# 第二十五章 最终产品形态

我们的目标不是简单地给 Godot 添加一个 Cycles 调用按钮。

最终应该形成一个完整的双渲染器体系：

```mermaid
flowchart TD
    A[Godot Scene]
    A --> B[Godot Real-time Renderer]
    A --> C[Cycles Physical Renderer]

    B --> D[Forward Plus]
    B --> E[Mobile]
    B --> F[Compatibility]

    C --> G[Interactive Path Tracing]
    C --> H[Offline Rendering]
    C --> I[Lightmap Baking]
    C --> J[Full Surface Baking]
    C --> L[Probe Baking]

    I --> M[Game Ready Assets]
    J --> M
    L --> M

    M --> B
    G --> N[Editor Preview]
    H --> O[Images and Movies]
```

最终能力矩阵：

| 功能 | Godot 原生 | Cycles Render Server |
|---|---|---|
| 实时游戏渲染 | 主力 | 非首要目标 |
| 编辑器快速预览 | 支持 | 支持 |
| 编辑器物理路径追踪 | — | 支持 |
| 静态 GI 烘焙 | 支持 | 支持 |
| 完整表面烘焙 | — | 支持 |
| 固定相机完整着色烘焙 | — | 支持 |
| 高质量反射探针 | 实时方案 | 离线方案 |
| 高质量静帧 | 实时渲染 | 离线路径追踪 |
| 电影级动画 | 实时输出 | 离线输出 |
| 参考图生成 | — | 支持 |
| 游戏端额外依赖 | 无 | 默认无 |

---

## 最终技术决策建议

我建议锁定以下架构方向：

| 决策项 | 选择 |
|---|---|
| 核心渲染器 | Cycles Core |
| 集成方式 | 独立 C++ 常驻进程 |
| Godot 接入方式 | 原生 C++ Module |
| 场景协议 | 自定义版本化二进制协议 |
| 数据传输 | IPC + Shared Memory |
| 首发平台 | macOS ARM64 |
| 首发设备 | CPU + Metal |
| 材质系统 | Material IR + Cycles Shader Graph |
| Lightmap 格式 | 兼容 Godot 原生 |
| 完整表面烘焙 | 独立 Surface Bake 系统 |
| 交互预览 | Cycles DisplayDriver |
| 离线输出 | Cycles OutputDriver |
| 默认降噪 | OpenImageDenoise |
| Blender 依赖 | 开发期源码依赖，最终不要求安装 Blender |
| 游戏运行时 | 默认不携带 Cycles |

**第一步建议从 M0 开始，先将 Cycles 独立编译出来，实现一个完全脱离 Blender.app、能够使用本机 CPU 和 Metal 渲染场景的 C++ 可执行程序。**

这一步完成后，才能真正掌握 Cycles 的独立构建、设备管理、场景构建和积分输出能力，为后续所有功能建立可靠基础。
