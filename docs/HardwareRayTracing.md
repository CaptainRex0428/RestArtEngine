# 硬件光线追踪

项目通过 `Project → Project Settings... → Rendering` 配置硬件光追，F3 打开配置窗口。打开 `Hardware ray tracing` 后，`GI method` 决定硬件工作。Disabled 可使用硬件反射预览，Path tracing 有 Progressive accumulation／Realtime 两种模式，SSGI 和 DDGI 在 Deferred 中可各自使用 DXR 镜面。DDGI 的漫反射探针也可用 DXR 更新。参数自动更新，`Save project settings` 或 `Save All` 将请求值写入当前 `.raproject`。关闭程序时未保存配置参与现有保存提示。采样及历史规则见 [全局光照](GlobalIllumination.md)。

配置页分别显示设备支持、请求值、实际状态及不可用原因。不支持的设备保留项目请求值，使用现有渲染路径；运行失败保留光栅画面，关闭再开启可重试。解析式反射移到同页的 `Compatibility preview`，是会话设置，不能代表硬件光追。

![硬件光追关闭与开启](images/hrt-compare.png)

*同一 Cornell Box：左侧关闭硬件光追，只有光栅化的直接光；右侧由 DX12／DXR 1.1 通道执行路径追踪，间接反弹、粗糙反射和可见发光面都来自这条通道。*

## 项目格式

主后端选择与光追请求分开，见 [主渲染后端选择](RenderBackends.md)。缺少 `backendPreference` 的工程保持原有混合路径；明确选择 `d3d11` 或 `auto` 后不初始化 DXR，保留硬件／GI 请求并显示后端限制。选择 `d3d12` 时由原生 D3D12 设备执行 DXR 1.1（与光栅共用 device/queue，DXR 不可用时保留请求并回退光栅）；选择 `d3d11Dxr` 时走原混合 bridge。`--no-hardware-rt` 仅关闭 Feature 执行；要完全不初始化 D3D12，使用 `--backend d3d11`。

工程版本 1／2／3 均可省略以下对象，默认关闭硬件光追及 GI，两个独立预览效果默认开启：

```json
"rendering": {
  "hardwareRayTracing": false,
  "hardwareRayTracingReflections": true,
  "hardwareRayTracingShadows": true,
  "globalIllumination": {
    "method": "disabled",
    "mode": "progressive",
    "indirectDiffuse": true,
    "indirectSpecular": true,
    "samplesPerFrame": 1,
    "targetSamples": 256,
    "maxBounces": 4,
    "denoiser": "spatial",
    "motionVectors": "automatic",
    "denoiseIterations": 2
  }
}
```

硬件总开关、预览效果与 GI 贡献字段必须为布尔值。GI 算法为 `disabled`／`pathTracing`／`screenSpace`／`probeGrid`／`softwareWorld`／`hybrid`，路径追踪模式为 `progressive`／`realtime`，采样和反弹数为范围内整数。旧 GI 对象缺少模式及贡献字段时按渐进、两项贡献均开启读取。保存只更新对应键，保留其他项目字段和未知嵌套键，经同目录临时文件完整写入后原子替换；失败保留原 manifest。保存的是用户意图，不能根据当前 GPU 自动改写。

## 渲染实现与边界

Windows 实现位于 `src/Renderer/D3D12/HardwareRayTracing.*`，要求 DXR 1.1 和 Shader Model 6.5。混合后端在现有 DX11 设备的同一适配器上创建 DX12 设备，另需 DX11 共享 fence 接口和可写共享图像格式。DXC 的 `dxcompiler.dll` 与匹配的 `dxil.dll` 随程序放置；CMake 从 Windows SDK 自动复制，也可配置 `DXC_RUNTIME_DIRECTORY`。Premake 构建调用 `scripts/Copy-DxcRuntime.ps1`；CMake install 同步分发 DLL。缺失时配置页报告原因。

原生 D3D12 后端走同一模块的 native 模式：不再创建第二套 DX12 设备，而是把光栅 device/queue 交给 DXR transport，输出为普通 D3D12 UAV 图像；RHI 以 `importTexture` 采样/复制，硬件预览复制到场景颜色，Realtime 间接光复制到 RHI 纹理后由光照 Pass 采样。native 模式不创建 D3D11 device、共享纹理或共享 fence；混合模式继续保留原 DX11/DX12 共享桥。

