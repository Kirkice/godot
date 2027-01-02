# Godot RenderGraph API 设计

状态：设计提案，基于 Godot 4.8。本文中的 C++ 是接口示意，不是现有 Godot API。

## 1. 目标与边界

在 `RenderingDevice` 之上增加一层声明式帧图。渲染模块声明 Pass 使用哪些资源、产生什么结果；图编译器负责决定执行哪些 Pass、何时执行、哪些临时资源可以复用。第一个使用者是标准延迟渲染管线：不透明几何先生成 G-Buffer，独立的 Deferred Lighting Pass 再计算光照。

核心使用 C++，命名空间为 `RendererRD::RG`。Rust 只用于 Gameplay，不参与图编译或 GPU 命令录制。首版不改变 Forward+、Mobile、Compatibility 的现有路径，不要求它们迁移。

| 层级 | 职责 |
| --- | --- |
| Renderer | 选择渲染路径、材质分类、G-Buffer 布局、效果组合和降级策略 |
| RenderGraph | Pass 依赖、裁剪、逻辑资源版本、生命周期、物理资源分配计划 |
| [RenderingDevice](../servers/rendering/rendering_device.cpp) | 创建 GPU 资源，记录 Draw、Dispatch、Copy 等命令 |
| [RenderingDeviceGraph](../servers/rendering/rendering_device_graph.cpp) | 追踪底层命令读写，处理命令重排、Barrier 和布局转换 |
| RenderingDeviceDriver | 实现 Vulkan、D3D12、Metal 等后端操作 |

高层图不生成原生 API Barrier，也不假设 C++ 回调结束就代表 GPU 已完成。所有物理资源访问都必须对底层命令图可见。

## 2. 从一帧看 API

每个 Viewport 每帧构建一张图。渲染功能是普通 C++ 函数，可以添加一个或多个 Pass，返回逻辑句柄或句柄集合。图只存在于本次构建与执行期间，池和历史资源跨帧存在。

```cpp
RG::RenderGraph graph(rd, resource_pool, history_registry, view);

auto target = graph.import_texture("ViewportOutput", output_rid);
auto depth = add_depth_prepass(graph, scene);
auto shadows = add_shadow_pass(graph, scene);
auto gb = add_gbuffer_pass(graph, scene, depth);
auto hzb = add_hzb_pass(graph, depth);
auto ao = add_gtao_pass(graph, hzb, gb.normal);
auto clusters = add_light_culling_pass(graph, hzb, lights);

auto color = add_deferred_lighting_pass(graph, gb, depth, shadows, clusters, ao);
color = add_forward_special_pass(graph, scene, color, depth);
color = add_transparent_pass(graph, scene, color, depth);
color = add_bloom_pass(graph, color);
color = add_tonemap_pass(graph, color);

graph.export_texture(color, target);
Error err = graph.compile();
if (err != OK) {
    return err;
}
return graph.execute();
```

这里的 `scene`、`lights` 代表本帧有效的只读视图。所有实际使用的 GPU 缓冲、纹理和附件仍须在各 Pass 中声明。示例省略了材质绑定细节。

```mermaid
flowchart LR
    D[Depth] --> G[G-Buffer]
    D --> H[HZB]
    H --> C[Light Culling]
    H --> A[GTAO]
    G --> A
    G --> L[Deferred Lighting]
    D --> L
    S[Shadows] --> L
    A --> L
    C --> L
    L --> F[特殊材质与透明物体]
    D --> F
    F --> P[Bloom 与 Tonemap]
    P --> O[Viewport Output]
```

图中没有依赖边只表示没有数据依赖，不保证 GPU 并行。首版按稳定的单队列计划录制命令。

## 3. Pass 声明模型

采用 **Builder + 强类型 PassData + 执行回调**。大型效果可以封装为类，小型效果使用 Lambda；两者生成相同的内部 Pass 记录，不维护两套调度系统。

- **Setup**：注册时同步执行。声明资源、绑定、附件和副作用，不创建物理资源，不提交 GPU 命令。每个写操作返回新版本。
- **Compile**：冻结图结构，校验声明，计算有效 Pass 和分配计划。失败时不执行任何 Pass。
- **Execute**：仅调用保留的 Pass。Context 自动解析资源并绑定声明的 Pipeline、Uniform Set 和附件。执行期间不能添加 Pass，也不能访问未声明资源。

