# 渲染管线：组合层、执行层与特性策略

本文说明 RestArtEngine 现在**如何描述、校验并执行一帧场景渲染**，以及为什么要把「声明」「执行」「特性可用性」拆成三层。它同时是这套结构的阅读指南：读完你应该能看懂一张帧截图背后经过哪些 Pass、每个 Pass 依赖什么资源、某个特性为什么亮着或为什么被禁用，以及新增一个 Pass／特性时该改哪里。

![Diagnostics 的 Render pipeline 表](images/diagnostics-pipeline.png)

*`Diagnostics` 的 `Render pipeline` 表列出本帧逻辑阶段和读写资源。`Live render graph` 可以继续追踪版本及依赖。跳过的阶段和捕获事务与计时行的关系见第 6 节。*

相关源码：

| 位置 | 职责 |
| --- | --- |
| [`include/RestArtEngine/Renderer/RenderPipeline.h`](../include/RestArtEngine/Renderer/RenderPipeline.h) | 管线组织维度、资源位、Pass 声明、构建与校验接口 |
| [`src/Renderer/Pipelines/ScenePipeline.cpp`](../src/Renderer/Pipelines/ScenePipeline.cpp) | 组合场景声明、编译依赖图、调度与校验 |
| [`include/RestArtEngine/Renderer/RenderFeatures.h`](../include/RestArtEngine/Renderer/RenderFeatures.h) | 特性的三层状态模型与矩阵 |
| [`src/Renderer/RenderFeatures.cpp`](../src/Renderer/RenderFeatures.cpp) | 每条特性的判定规则与阻塞原因 |
| [`src/Renderer/Passes/ShadowPass.h`](../src/Renderer/Passes/ShadowPass.h) | 第一个被抽出的 Pass：阴影深度图 |
| [`src/Renderer/SceneRenderer.cpp`](../src/Renderer/SceneRenderer.cpp) | 执行编译后的图，处理帧内降级并发布实际读写关系 |
| [`tests/RenderPipelineTests.cpp`](../tests/RenderPipelineTests.cpp) | 组合顺序、资源边与特性判定的 CPU 回归 |

---

## 1. 为什么需要这一层

改造前，一帧的流程是一段约 450 行的顺序代码：阴影、硬件光追、G-buffer、光照、后处理、描边、捕获全部写在同一个函数里，互相靠局部变量和 `if` 串联。这带来三个具体问题：

1. **依赖不可见**：某个 Pass 读了哪张纹理、谁先写它，只能靠读代码推断。把 `DeferredLighting` 挪到 `GBuffer` 前面，编译器不会报错，画面会以难排查的方式坏掉。
2. **文档会漂移**：文档里写的 Pass 顺序和实际代码是两份独立维护的真相。
3. **扩展靠加分支**：新增一个后处理就是再加一个 `if`，新增一个特性就是再加几个布尔量。

`buildScenePipeline()` 将路径与特性组合成一组有序声明。`compileRenderGraph()` 根据声明计算资源版本与依赖，再生成可执行顺序。Profiler、Frame Inspector 和离线包都从实际执行结果读取图信息。

---

## 2. 先把四个维度分开

引擎里有四个经常被混为一谈的维度。它们各自独立，只在明确的兼容性约束下组合：