全部可见有效网格，包括内置图元和导入模型，转换为世界空间三角形，构建 GPU BLAS／TLAS。几何内容变化重建加速结构，材质或平滑法线变化更新各自数据。双面材质、镜像缩放和只读材质草稿沿用场景契约；阴影射线从受光点指向光源，按相反面规则筛选单面遮挡物。

`Shaders/Private/HardwareRayTracing.hlsl` 的 `CSMain` 使用 DXR `RayQuery` 和共用工程材质。关闭 GI 时输出一次反射与阴影的逐帧硬件预览；Path tracing 算法通过 `PathTracing.hlsli` 采样 Lambert／GGX 并计算多次反弹。Progressive 模式输出完整画面，Realtime 模式只输出供当前光栅管线使用的线性 HDR 间接光。主射线遵守当前相机近／远裁剪面，实时模式使用像素中心与光栅表面对齐；材质编辑器、资产详情和缩略图继续使用光栅工具预览。

硬件预览和 Progressive 完整图像通过共享 RGBA8 纹理交回 DX11，在选中描边和 UI 前复制到当前视口。Realtime 则共享 RGBA16_FLOAT 间接光纹理，由 Forward／Deferred 光照 Shader 在主表面直接光之后、曝光和显示转换之前读取；直接光、其阴影和背景保留当前光栅设置。该路径替换原近似环境间接光，不重复叠加主表面直接光。现有深度与 G-buffer 仍是光栅中间结果，最终 Scene Color 才包含组合结果。

混合后端通过双向 fence 排序共享图像读写。CPU 在重用命令 allocator 和上传资源前等待上一份 DX12 提交。队列间使用 Signal／Wait，超时及设备移除返回诊断。

### 视口显存估算

两条 DXR 路径的六张主图像按当前视口大小分配。RGBA8 完整输出占 4 字节／像素，RGBA16F 间接光占 8 字节，RGBA32F 样本均值、法线与距离、材质、上一帧世界位置各占 16 字节。基础合计 76 字节／像素，在 3840×2160 下约为 601 MiB。

实时重建使用独立的读写对。只开时域降噪另加 64 字节／像素，只开间接 reservoir 历史另加 80 字节／像素。两者同开时共用几何和材质历史，合计另加 96 字节／像素。以上仅按纹理格式与尺寸估算，不含资源对齐、探针图集、光栅目标、材质纹理、加速结构、上传缓冲和捕获副本。

DXR 通道可在 Windows 的原生 D3D12 和 D3D11 + DXR 混合后端运行。硬件追踪覆盖不透明静态网格及其 Actor 变换。Vulkan、OpenGL、Linux、macOS 的硬件光追尚未实现。

Realtime 每帧持续采样，以 `History samples` 限制历史权重。当前视线或表面变化后原始路径均值重新开始，独立的时域重建可按几何和材质复用旧帧。Low／Medium／High 每像素每帧分别追踪 1／1／2 条路径。Custom 可以独立调整采样、滤波与运动矢量。Progressive 仍按目标样本停止，无时域降噪。

`Ray-traced reflections` 控制硬件预览，也会在 SSGI、DDGI、软件世界 GI 或混合 GI 开启 `Indirect specular` 时把镜面后端选为 DXR。DDGI 可同时执行 DXR 探针与 DXR 镜面，关闭该反射选项可继续使用 DXR 探针，倒影切回软件路径。普通表面使用 SSR，金属表面可通过解析图元或世界体素获取画外几何。DDGI 仅启用镜面时只提交反射 dispatch；两个阶段同时启用时共用场景加速结构和提交，分别写入 HDR 镜面结果与探针 SH、距离矩。Deferred 合成读取启用的输出。

`Ray-traced shadows` 控制硬件预览、渐进路径追踪及 DXR 探针的光源遮挡。独立 DXR 镜面的命中着色与实时路径追踪的次级光照按光源检查可见性，场景全局阴影 Disabled 可关闭这些测试。Deferred 和实时路径追踪的主表面直接光沿用光栅阴影。原生 D3D12 不提供 D3D11 解析阴影，光栅路径为此停用解析求交时，DXR 仍按场景全局开关和硬件阴影设置执行。