`add_*_pass<T>()` 返回填写完成的 `T` 值。`T` 只保存轻量句柄和必要参数；内部记录由图持有。Setup 可以引用调用者局部变量，Execute 不得捕获即将失效的栈引用。较大的场景数据通过生命周期覆盖执行阶段的只读视图访问。

### 3.1 Raster Pass：生成 G-Buffer

```cpp
struct GBufferData {
    RG::TextureHandle albedo;
    RG::TextureHandle normal;
    RG::TextureHandle orm;
};

auto gb = graph.add_raster_pass<GBufferData>(
    "GBuffer",
    [&](RG::RasterPassBuilder &b, GBufferData &out) {
        b.read_depth(depth);
        b.read_draw_list(opaque_list);
        out.albedo = b.write_color(0, albedo, RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
        out.normal = b.write_color(1, normal, RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
        out.orm = b.write_color(2, orm, RG::LoadOp::CLEAR, Color(0, 0, 0, 0));
    },
    [opaque_list](RG::RasterContext &ctx, const GBufferData &) {
        ctx.draw_render_list(opaque_list);
    });
```

此例假设深度预通道已覆盖所有参与对象。若需要新增深度写入，改用可写深度附件并向后续 Pass 返回更新后的深度版本。`read_draw_list()` 接收带资源访问清单的不可变绘制列表；不能把列表内部的可写资源当作隐式只读输入。

### 3.2 Compute Pass：声明一次绑定

以读取法线和深度、输出 AO 的简化 Pass 为例。资源绑定同时定义依赖、访问方式和 Uniform Set，不在 Execute 重复绑定。

```cpp
struct AOData {
    RG::TextureHandle output;
};

auto ao = graph.add_compute_pass<AOData>(
    "AmbientOcclusion",
    [&](RG::ComputePassBuilder &b, AOData &out) {
        b.set_pipeline(ao_pipeline);
        b.sampled_texture({ 0, 0 }, depth, nearest_sampler);
        b.sampled_texture({ 0, 1 }, gb.normal, nearest_sampler);
        out.output = b.write_storage_texture({ 0, 2 }, ao_target);
    },
    [](RG::ComputeContext &ctx, const AOData &data) {
        ctx.dispatch_threads(data.output);
    });
```

`{ set, binding }` 对应 Shader 布局。绑定声明是资源访问的唯一来源，不需要再调用 `read()` 或 `write()`。Shader 布局用于校验类型、数组长度和缺失绑定，不负责猜测副作用。动态索引访问必须声明整个可能访问的范围。

`dispatch_threads()` 按输出视图的实际尺寸和 Pipeline 的工作组大小向上取整。Shader 必须检查边界；无法取得工作组大小时必须显式提供。Push Constant 等小型动态参数由 Execute 设置，不允许借此引入未声明的资源访问。

### 3.3 Pass 类型与扩展

| 类型 | 声明与执行约束 |
| --- | --- |
| Raster | 附件、深度状态、绘制列表和绑定；Context 负责开始和结束 Draw List |
| Compute | Pipeline、读写绑定和 Dispatch；不隐含异步队列 |
| Copy | 显式源、目标和区域；提供 `copy_texture()`、`resolve_texture()` 等便捷入口 |
| RayTracing | 预留加速结构、Shader Binding Table 和输出访问；依赖设备能力 |
| Native | 接入旧 RD 代码；默认不可裁剪，必须声明可见资源和副作用 |

`NativePass` 不是绕过依赖检查的通道。无法枚举访问时，必须隔离在受控边界，禁止相关资源跨边界复用，并通过 RD 支持的同步机制保证顺序；无法保证时留在图外。单纯禁止裁剪不能解决隐藏的读写冲突。

## 4. 资源 API 与所有权

`TextureHandle`、`BufferHandle` 和 `AccelerationStructureHandle` 互不隐式转换。逻辑句柄包含资源索引和版本，调试构建额外校验所属图及代次。无效句柄不能当作默认纹理；可选效果应显式选用合法的替代输入或不同 Shader 变体。