| 维度 | 取值 | 回答的问题 | 代码位置 |
| --- | --- | --- | --- |
| 渲染体系 | PBR / NPR（NPR 尚未实现） | 用什么着色模型家族 | 目标见 [RenderingDevelopment.md](RenderingDevelopment.md#pbr-与-npr-双体系目标) |
| 管线组织 | `RenderPath::Forward` / `Deferred` | 一帧拆成哪些阶段、在哪阶段着色 | `RenderPipeline.h` |
| 图形后端 | DX11 / DX12 / Vulkan / OpenGL | 用哪个 API 提交 | `BackendSelection.h`、`Rhi.h`（DX11 与实验性原生 DX12 已接入；其余未实现，[能力范围](RenderBackends.md)） |
| 可选特性 | 阴影方案、解析光追、DXR、GI、DOF、描边 | 这一帧启用了哪些能力 | `RenderFeatures.h` |

**不要**把「Deferred」等同于「PBR」，也不要把「阴影方案」当成后端能力。管线组织只决定阶段形状；特性只决定在形状里插入什么。PBR/NPR 将来是在「着色函数与材质契约」这一层分化，Forward 和 Deferred 都可以服务任一体系。

---

## 3. 资源模型：什么算一条依赖边

`PipelineResource` 只列举**会在 Pass 之间传递的 GPU 图像/缓冲**：

| 资源 | 含义 | 生产者 |
| --- | --- | --- |
| `SceneColor` | 最终场景颜色（编辑器场景纹理或交换链） | 光照 / 背景 / 硬件回读 / DOF / 描边 |
| `SceneDepth` | 主视图深度 | G-buffer，或 Forward 背景清屏后由几何阶段继续写入 |
| `ShadowMap` | 4096² 方向光深度数组（1–2 层） | 阴影 Pass |
| `GBufferAlbedo` / `GBufferNormal` / `GBufferPosition` | 三张 RGBA16F G-buffer | G-buffer Pass |
| `RayTriangleScene` | 软件三角光追的世界空间三角形 + UV 缓冲 | **帧开始前**由渲染器准备，属于外部输入 |
| `IndirectLighting` | 实时 GI 解析后的间接光 HDR 图，供光栅直接叠加 | 硬件传输 Pass |
| `HardwareImage` | DXR 整幅预览/参考图 | 硬件传输 Pass |
| `SelectionMask` | 编辑器描边遮罩（可见 / 遮挡双通道） | 描边遮罩 Pass |
| `DepthOfFieldSource` | 景深读取的独立源色副本 | `Depth of field source copy` |
| `FrameCapture` | 帧检查器快照 | 捕获 Pass |
| `ScreenSpaceHistory` | 未乘显示增益的漫反射历史与重投影深度 | SSGI composite，跨帧双缓冲 |
| `ScreenSpaceDirectCurrent`、`ProbeLinearRadiance` | 当前帧线性光栅基底与可反弹的直接漫反射 | GI linear lighting 的两张 HDR 输出 |
| `MotionVectors` | 接收面的上帧世界坐标 | GBuffer |
| `ScreenSpaceRawIndirect`、`ScreenSpaceFilteredIndirect` | 半分辨率漫反射及其可选滤波结果 | SSGI trace、SSGI diffuse filter |
| `AntiAliasingSource` | 抗锯齿前的场景色 | 光照或后处理 |
| `PreviousAntiAliasingHistory`、`AntiAliasingHistory` | 上一帧历史和本帧输出 | 导入、TAA resolve |
| `WorldProbeScene`、`WorldProbeRadiance` | 世界体素数据和表面辐射 | 帧准备、缓存导入或 World probe surface lighting |
| `ProbeHistory`、`CachedWorldProbeAtlas` | 原始 SH 跨帧历史和已收敛世界探针缓存 | 导入，原始 SH 由 Project probe rays into SH 更新 |
| `ScreenSpaceRawSpecular` | HDR 反射辐射与命中权重，SSR 为半分辨率、DXR 为全分辨率 | Screen-space reflections 或 DXR handoff / raster queue |
| `ProbeRayRadiance` | 软件探针的每探针／每射线辐射度 | Screen-space / World-space probe rays |
| `ProbeAtlas`、`ProbeDepthMoments` | 滤波后 SH 和 DXR 六方向距离矩 | 软件空间滤波或 DXR 交接，距离矩只由 DXR 写入 |

几个刻意的取舍：

- **常量缓冲和采样器不算边**。`b0`–`b10` 在帧准备及逐对象绘制时更新，不列入这张粗粒度图像依赖表；实际 RHI 命令仍记录上传与绑定，不代表它们没有生命周期或同步要求；把它们画进图里只会让图变成绑定清单。
- **`RayTriangleScene` 是外部输入**。它在 Pass 列表开始前由 `prepareRayTriangles()` 准备好，校验器把它当作帧输入（`pipelineFrameInputs`），而不是要求某个 Pass 生产它。
- **场景几何本身不是资源**。所有绘制类 Pass 都隐含读取世界与资产；把它抽象成资源没有信息量。
- **一个资源可经历多次写入**。读取指向最近一次写入的版本，若没有更早的写入则必须来自 `pipelineFrameInputs`。导入的历史在重置帧标为无效，以免将刚分配的内容当作上一帧结果。

---

## 4. 一帧的 Pass 声明

`buildScenePipeline(PipelineBuildInputs)` 根据本帧已知条件生成列表。设备能力、材质兼容性和用户设置在组合前解析。硬件传输是否成功、某个资源是否可用，可能要等到执行后才能确认。

### 4.1 Deferred

| # | Pass | 存在条件 | 读 | 写 |
| --- | --- | --- | --- | --- |
| 1 | `Shadow map` | 光栅阴影方案且方向光需要阴影 | — | `ShadowMap` |
| 2 | DXR 传输 | 本帧尝试 DXR | — | 按用途输出完整图、间接光、反射、探针 SH 与距离矩，DDGI 可同时输出反射和探针数据 |
| 3 | GBuffer | 总是 | 场景几何 | 三张 G-buffer、运动信息与深度 |
| 4 | Deferred lighting / debug 或 GI linear lighting | 按实际算法二选一 | G-buffer、有效阴影与几何输入 | 普通场景色，或 GI 使用的 HDR 光栅基底与反弹源 |
| 5 | 可选世界表面光照 → 探针射线 → SH 投影 → 空间滤波 | 软件 DDGI 或 SSGI 探针回退 | 屏幕数据或世界体素、有效历史 | 表面辐射、射线辐射、原始 SH 历史与滤波后图集 |
| 6 | SSGI trace 或 Hybrid GI trace → 可选漫反射滤波 | SSGI 或 Hybrid GI | 反弹源、几何、运动信息、有效历史，SSGI 可选回退探针，Hybrid 漫反射读取 t22 世界表面与 t23 表面辐射 | 半分辨率漫反射和可选滤波结果 |
| 7 | Screen-space reflections | 光栅 GI 启用软件反射 | G-buffer、HDR 光栅基底及适用的回退探针，金属反射按场景读取阴影图或世界体素 | 半分辨率镜面辐射与命中权重 |
| 8 | SSGI composite 或 DDGI composite | 对应算法实际启用 | 光栅基底、几何与实际启用的漫反射、镜面输出，抛光金属在此按全分辨率求软件反射 | 合成场景色；SSGI 同步写下一帧漫反射历史 |
| 9 | Hardware image resolve | 硬件完整图像路径 | HardwareImage | SceneColor |
| 10 | 后处理、选中轮廓、探针可视化与帧捕获 | 各自满足条件 | 场景色和对应资源 | 最终视口及可选捕获 |

DDGI 的光栅合成由 `probeGridGi` 选择，`updateProbeGrid` 控制漫反射探针。DDGI 仅启用镜面时保留合成 Pass，跳过探针追踪及图集读取。两者均走 DXR 时，传输 Pass 提交独立的探针与镜面 dispatch，共用场景加速结构，并向延迟合成发布各自的结果。反射后端和采样限制见[全局光照](GlobalIllumination.md#实时镜面反射)。

### 4.2 Forward

| # | Pass | 存在条件 | 读 | 写 |
| --- | --- | --- | --- | --- |
| 1 | `Shadow map` | 同上 | — | `ShadowMap` |
| 2 | DXR 传输 | 本帧尝试 DXR | — | 完整图像 `HardwareImage` 或实时间接光 `IndirectLighting` |
| 3 | `Forward background` | 总是 | — | `SceneColor`、`SceneDepth` |
| 4 | `Forward geometry / debug` | 总是 | 已清屏的颜色与深度、可选阴影/三角形/间接光 | `SceneColor`、`SceneDepth` |
| 5 | `Hardware image resolve` | 有效的硬件整图 | `HardwareImage` | `SceneColor` |
| 6–9 | 后处理与描边、捕获 | 同上 | 同上 | 同上 |

两个容易问的问题：

- **为什么 Forward 几何 Pass 要读 `SceneColor`？** 因为它是在背景已经画好的颜色上合成几何；如果背景 Pass 不在它前面，校验器会拒绝这份声明。它没有采样颜色纹理，但语义上确实是「读—改—写」。
- **为什么 G-buffer Pass 不读 `RayTriangleScene`？** G-buffer 在 `EvaluateMaterial` 求出表面参数。需要软件射线的光照阶段才由 `DirectSurfaceLight` 查询阴影、`ApplyRasterReflection` 查询反射，因此由该阶段声明三角形缓冲。

### 4.3 可选能力如何改变列表

抗锯齿开启时，上表中描边之前的颜色输出改为 `AntiAliasingSource`。
景深之后加入 `FXAA resolve`，读取独立源色与深度并写最终 `SceneColor`；
TAA 则使用 `TAA resolve` 写 `AntiAliasingHistory`，随后 `TAA present` 写 `SceneColor`。
`PreviousAntiAliasingHistory` 是跨帧输入，不能与本帧历史写目标相同。
实际请求／生效与历史限制见 [抗锯齿](AntiAliasing.md)；上表未展开这些可选 Pass。

| 设置 | 列表变化 |
| --- | --- |
| `ShadowMethod::AnalyticRay` / `Disabled` | 不生成 `Shadow map`；光照不再声明 `ShadowMap` |
| 解析反射（`rayTracing`）或解析阴影 | 光照 Pass 增加 `RayTriangleScene` 读 |
| DXR 可用且请求开启 | 根据工作类型选择 `DXR hardware scene`、`DXR realtime GI transport / resolve` 或 `DXR handoff / raster queue`。探针与反射交给光栅合成 |
| 实时路径追踪 GI | 传输输出 `IndirectLighting`，光照通过 t9 读取。整图 `Hardware image resolve` 标为跳过 |
| 透视镜头景深有效且 `debugView <= 1` | `Depth of field source copy` 复制当前场景色或 AA 输入，随后 `Screen-space depth of field` 读取副本及深度，写回原颜色目标 |
| 编辑器有选中 | 增加 `Selection masks` + `Selection composite` |
| 请求捕获下一帧 | 增加 `Frame capture` |

---

## 5. 编译场景渲染图

### 5.1 声明和版本

`compileRenderGraph(RenderPipeline)` 是纯 CPU 函数。声明顺序决定每次读所需的版本。一个导入资源从 v0 开始，每写一次产生一个新版本。对同一目标执行 Load 再写时，先读取旧版，再发布新版。使用区间从第一次使用到最后一次使用，包含两个端点。引用到下一帧或图外的内容另标为 `History`、`Display` 或 `Capture`。

例如，关闭阴影和后处理后，在 Forward 帧末请求捕获会得到下面的关系。

| 阶段 | 读取 | 写入 |
| --- | --- | --- |
| P1 Forward background | 无 | SceneColor v1、SceneDepth v1 |
| P2 Forward geometry / debug | SceneColor v1、SceneDepth v1 | SceneColor v2、SceneDepth v2 |
| P3 Frame capture | SceneColor v2、SceneDepth v2 | FrameCapture v1 |

在 P2 的 Before 边界读取深度能看到背景清屏值。在 After 边界读取同一位置能检查几何是否写入。两个版本可共用同一张物理纹理，因此回看旧版本需要在覆盖前实际复制。

### 5.2 依赖和调度

| 约束 | 编译器保证 |
| --- | --- |
| RAW，写后读 | 消费者在生产需要的版本之后执行 |
| WAR，读后写 | 覆盖旧版前完成对它的读取 |
| WAW，写后写 | 同一逻辑资源的多个生产者维持写入次序 |
| Order | `after` 指定的前置阶段先执行，捕获事务在末尾发布 |

编译器按依赖做稳定拓扑排序。多个阶段都可执行时，优先选声明靠前的阶段。显式 `after` 可改变独立阶段的顺序，重排后重新计算版本的生产者索引、使用区间和依赖。缺少生产者的读取仍会报错，避免从未来某次写入猜测用户想读取的内容。

`validatePipeline()` 复用编译器。图最多容纳 64 个阶段，名称须唯一且非空。管线路径、阶段类型和资源位必须有效。Deferred 需要 G-buffer 和光照，Forward 需要背景和几何，两条路径均须产生场景色。缺失或不唯一的前置阶段、依赖环、无效跳过记录和非末尾捕获事务会导致编译失败。失败结果带具体原因，不提供可执行的部分顺序。

---

## 6. 场景图如何驱动执行

1. 帧准备解析相机、可见材质、灯光和设备能力，准备常量、光追几何、历史及外部资源。
2. `buildScenePipeline()` 组合声明。渲染器标记需要重置的历史，再调用 `compileRenderGraph()`。
3. `SceneRenderer::render` 遍历编译后的 `graph.pipeline.passes`，按 `pass.kind` 分派。每个实际执行的阶段以 `pass.name` 进入诊断计时。
4. 若某个阶段被跳过或输出失效，收尾时按实际读写重新编译图。诊断系统再关联 Draw 绑定、冻结图像与版本，结束计时并发布捕获。

主场景阴影、Forward 和 Deferred 通过 RHI 提交。执行器将图中的逻辑资源映射成 `rhi::RenderPassDesc` 的颜色／深度附件、层、Load/Clear/Store 和采样纹理。后端验证并执行这些命令。Forward 几何通过 Load 保留已写入的背景和深度。详见[执行范围](RenderBackends.md#实际-rhi-执行范围)。

当前图描述场景阶段之间的逻辑依赖。资源分配与回收仍由渲染器负责。D3D12 的资源状态转换和 fence 由后端管理。图编译器尚未统一描述上传、全部复制、DXR 内部调度、UI 与呈现，也未自动生成屏障、复用瞬态内存或分派多队列。

### 6.1 为什么阴影 Pass 单独抽成了模块

`src/Renderer/Passes/ShadowPass.cpp` 是第一个从 `render()` 里搬出来的阶段。它展示了 Pass 模块最小应有的样子：

- **输入**：RHI 命令接口、已上传的 `b3` 缓冲句柄、实际深度数组句柄、层数、图尺寸；
- **行为** 逐层清空深度并绘制可见几何，视口采用 4096²。完成后恢复相机常量，失败路径同样结束本阶段并恢复常量。
- **输出**：深度数组内容（由渲染器持有）。

它通过 `std::function` 回调拿到「写本层常量」和「绘制几何」，因此不反向依赖 `SceneRenderer::Impl`。**持久资源所有权仍留在渲染器**，Pass 通过有类型的 RAII 句柄借用；公共 Pass 接口没有 D3D11 context 或 DSV。纹理内部视图由后端创建，不能把 D3D11 对象传给未来其他后端的共享 Pass。

### 6.2 诊断标签和计时

实际提交的阶段以唯一名称关联到 CPU 计时和 Draw 事件。CSM 两级切片共用一行 `Shadow map`，各层在 Draw 绑定和冻结图像中分别保留。没有 Draw 的计时阶段使用 0 到 0 的空事件范围。GPU 计时异步返回，必须按原始帧号关联。图中跳过的阶段与末尾捕获事务没有各自的 GPU 计时行。

### 6.3 帧内降级

- 硬件传输失败或缺图时，失效的输出与后续读取从有效图中移除。若完整图不可用，保留光栅颜色并标记跳过 `Hardware image resolve`。
- 实时路径追踪 GI 将间接光交给光栅合成，跳过完整图覆盖。渐进路径追踪已使用薄透镜时，跳过源色复制和屏幕景深两个阶段。传输失败时仍可对光栅结果执行两阶段景深。
- 探针图集或调试几何缺失时，跳过探针覆盖层。

跳过的节点保留名称和原因，读写集合为空。只产生部分输出的阶段保留实际读写和说明。`RenderFeatures` 继续解释请求与生效状态。查看具体帧的版本和资源去向，见[诊断工具](Diagnostics.md#沿渲染图追踪一次读写)。

---

## 7. 特性策略：三层状态

`RenderFeatures.h` 把「一个特性为什么没生效」拆成三层，从上往下检查，报告**第一个失败的层**：

| 层 | 状态 | 含义 | 例子 |
| --- | --- | --- | --- |
| 构建可用性 | `UnavailableInBuild` | 这份二进制没编进该实现 | 裁剪掉的 DXR 模块 |
| 设备/后端 | `UnsupportedByDevice` | 选中的适配器或 API 跑不了 | 无 DXR 1.1 的显卡 |
| 帧前置条件 | `BlockedByDependency` | 设备可以，但这一帧的依赖不满足 | 材质用了光栅专属深度状态、场景阴影被关闭、实时 GI 接管了直接阴影 |
| 生效 | `Active` | 请求且实际使用 | 当前 Deferred + PCSS |
| 降级 | `Degraded` | 请求了，但由另一种实现承担了部分语义 | 渐进路径追踪里的薄透镜景深 |
| 未请求 | `Off` | 用户/工程没开 | 未开启的 GI |

关键规则：**能力检查永远不修改请求值**。设备不支持 DXR 时，工程里 `hardwareRayTracing = true` 仍然保留，矩阵报告 `UnsupportedByDevice`；换到支持的设备后会自动重新计算，而不是被静默改写成 `false`。这与 `GlobalIlluminationStatus` 已有的 `requested / effective / reason` 约定一致。

### 7.1 当前判定规则

| 特性 | 请求来源 | 生效条件 | 常见阻塞/降级 |
| --- | --- | --- | --- |
| `ForwardPath` / `DeferredPath` | `SceneSettings::path` | 二选一 | 另一条恒为 `Off` |
| `ShadowMapPCF` / `Hard` / `PCF9` / `PCSS` / `CSM2` | `shadowMethod` | 对应的光栅方案 | 只运行命中的那一个 |
| `AmbientOcclusionGTAO` | `shadowMethod == GTAO` | Deferred | Forward：`BlockedByDependency`，退回光栅阴影图 |
| `ContactShadows` | `shadowMethod == ContactShadow` | Deferred | Forward：同上 |
| `AnalyticRayTracing` | `shadowMethod == AnalyticRay` 或 `rayTracing` | 请求即生效 | — |
| `HardwareRayTracing` | `hardwareRayTracing` | 构建 + 设备 + 管线 + 材质深度四层都通过 | 逐层报告；运行期 dispatch 失败同样转为 `BlockedByDependency`，保留光栅画面直到用户重新开关 |
| `HardwareReflections` | `hardwareRayTracingReflections` | 硬件生效且 GI 关闭 | GI 开启：间接镜面接管 |
| `HardwareShadows` | `hardwareRayTracingShadows` | 硬件生效、场景阴影未禁用、非实时 GI | 实时 GI 接管直接阴影 |
| `PathTracingGI` | `globalIllumination.method` | 硬件光追生效 | 继承硬件阻塞原因 |
| `RealtimeGI` | `globalIllumination.mode == Realtime` | 路径追踪 GI 生效 | 同上 |
| `DepthOfField` | 镜头启用且可求值 | 屏幕空间 Pass 执行 | 薄透镜路径追踪：`Degraded` |
| `SelectionOutline` | 编辑器有选中 | 编辑器提供选择 | 无选择：`BlockedByDependency` |

### 7.2 怎么读诊断面板

`Debug → Diagnostics → Profiler` 下方的 **Render pipeline** 区块：

- 查看 Pass 的名称和读写集合，在 `Live render graph` 中选择具体版本，沿生产者、消费者与调度依赖检查数据来源。
- 查看 `Render features` 中生效或受阻的请求及其原因。
- 按实际执行的阶段名和帧号对照 CPU、GPU 计时。

如果你在视口里打开了 DXR 但画面仍是光栅，先看 feature 表里 `Hardware ray tracing` 的状态：`Unsupported by device` 是硬件问题，`Blocked by dependency` 多半是某个材质用了 `ZTest Greater` 或 `ZWrite Off`，原因会直接写在表格里。

---

## 8. 两个追踪练习

### 8.1 实时 GI 的间接光是怎么到像素上的

```text
DXR realtime GI transport / resolve     写 IndirectLighting（RGBA16F）
        ↓  （同时更新 b6 giViewport.x = 1，并绑定 t9）
Deferred lighting / debug          读 IndirectLighting
        ↓  Scene.hlsl: ShadeSurfaceContributions()
        if (giViewport.x > 0.5) return direct + indirectLightingBuffer.Load(...)
        ↓
SceneColor
```

在图中，`HardwareTransport` 产生 `IndirectLighting v1`，`DeferredLighting` 或 `ForwardGeometry` 读取它。如果硬件传输未运行，或者没有产生可用纹理，光照阶段会移除这条读取。调试时可同时检查纹理绑定 t9、像素着色器常量 b6 与 Before 边界的 HDR 图像，分别确认着色器输入、分支条件及像素内容。

### 8.2 为什么 Forward + GTAO 不是「悄悄降级」

用户选择 `ShadowMethod::GTAO` 时，请求是「用屏幕空间环境遮蔽」。Forward 没有位置/法线缓冲，无法计算它。系统不会假装运行 GTAO，也不会偷偷把 `shadowMethod` 改成 `ShadowMap`：

- 管线仍然生成 `Shadow map` Pass（直接光需要阴影）；
- 特性矩阵：`Shadow map (2x2 PCF)` = `Active`，`GTAO` = `BlockedByDependency`，原因写明需要 Deferred G-buffer；
- 切回 Deferred 后，同一个请求自动重新生效。

这就是「不覆盖用户偏好、显示请求与实际差别」的具体形态。

---

## 9. 新增一个 Pass 的步骤

1. **加枚举** 在 `RenderPipeline.h` 的 `RenderPassKind` 末尾增加一项，并在 `toString` 补名字。离线包保存阶段编号、资源位和名称，保持已有值稳定。若更改其含义，需提供包版本迁移和兼容性测试。
2. **定义资源边** 新中间纹理在 `PipelineResource` 中占用独立位，并在 `resourceNames` 登记名称。区分有效的外部输入与需要在本帧先生成的内容。
3. **组合** 在 `buildScenePipeline()` 的正确位置 `add(...)`，写清 `reads` / `writes`。调用方先解析特性和设备能力，再填写 `PipelineBuildInputs`。
4. **执行** 在 `SceneRenderer::render` 增加 case。跳过时记录原因并移除失效读写，执行时用声明名称开启计时。将跨阶段纹理映射到 `graphTextureRoles()`，在捕获边界登记可检查的图像。
5. **资源生命周期** 若 Pass 拥有 GPU 资源，放到 `src/Renderer/Passes/<Name>.{h,cpp}`，明确初始化、尺寸变化、热编译与销毁行为。参考 `ShadowPass` 用回调取得绑定与绘制，避免反向依赖 `Impl`。
6. **测试** 在 `tests/RenderPipelineTests.cpp` 检查调度和资源版本。若支持图像捕获，增加 `--inspector-self-test` 的实际绑定、边界像素和离线包检查。
7. **文档** 更新本文件第 4 节，记录新阶段的依赖、启用条件和降级行为。

## 10. 新增一个特性的步骤

1. **枚举与命名**：`RenderFeatures.h` 增加 `RenderFeature`，`toString` 补人类可读名。
2. **请求字段**：在 `FeatureRequests` 增加用户/工程意图；只放「用户能选的值」，不要放派生结果。
3. **能力字段**：在 `FeatureCapabilities` 增加设备或帧级前提；由渲染器在设备创建、材质扫描或传输尝试后填写。
4. **判定规则**：在 `evaluateRenderFeatures` 里按「构建 → 设备 → 帧依赖」顺序检查，报告第一个失败层；不要在这里修改请求。
5. **执行接线**：用能力结果决定 Pass 是否存在、材质是否走该分支；若特性关闭会影响消费者，明确「替换 / 禁用 / 回退」并写进原因。
6. **UI**：诊断面板自动显示矩阵条目，无需单独加面板。
7. **测试**：为每条状态至少写一个断言（尤其 `UnsupportedByDevice` 与 `BlockedByDependency` 的原因文本）。
8. **验收**：两套体系（未来 PBR/NPR）各自的画面、实时参数、热编译失败恢复、保存重载与开关都要单独验证，不以图像相同作为共享能力的通过标准。

---

## 11. 与 PBR/NPR 双体系的关系

这次改造只建立**管线组织与特性策略**的地基，没有引入渲染体系维度。将来接入 NPR 时，预期落点是：

- 在 `RenderFeatures` 增加体系维度的请求（工程/场景/材质粒度待定），与路径、后端正交；
- 着色差异落在材质契约与 `Shaders/`，而不是复制一套 Pass 列表；共享的阴影、深度、后处理 Pass 继续复用；
- 若 NPR 需要自己的 Pass（例如风格化描边、分段光照片段），它按第 9 节接入，声明自己的资源边，并在特性矩阵里声明适用体系与降级行为。

NPR 的专属特性必须能声明「仅 NPR」「共享」「仅 PBR」，以及关闭一种体系时不能破坏另一种体系仍在消费的资源。这些是 [RenderingDevelopment.md](RenderingDevelopment.md#pbr-与-npr-双体系目标) 的既有约束，本层只负责让它们有地方可落。

---

## 12. 验收

```powershell
# CPU：组合顺序、资源边、特性三层判定
# CMake 构建时由 CTest 运行；也可单独编译：
#   cl /std:c++20 /I include tests/RenderPipelineTests.cpp ^
#      src/Renderer/Pipelines/ScenePipeline.cpp src/Renderer/RenderFeatures.cpp

# GPU：前向 / 延迟一致性、阴影方案、光追开关、Unlit 与法线截图
.\scripts\Validate-Render.ps1

# GPU：编辑器全流程（真实输入注入，覆盖 Diagnostics 面板读取）
.\bin\windows-x86_64\Debug\RestArtEngine.exe --editor-self-test --capture-dir artifacts\editor-validation
```

渲染图与帧捕获还需要以下检查。

- `RenderPipelineTests` 检查版本、覆盖依赖、稳定排序、循环与容量限制。`RhiInspectionTests` 和 `FrameCaptureMetadataTests` 检查绑定关联、离线校验和旧包兼容。
- 分后端运行 `--inspector-self-test`，检查实际图像、绑定与冻结读写版本。支持硬件追踪时检查光栅和 DXR 交接。
- `--inspector-ui-self-test` 检查实时图、冻结图、生产者与消费者跳转，并保存双主题宽窄窗口截图。具体参数见[诊断验收](Diagnostics.md#验收要求)。

---

## 13. 术语表

| 术语 | 在这套代码里的含义 |
| --- | --- |
| Pass（阶段） | 一段有明确输入/输出资源的 GPU 工作，对应 `RenderPassDeclaration` |
| 管线组织（path） | Forward / Deferred，决定阶段形状 |
| 资源边 | `reads` / `writes` 位掩码描述的生产者—消费者关系 |
| 资源版本 | 一个导入输入或一次逻辑写入及其读取者和使用范围 |
| 帧输入 | 来自帧准备、上一帧历史或有效缓存的资源 |
| 请求值 | 用户/工程设置，能力检查不修改 |
| 生效值 | 这一帧实际使用的实现 |
| 构建可用性 | 该实现是否编进当前二进制 |
| 降级 | 特性仍贡献画面，但部分语义由别的实现承担 |
| 阻塞 | 设备/构建都支持，但这一帧的前置条件不满足 |