路径追踪的两个间接贡献开关只分类第一接收表面的 BRDF，次级表面保留完整光传输，因此漫反射 GI 仍可出现在路径追踪的镜面里。SSGI／DDGI 的 DXR 镜面只计算一次物体倒影，具体限制见[实时镜面反射](GlobalIllumination.md#实时镜面反射)。

## Shader 与数据契约

关闭 GI 的硬件预览使用共享灯光列表及程序化环境近似，不计算物体间漫反射颜色溢出，也不随等待收敛。GI 路径计算表面间反弹和粗糙反射，按更新模式使用完整画面累积或连续间接光历史。实际 DXR dispatch、开关像素差异及零验证错误仅证明通道运行，GI 画质还需通过颜色传递、收敛和实时组合验证。

| 绑定 | 内容 |
| --- | --- |
| b0 | 共用 `SceneConstants`，176 字节。 |
| b5 | `HardwareConstants`：逆 ViewProjection、输出与效果参数、样本批次／反弹数／算法、更新模式／贡献位／解析阶段／独立序列索引、兼容矩形参数、薄透镜参数与 ReSTIR 采样打包位，208 字节。 |
| b7 | `LightingConstants`：灯光计数／模式、Sky 聚合及 32 个光源；3104 字节，与光栅共享布局且纳入 GI 历史键。 |
| b8 | `DenoiseConstants`：上一帧 ViewProjection、降噪模式／当前帧权重／重置标志／迭代数，80 字节。 |
| t4 | 共用 `RayTriangle`，116 字节：当前/上一帧位置、几何法线、颜色与材质标志。 |
| t7 | TLAS。 |
| t8 | 每个三角形三个世界空间平滑顶点法线，float3。 |
| t10 | 可选 UV 顶点属性，两个 float4 打包 UV0–3，由同一网格的实例共享。 |
| t11 | 仅有 UV 三角形的 uint4：三个 UV 顶点索引与通道存在 mask。 |
| t12 | 上一帧间接光和有效帧龄（RGBA16_FLOAT）。 |
| t13 | 上一帧法线与相机前向深度（RGBA32_FLOAT）。 |
| t14 | ReSTIR 上一帧间接 reservoir 估计（RGBA32_FLOAT；w=0 表示无历史）。 |
| t15 | 上一帧的底色、粗糙度与金属度分组（RGBA16_FLOAT）。 |
| u0 | RGBA8 硬件输出。 |
| u1 | 非共享 RGBA32_FLOAT 线性 HDR 样本均值。 |
| u2 | 非共享 RGBA32_FLOAT 主表面法线与射线距离引导。 |
| u3 | RGBA16_FLOAT 实时间接光，或光栅 GI 所用的镜面入射辐射与命中权重。混合后端共享该纹理。 |
| u4 | 非共享 RGBA32_FLOAT 主表面 albedo 与粗糙度引导。 |
| u5 | 时域重建间接光写入历史（RGBA16_FLOAT）。 |
| u6 | 时域重建几何写入历史（RGBA32_FLOAT）。 |
| u7 | 主表面上一帧世界位置（RGBA32_FLOAT；w=0 表示背景），用于逐物体重投影。 |
| u8 | 当前帧 ReSTIR 间接 reservoir 写入（RGBA32_FLOAT）。 |
| u9 | 本帧的材质引导写入历史（RGBA16_FLOAT）。 |
| b9 | DXR 探针布局、起点、单元尺寸及更新参数。 |
| t16／t17 | 上一帧的探针 SH 与距离矩。 |
| u10／u11 | 当前帧的探针 SH 与距离矩。 |
| t18／t19 | 图材质变体的程序表和命中实例表，结构步长分别为 1296 和 80 字节。 |
| t24 起、s2 | 图材质变体的 1024 项二维纹理描述符表及双线性重复采样器。 |

Deferred 镜面合成在 PS t21 读取 u3 的反射副本，依据 alpha 补充未命中的环境光。探针合成在 PS t14、t20 分别读取 SH 和方向距离矩。这样组合两条 DXR 路径时能保留同帧的镜面与探针结果。

光栅光照入口使用 b6 的 128 字节 `GlobalIlluminationConstants` 和 t9 的间接光 SRV。实时模式先追踪再解析，两个 Dispatch 之间有 UAV barrier。内部计时分别记录追踪与解析的 GPU 时长，计数也按实际提交的 Dispatch 累加。

重建历史按需分配。时域降噪需要间接光、几何和材质三对纹理，间接 reservoir 复用需要估计、几何及材质三对纹理。两者同时开启时共用几何和材质。每对在计算可读和 UAV 写入状态之间交替，提交后交换读写对象，等现有 fence 完成才更新描述符。尺寸依据纹理本身检查。切换到不使用相应历史的 DXR 路径时释放对应分配。

b5 的 `giOptions.y` 低两位控制漫反射和镜面，位 2 只在该帧需要前一物体变换时置位。`traceOptions.w` 低五位为次级表面直接光候选数，位 5–8 依次控制间接候选、空间邻域、上一帧有效及写入新历史。主表面使用光栅直接光。时域降噪和间接采样都通过相同的前向深度、法线和材质判定拒绝遮挡及不兼容历史，具体规则见[实时路径追踪](GlobalIllumination.md#realtime)。

开启硬件模式时，Shader Apply／Reload 将全部光栅阶段与硬件计算管线视为一次候选，编译、反射或管线创建失败保留上一版。关闭硬件模式时，合法像素 Shader 材质仍可使用 `ddx`／`ddy`／`fwidth`；若该源码不兼容计算 Shader，光栅更新正常生效，硬件管线被明确标为不可用，不能使用旧硬件源码渲染新材质。修复并重新 Apply 后恢复。运行时数值和材质草稿不重新编译 Shader。

## 射线材质表

`TriangleMaterialAt` 是硬件预览、路径追踪、独立镜面反射、DXR 探针共用的着色入口。它先按重心坐标插值 UV，调用工程 `EvaluateMaterial`，再执行图中已连接的底色、粗糙度、金属度输出。主命中与反射、间接反弹使用同一规则。屏幕外的可见 Actor 仍参与表的构建，隐藏的 Actor、未使用的网格分区和单独保存在 Content 的资产不参与。

每个图材质只有一份指令和命名输入默认值，复用光栅 `b11` 的打包布局。`RayTriangle.properties.z` 保存当前 Actor 与材质 Slot 对应的实例表索引位模式，零表示固定材质。实例表保存程序索引、投影方式及从世界到对象的变换。UV0 缺失的内置球、平面和立方体使用与光栅相同的局部投影。UV1–3 仍取原网格数据。

同一路径与颜色空间共用一项纹理描述符，颜色图按 sRGB 解码，数据图按线性值采样。未指定的贴图返回白色，文件缺失时显示品红。一个材质可有 16 个节点、4 个纹理采样，一帧最多绑定 1024 个不同的贴图与颜色空间组合。每条射线通过 `NonUniformResourceIndex` 选择纹理。DXR 提交先于原生光栅命令列表，混合模式还使用独立设备，因此两端 DXR 都维护独立的纹理副本。上一批 GPU 工作完成后才改写描述符和释放暂存上传资源。

固定材质场景继续使用原计算管线。场景第一次使用图，或使用的 Custom HLSL 函数集合变化时，按需编译图材质变体。函数体、命名及类型共同决定自定义代码，连线和默认值通过数据表更新。普通数值、贴图及连线更新无需重编译计算管线。光照累积、时域重建、采样复用及 DXR 探针历史均跟踪表版本。编辑数值或替换贴图无需重建加速结构。

Custom HLSL 需要同时适用于像素着色器和 `cs_6_5`。例如依赖屏幕导数的 `ddx` 只能在当前光栅路径使用。若图变体编译或校验失败，本帧保留光栅图材质和硬件请求，配置页报告限制，诊断日志留存编译器错误。修复代码或撤回草稿后自动恢复，失败的候选不会替换原硬件程序。共享 Shader 热重载同时验证普通管线与已使用的图变体。旧解析式反射预览和软件体素命中仍有[单独的限制](RenderingDevelopment.md#3-参数实时反馈)。

## 验证入口

```powershell
RestArtEngine.exe --project Projects/PathTracing_CornellBox --backend d3d11Dxr --no-backend-fallback --hardware-rt-self-test --capture-dir artifacts/hardware-hybrid
RestArtEngine.exe --project Projects/PathTracing_CornellBox --backend d3d12 --no-backend-fallback --hardware-rt-self-test --capture-dir artifacts/hardware-native
RestArtEngine.exe --gi-self-test --capture-dir artifacts/gi
RestArtEngine.exe --project Projects/Sandbox --path-tracing
RestArtEngine.exe --project Projects/Sandbox --hardware-rt
RestArtEngine.exe --project Projects/Sandbox --backend d3d12 --no-backend-fallback --hardware-rt
RestArtEngine.exe --native-d3d12-self-test --capture-dir artifacts/native-dxr
RestArtEngine.exe --project Projects/Sandbox --backend d3d12 --no-backend-fallback --material-graph-self-test --capture-dir artifacts/graph-native
RestArtEngine.exe --project Projects/Sandbox --backend d3d11Dxr --no-backend-fallback --material-graph-self-test --capture-dir artifacts/graph-hybrid
RestArtEngine.exe --project Projects/Sandbox --no-hardware-rt
```

命令行总开关仅覆盖本次启动值。需要持久化时从配置页保存。自测使用临时工程副本。`--hardware-rt-self-test` 通过共同的场景读回接口验证 GPU 像素、热编译失败恢复和配置交互。`hardware-rt-report.json` 里的 `requestedBackend` 和 `backend` 分别表示请求与实际光栅后端。混合模式应为 `d3d11Dxr` 和 `d3d11`，原生模式应均为 `d3d12`。需同时核对硬件支持、实际派发次数、像素变化和验证错误。设备不支持时会记录跳过原因。

`--native-d3d12-self-test` 在 DXR 1.1 可用时额外执行原生 HardwareTransport 与 Realtime GI。配合 `--mesh-attributes-self-test` 和 `--material-graph-self-test` 检查同一网格在主命中、次级命中和实时 GI 中的材质响应。

多材质网格按 section 的 Slot 填入有效材质，Actor override 和只读草稿同样参与。`RayTriangle.color.w` 为 UV 查询索引的位模式（零表示无 UV），不是 alpha；CPU/HLSL 必须用位转换保持一致。四套 UV 在命中点重心插值后进入 `Surface.uv0..uv3` 与 `uvMask`，工程 `EvaluateMaterial` 入口不变。UV 资源上传、反射、根签名和历史签名随整套候选一起更新；Shader 失败仍保留上次有效管线。

## 迭代与扩展

新增一个硬件效果通常只动这条通道：`HardwareRayTracing.cpp` 的常量打包（b5，208 字节）、`HardwareRayTracing.hlsl` 的 `CSMain` 分支、共享图像的用途位，以及 `RenderFeatures` 的条目。GI 的算法枚举、项目配置和 UI 在这里汇合，新增算法时不要绕过 `GlobalIlluminationMethod` 直接加开关，否则诊断面板无法告诉你它为什么没生效。

风险最高的是资源与同步：共享图像格式、fence 等待、命令 allocator 复用都在 `HardwareRayTracing.cpp`；原生模式还要保证 DXR 队列提交顺序与 RHI 导入纹理的 resource state 一致（HardwareResolve 复制输出，Realtime 间接光复制到 RHI 纹理后再采样）。改完要跑 `--hardware-rt-self-test`、`--native-d3d12-self-test` 和 `--gi-self-test`，并确认降级路径仍然保留光栅画面——真实故障里最常见的不是花屏，而是黑屏或挂起。加速结构目前每次几何变化整场重建，按 Mesh BLAS 实例化的优化还没做。

没做的清单单独列出来：DispatchRays/SBT（当前是内联 `RayQuery`）、透明与 alpha-test、蒙皮、Vulkan 光追、多视图历史。这些不是配置项，每一项都要单独设计，别在提交说明里写成「已支持」。