| API | 所有权与语义 |
| --- | --- |
| `create_texture(name, desc)` / `create_buffer(name, desc)` | 声明临时资源；初始版本未初始化，不分配 RID |
| `import_texture(name, rid)` / `import_buffer(name, rid)` | 借用外部资源；外部保证有效期并声明初始内容是否有效 |
| `export_texture(source, target)` | 指定图输出；目标为已导入的可写资源，写入不可裁剪 |
| `acquire_history(view_key, name, desc)` | 获取上一次有效内容和本次写入目标，所有权属于历史注册表 |

纹理描述包括尺寸、格式、维度、层数、Mip 数和采样数；Buffer 描述包括大小、用途限制和对齐。相对尺寸在编译前按当前视图解析，明确奇数尺寸的舍入规则，最小为一个像素。编译器汇总存活 Pass 的使用位，并校验设备能力及导入资源已有的 Usage Bits。

同一 RID 重复导入必须共享资源身份；纹理视图必须能追溯到父资源及其范围。导出时仅在目标格式、尺寸、用途和别名约束兼容时直接写入。否则使用合法复制；需要缩放、色彩空间变换或格式转换时由调用者明确添加转换 Pass，不隐式改变画面。

### 4.1 访问语义

| 声明 | 旧内容 | 新版本 |
| --- | --- | --- |
| `read()` / `sampled_texture()` / `read_indirect()` | 必须有效 | 无 |
| `write()` / `write_storage_texture()` | 声明范围内完全覆盖，不依赖旧内容 | 有 |
| `read_write()` | 保留旧内容并修改 | 有 |
| `write_color()` / `write_depth()` | 清除，或保证全覆盖后丢弃旧内容 | 有 |
| `read_write_color()` / `read_write_depth()` | 加载旧附件，用于混合或局部更新 | 有 |
| `read_depth()` | 只读深度测试 | 无 |

`CLEAR` 需要明确清除值。`DONT_CARE` 只适用于后续不会读取未覆盖区域的情况。Store 操作由下游读取、外部输出与底层能力共同决定。`read_write()` 不能使 API 禁止的同一子资源采样与附件反馈自动合法；需要时使用两张纹理。

### 4.2 版本和子资源

每次写入产生新逻辑版本。完整覆盖不建立旧内容的数据依赖；保留式修改必须读取旧版本。不同版本可以复用物理资源，但必须保证旧值的所有消费者仍能读到正确内容。

例如，光照生成 `Color v1`，SSR 合成生成 `v2`，透明混合生成 `v3`。如果调试预览仍需 `v1`，可提前执行预览，或保留独立物理副本。禁止在仍有旧版本读者时直接覆盖。对不能换 RID 的导入资源，若排序和显式复制都无法满足要求，编译报错。

- Texture 访问范围包含 aspect、Mip 区间和 Layer 区间；Buffer 使用字节区间。
- `mip(i)`、`layer(i)`、`face(i)` 创建逻辑视图，不创建独立资源身份。
- 写入一个子范围后返回更新后的父资源版本，未写范围继承旧版本的生产者。读取整张纹理需要覆盖所有被读取范围的有效生产者。
- HZB 可逐级读取 `mip(i - 1)` 并写入 `mip(i)`；只有范围相交且存在写入时，才需要处理访问冲突。无法证明不相交时保守处理。

## 5. 图编译与执行

| 阶段 | 输出与约束 |
| --- | --- |
| 校验 | 检查句柄、初始化状态、范围、绑定布局、附件尺寸和采样数；错误包含 Pass、资源及版本 |
| 建立数据依赖 | 按版本与范围连接生产者和消费者；副作用按显式顺序约束连接 |
| 反向裁剪 | 从导出结果、可观察的外部写入、历史提交及显式副作用反向遍历 |
| 稳定调度 | 仅对存活 Pass 加入必要的物理读写约束；拓扑排序，同级按声明顺序，出现环时报告依赖链 |
| 生命周期分析 | 按执行计划计算首次与最后一次使用；确定物理映射和必要的复用顺序 |
| 生成执行计划 | 解析附件、绑定、资源池请求及调试标签；若新增复制或顺序约束，重新验证计划 |
| 执行 | 解析 RID，调用受限 Context，将命令提交给 RD 记录；失败时不发布新的历史版本 |

数据依赖决定结果是否需要，物理冲突决定能否原地写入。不能因为两个版本可能共用一张纹理，就把一次已被完全覆盖的无用写入保留下来。

首版不缓存整张编译计划。使用帧分配器、连续数组和整数索引保存 Pass 与依赖，避免每个节点单独分配。后续依据实际 CPU 耗时决定是否缓存；缓存键须包含拓扑、资源描述、视图配置及影响绑定的 Pipeline 布局，不能缓存上一帧的捕获对象。

## 6. 物理资源与多视口

- **帧内复用**：只复用描述及用途兼容、生命周期不相交的物理 RID。新逻辑资源不能继承旧内容。复用后的访问仍通过同一底层资源身份记录，防止命令重排破坏顺序。
- **跨帧池化**：池共享物理资源，但只有在 RD 的在途帧和同步规则允许时才能再次分配，不能以 CPU 回调返回作为 GPU 完成信号。
- **显存别名**：不同 RID 绑定同一段显存不属于首版。需要驱动层支持、别名同步与专门的合法性检查。
- **多视口**：SubViewport 先完成图录制，父视口导入其输出。跨图依赖由上层视口调度保证，不允许通过图内排序推断跨图顺序。循环引用必须显式读取上一帧结果。
- **历史资源**：按 Viewport、视图或眼睛、效果实例及用途区分。首帧、相机切换、尺寸或格式变化时使历史失效；无历史时走明确的初始化路径。只有写入 Pass 存活且帧提交成功才轮换。视口销毁后按 GPU 安全时机回收。

复用现有 [FramebufferCacheRD](../servers/rendering/renderer_rd/framebuffer_cache_rd.h) 和 [UniformSetCacheRD](../servers/rendering/renderer_rd/uniform_set_cache_rd.h)。[RenderSceneBuffersRD](../servers/rendering/renderer_rd/storage_rd/render_scene_buffers_rd.cpp) 持有的现有纹理通过导入接入，不由图重复释放。

## 7. 模块通信与调试

核心管线显式传递 `GBufferData` 等结果。可选的类型化 Blackboard 用于扩展发现当前视图提供的资源，不负责建立依赖。读取 Blackboard 中的句柄后仍须通过 Builder 声明访问。对外只预留稳定的插入点和资源语义，不公开内部编译器或资源池布局。

调试构建应能导出 Pass 名称、类型、依赖边、裁剪原因、资源版本、首次和最后使用位置、物理分配及 GPU 时间戳。资源预览是真实的读取操作，应在编译前注册；若预览延长资源生命周期，调试器应明确标记，避免把调试帧的显存占用当作正常开销。

## 8. Deferred Renderer 实现方案

目标是标准的 **G-Buffer → Deferred Shading** 管线。Base Pass 求值材质，但不遍历光源；Deferred Lighting 从屏幕空间恢复表面，计算直接光照。透明物体和不能编码进 G-Buffer 的材质仍使用前向着色。第 2 节展示最小调用关系，本节定义实际数据布局、调度和兼容性。

### 8.1 与 Godot 4.8 的集成边界

将 Deferred 实现为独立的高端渲染路径，拥有自己的 Pass 调度和 Shader 变体。项目可显式选择，默认保留 Forward+。将场景准备、绘制列表和光源数据等共用部分提取为共享模块，不复制整个 `_render_scene()`，也不在每个 Forward+ Pass 内追加模式分支。

| 现有入口 | 复用方式 |
| --- | --- |
| [RenderForwardClustered](../servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp) | 对照视图准备、可见实例、阴影、反射探针、运动矢量和透明排序；保留原路径作为对照 |
| [Scene Shader](../servers/rendering/renderer_rd/shaders/forward_clustered/scene_forward_clustered.glsl) | 复用顶点变形、材质求值、Alpha 裁剪；将材质结果交给独立的 G-Buffer 编码器 |
| [ClusterBuilderRD](../servers/rendering/renderer_rd/cluster_builder_rd.h) | 复用分簇结果及其索引约定；把构建输入和输出显式登记为图资源 |
| [LightStorage](../servers/rendering/renderer_rd/storage_rd/light_storage.h) | 导入光源数据、阴影图集及相关采样资源，避免额外维护一套灯光数据 |
| [光照函数](../servers/rendering/renderer_rd/shaders/scene_forward_lights_inc.glsl) | 提取不依赖片元阶段内建变量的 BRDF、衰减和阴影求值函数，供两条路径共享 |

[上游原型 #106230](https://github.com/godotengine/godot/pull/106230) 和 [社区移植 ec5d6f9](https://github.com/solrmax/godot-rtx/commit/ec5d6f9a7e5bfc5177b046ac425a279234c06595) 仅作参考。不要照搬全分辨率位置附件，也不要把仅有平行光的实现当成完整的分簇延迟光照。

### 8.2 按视图与材质选择路径

先为每个视图生成不可变的 `DeferredViewPlan`，再据此创建附件和 Shader 变体。不要在绘制过程中发现格式不支持后再切换路径。

1. **检查视图能力**：检查实际颜色附件数量、格式组合、采样和 Storage 支持。首版遇到 3D MSAA、未适配的多视图或反射探针捕获时，整个视图使用 Forward+，记录原因，不修改项目设置。
2. **分类不透明材质**：标准 PBR 和可重复裁剪的 Alpha Scissor 进入 G-Buffer。自定义 `fragment()` 只要输出可编码就能参与；自定义 `light()`、依赖屏幕颜色或未支持的材质模型走专用前向列表。
3. **保留深度语义**：遮挡其他物体的前向不透明几何也要参加深度预通道。其像素没有有效 G-Buffer 标记，延迟光照跳过，之后前向着色按相同深度测试补齐。依赖屏幕快照的材质按原有快照时机单独处理。
4. **透明物体**：沿用排序与混合规则，读取不透明深度，在最新 HDR 颜色版本上混合。不得重复遍历已经参加 Deferred 的不透明绘制项。

深度预通道与 Base Pass 必须共享蒙皮、顶点位移、抖动、裁剪和深度偏移规则。不能保证一致的材质不能直接使用只读深度相等测试。

### 8.3 G-Buffer 契约

以下为首版建议布局，不是 Godot 现有附件格式。所有 Shader 通过同一组 `encode_surface()` / `decode_surface()` 访问，禁止各个效果独立解释通道。第 3 节的 `GBufferData` 是最小示例，实际返回值还包括实例索引、初始 HDR 颜色及可选附件。

| 附件 | 建议格式 | 内容与约束 |
| --- | --- | --- |
| G0 · AlbedoAO | RGBA8_SRGB | RGB 为线性 Base Color 经附件编码后的值，A 为线性材质 AO；采样时仅 RGB 解码 |
| G1 · Normal | RG16_SNORM | 视图空间着色法线，八面体编码；读取后解码并归一化 |
| G2 · Surface | RGBA8_UNORM | Roughness、Metallic、Specular；A 按 `round(a * 255)` 还原，低 2 位为 Shading Model ID，高 6 位为实例索引低位 |
| G3 · Instance（按需） | R8_UINT、R16_UINT 或 R32_UINT | 实例索引高位；索引小于 64 时省略。按整个绘制区间选取设备支持的最窄格式，用于恢复 Light Mask、接收阴影标志及实例参数 |
| SceneColor | RGBA16F | 初始值为自发光和只能在几何阶段求值的烘焙贡献；后续累加光照 |
| Depth | D32F 或现有可采样深度格式 | 复用视图深度，按当前投影重建位置 |
| Velocity（按需） | RG16F | 使用现有运动矢量方向、单位及抖动约定 |
| Custom（按需） | RGBA8_UNORM | 由扩展 Shading Model 解释，例如 Clear Coat 权重和粗糙度 |

G0–G2 共 12 B/像素，加上 SceneColor 和 D32F 深度，基础布局为 24 B/像素。若索引从零开始，最多 64 个元素时不需要 G3；最多 16,384 个时用 R8，最多 4,194,304 个时用 R16，更大时用 R32。设备不支持窄格式时使用更宽的格式。以上不含可选镜面、速度、阴影、后处理和历史资源。

`ShadingModelID = 0` 专用于未写入的像素，清屏时置零；`1` 为 Unlit，`2` 为 Default Lit，`3` 为 Lambert。Unlit 将最终无光照颜色写入初始 SceneColor，不再计算直接或间接光。不要用 Albedo 的 Alpha 判断有效性，AO 为零的表面仍然有效。材质模型与实例索引必须按像素精确读取，不能双线性过滤。

不保存 Position。使用像素中心、当前视图的内部尺寸及与本次光栅化匹配的逆投影矩阵重建视图空间位置。沿用 RD 的反向 Z、NDC 范围和 Y 轴约定；不要重复反转深度或去除抖动。正交相机的观察方向单独处理。

### 8.4 Pass 输入、输出和执行时机

| 阶段 | 读取 | 写入与执行要求 |
| --- | --- | --- |
| Shadow | 可见投影物、灯光 | 阴影图集；只更新脏区域，保留其他区域 |
| Depth Prepass | 遮挡几何、裁剪参数 | Depth；首版启用，确保前向特殊物体正确遮挡 |
| Base / G-Buffer | Depth、材质、实例表 | G0–G3、SceneColor 初始版本、可选 Velocity 和 Custom |
| Decals | 深度、原材质属性、贴花列表 | 更新需要修改的表面属性；每张贴花只能在材质阶段或独立 Pass 应用一次 |
| HZB / AO | Depth、最终法线 | 深度金字塔和屏幕空间 AO；无消费者时裁剪 |
| Cluster Build | 视图、灯光、分簇参数 | 灯光索引与分簇元数据；仅在采用深度裁剪的实现中读取 HZB |
| Deferred Lighting | G-Buffer、Depth、实例表、灯光、分簇、阴影 | 直接光照；若 SSS 或合成器要求独立镜面分量，则显式输出 |
| Indirect / Composite | 动态 GI、环境、AO、直接光、初始颜色 | 合成 HDR 颜色，静态光照、自发光只计一次 |
| Forward Opaque / Sky | 深度、灯光、HDR 颜色 | 补齐特殊不透明材质和背景；天空只覆盖背景 |
| SSR / SSS | 对应颜色快照、深度、法线、粗糙度及所需分量 | 生成新的 HDR 版本；SSS 只过滤适用像素的漫反射，镜面分量单独合回 |
| Transparency / Post | 不透明颜色快照、深度、速度、历史 | 透明混合、时域处理、Bloom、色调映射和视口输出 |

表中是资源契约，不要求每行都独占一次 GPU 调度。若没有消费者需要分离的光照结果，允许将直接光、间接光与合成融合为一次 Compute Dispatch。第 2 节的 `add_deferred_lighting_pass()` 封装这组操作；它并不要求现有分簇代码必须读取 HZB。

在编辑器底部的 **Render Graph** 面板中，`Depth Prepass` 写入视口深度，按需同时输出 `NormalRoughness` 和 `VoxelGI`。环境启用 SSAO 或 SSIL 时，`Depth Downsample` 生成共享的分层线性深度。SSIL 和 SSR 使用 `PreviousColor`，即上帧保存的场景颜色。半分辨率 SSR 输出全尺寸反射结果；全分辨率 SSR 还输出 `SSRMipLevel`，供 `Deferred G-Buffer` 采样反射金字塔。点击效果输出旁的眼睛可以预览纹理。

`Shadow Map` 显示本帧实际提交的方向光与局部光图集绘制，`Omni Cube Shadows` 包含立方体绘制和双抛物面转换。复用已缓存的阴影时，可能只有图集读取，没有绘制节点。方向光图集可预览；局部光图集包含未更新区域，不提供整图预览。

`Cluster Build` 包含簇缓冲清零、光栅化与计算打包。没有分簇元素时只执行 `Cluster Clear`。`Clusters` 缓冲既供材质阶段查询贴花与反射探针，也供需要局部光源的光照阶段读取。

启用 SDFGI 时，`SDFGI Update Probes` 更新各级联当前历史层和累积值，`SDFGI Store Probes` 将累积值编码到探针图集。`SDFGI`、`VoxelGI` 或 `SDFGI + VoxelGI` 展示本视口实际使用的一次间接光计算。`GIAmbient` 和 `GIReflection` 可以预览，由需要间接光的 `Deferred G-Buffer` 材质采样，不另设合成 Pass。体素烘焙、距离场构建和级联光照注入不在这些节点内。

`Forward Opaque` 在直接光照之后补绘需要前向着色的不透明材质，包括次表面散射材质。启用散射时，`SSS Horizontal` 和 `SSS Vertical` 通过可预览的临时纹理 `SSSIntermediate` 传递漫反射结果，`Merge Specular` 随后加回独立镜面光。宽或高不足 8 像素时跳过散射，仍合成镜面光。

透明材质按需触发 `Copy Screen Texture`、`Copy Depth Texture`。`Transparent` 使用原有的排序和混合模式，加载场景颜色与深度，不覆盖运动矢量。空透明列表没有绘制节点。`ScreenCopy` 是透明绘制前的快照；`SceneColor` 预览取最后一个场景颜色执行段的结果，尚未经过色调映射。

TAA 首帧、更换相机或帧不连续时，`TAA Seed History` 只初始化颜色和双通道速度历史。连续帧的 `TAA Resolve` 读取深度、场景颜色、当前和上一帧速度及颜色历史，生成临时 `TAAResolved`。`TAA Store History` 同时更新场景颜色和两份历史。历史预览显示写回后的内容。

原生分辨率启用 NVIDIA DLAA 时，`NVIDIA DLAA` 和 `DLAA Resolve` 替代 TAA。启用 DLSS 神经渲染后，色调映射后的 SDR 颜色还会经过实际的神经渲染轮次，按需缩放输入、合成和写回。仅查看原图时仍评估神经历史，不写回显示颜色。`SceneColor` 仍是色调映射前的 HDR 颜色。FSR2 是独立的时域放大路径，`UpscaledColor` 为目标分辨率输出。驱动和 FSR2 内部历史不计入图内临时资源。

`Depth of Field` 更新当前 HDR 颜色，`Auto Exposure` 生成新的 1×1 曝光纹理，`Glow / Bloom` 写入实际使用的模糊层级。`Tonemap` 消费当前颜色、曝光和辉光。FXAA 在 Tonemap 内执行；SMAA、空间放大和需要单独执行的视口缩放各自显示为节点。`DisplayColor` 是 3D 视口输出（启用神经渲染时包含最终写回），不含随后绘制的界面。2D MSAA 目标显示为 `DisplayColorMSAA`，不直接读取多重采样纹理。

### 8.5 全帧编译与查看器范围

局部图先校验绑定、裁剪无用节点、分配资源并录制命令。设备提交前，帧编译器汇集当前提交周期中所有视口的存活 Pass，按物理资源、纹理子范围和缓冲区字节范围连接读写依赖，保留外部录制器的顺序边界。编译结果和原生设备命令进入同一次拓扑排序。同步读回等强制提交会结束当前编译周期。启用 `render_graph_debug` 可查看 `RenderGraph frame` 汇总、命令区间和跨段依赖。

查看器按视口展示编译器生成的依赖，不将原生设备命令重复显示为效果节点。每个效果节点显示内部多次调度的整体 GPU 时间。内部工作纹理、驱动管理的历史和图外录制的合成器等工作不计入临时资源估算；节点耗时之和不代表整帧耗时。临时资源仍在局部录制前分配，不支持跨段物理堆别名。

### 8.6 Deferred Lighting 内核

按内部渲染分辨率调度，每个有效线程处理一个像素。工作组大小由 Pipeline 提供，非整除尺寸必须做边界检查。执行顺序如下：

1. 精确读取 G2，跳过背景、前向占位和 Unlit。跳过线程只适用于保留原值的输出；新建光照目标必须清零或显式写零。
2. 解码表面，重建视图空间位置，读取 G3 对应的实例记录。按材质模型选择 BRDF，未知 ID 在调试视图中标记，不默认为标准 PBR。
3. 单独遍历平行光。根据屏幕坐标和视图深度定位分簇，按现有位掩码和索引约定遍历点光、聚光和区域光。不能将整场灯光列表放进逐像素循环。
4. 对每盏灯检查实例 Layer Mask、接收阴影标志、距离与角度衰减，应用阴影、投影纹理和相应的 BRDF。Compute 阶段无法依赖片元隐式导数，相关采样必须显式选择 LOD 或提供梯度。
5. 累加漫反射与镜面反射。动态 GI 和环境光按现有能量与 AO 规则合成，不能把 AO 无差别乘到自发光和所有直接光上。
6. 只有同像素独占读写、格式支持且没有旧版本消费者时才允许原地更新 SceneColor。SSR 等邻域采样读旧版本、写新版本，避免跨线程读写竞争。

当某类灯光、阴影或材质功能尚无等价实现时，应在构图前回退受影响的材质或视图，不允许静默丢灯、忽略实例遮罩或关闭阴影。

### 8.7 现有效果与调试

- **SSR**：适配现有法线和粗糙度输入。若旧效果要求打包纹理，声明转换 Pass 或增加直接读取 G1/G2 的变体。保留本分支自适应 SSR、着色率调试视图及其历史资源，不能将当前帧颜色误当成上一帧输入。
- **SSS 与 CompositorEffect**：消费者请求独立镜面分量时，生产端必须实际写入该附件。若没有兼容输出，构图时选择 Forward+，不能只清除 Pipeline 标志。
- **运动矢量**：相机、刚体和骨骼动画使用一致的前帧变换。前向特殊物体也要提供正确速度，避免 TAA 在遮挡边界拖影。
- **调试视图**：提供 Base Color、解码法线、ORM、模型 ID、实例索引、重建深度、每像素灯数、直接光、间接光和前向回退原因。比较画面时锁定相机、曝光、抖动序列和阴影更新策略。

### 8.8 Deferred 验收场景

| 场景 | 验收条件 |
| --- | --- |
| 无灯、纯自发光、黑色材质、AO 为零 | 背景不误受光；Unlit 和自发光不重复累加，黑色表面不被当作背景 |
| 单独与混合的平行光、点光、聚光、区域光 | 与 Forward+ 对照灯光范围、遮罩、阴影和衰减；跨分簇边界无跳变 |
| Alpha Scissor 植被、自定义 `light()`、透明玻璃相互遮挡 | 没有深度空洞、重复着色或透明顺序变化 |
| 透视与正交相机、奇数尺寸、动态分辨率 | 位置重建与几何一致，无边缘越界、黑边或错位 |
| MSAA、反射探针、多个 SubViewport | 只对不兼容视图回退，不污染主视图的资源或历史 |
| SSR、SSS、TAA、独立镜面合成器分别开关 | 输入均有有效生产者，关闭效果后可裁剪无用附件，保留现有 SSR 调试能力 |
| 低面数少灯与高密度多灯场景 | 在相同分辨率和画质下分别记录 Base Pass、Lighting、整帧 GPU 时间与峰值显存，不预设 Deferred 一定更快 |

## 9. 实施顺序与验收

1. **图核心**：强类型句柄、版本和范围、声明校验、反向裁剪、稳定拓扑排序。用无 GPU 的小图验证覆盖写、旧版本分支、无效读及循环诊断。
2. **RD 执行层**：接入 Raster、Compute、Copy 和资源池。验证绑定只声明一次、奇数分辨率 Dispatch、只读深度、透明混合、逐级 HZB 和不兼容附件报错。
3. **Deferred 首个使用者**：以独立 G-Buffer 和 Deferred Lighting 为主路径，保留透明与特殊材质前向绘制。验证关闭可选效果后无用 Pass 和资源消失，现有 Forward+ 输出不变。
4. **跨帧与调试**：验证窗口缩放、相机切换、多个 Viewport、历史提交失败、资源预览与多帧在途。对比启用和禁用资源复用时的画面与显存峰值。

异步计算、多线程录制、原生显存别名、完整图可视化编辑器及公开 GDExtension API 分别评估。尤其是多队列执行，必须把线性的最后使用位置升级为可证明的跨队列完成关系后，才能继续安全复用资源。
