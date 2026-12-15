# 抗锯齿

Project Settings → Anti-aliasing 提供 Off、FXAA、TAA。切换与 TAA 当前帧权重调整在下一帧生效；Save Project Settings 将请求保存到 `.raproject`。旧工程没有该字段时默认 FXAA。低层 `SceneSettings` 默认关闭，调用者显式选择方案。

| 方案 | 用途 | 范围与限制 |
|---|---|---|
| Off | 原始像素与诊断对照 | 单采样光栅 |
| FXAA | 单帧边缘平滑 | 前向／延迟、D3D11／原生 D3D12；会影响局部锐度 |
| TAA | 亚像素几何采样与时间稳定 | 光栅相机抖动、深度重投影、历史拒绝、邻域限制；场景编辑保守重置 |

TAA 的 `temporalCurrentWeight` 范围为 0.02–1，默认 0.1。它是当前帧权重下限：启动时按已有帧数提高权重，相机运动时也提高权重以减少拖影。较大值响应更快，较小值保留更多历史。没有物体运动矢量；物体、材质和灯光编辑使历史失效，因此不应把当前实现视为完整动态场景 TAA。

请求值与实际生效方式分开：

- 在 Deferred 的 Lit 视图中，SSGI、Software world GI 以及仅使用 DXR 探针的 DDGI 支持 TAA。探针使用世界坐标，光栅主视口继续按亚像素抖动采样。
- 启用并实际执行 DXR 镜面反射、实时路径追踪或独立硬件全图渲染时，TAA 请求使用 FXAA，使基于相机主射线的硬件图像与光栅接收面保持对齐。
- 渐进路径追踪使用自身随机主射线和累计采样，跳过额外的 FXAA／TAA。
- 材质球、相机和缩略图预览默认使用 FXAA。离屏视口请求 TAA 时使用 FXAA，不消费主场景时间历史。
- Albedo、法线、位置等数据视图保留原始值，不执行 AA。Unlit 可用于观察几何边缘。

界面和 `SceneRenderer::antiAliasingStatus()` 显示请求、实际方式和原因。方案切换、目标尺寸／视图／投影变化、相机跳转和成功 Shader 热编译会使相关历史失效；失败编译保留上一版管线。

抗锯齿使用共享 RHI 全屏 Pass，位于场景颜色／硬件 resolve／景深之后、选中描边与最终捕获之前；编辑器 UI 不经过过滤。FXAA 读取独立源图；TAA 使用两张 RGBA16F 历史图（RGB 颜色、A 深度），再输出最终场景色。当前场景色为 RGBA8 显示域，HDR 时间重建尚未实现。

FXAA 根据当前像素与上下左右邻居的显示域颜色识别边缘。亮度不足以区分两侧颜色时，边缘搜索改用局部对比度最大的加权颜色通道，搜索两端时保持同一通道。暗色倒影和有色轮廓可以参加单帧平滑。

TAA 将历史保存在固定的输出像素上，光栅采样按 16 相位 Halton 序列抖动。相机静止且场景历史有效时，每个像素直接累积自己的子像素样本，保留球体轮廓处交替出现的前景和背景颜色。相机移动时，重投影移除采样抖动，用 3×3 邻域最近表面的深度检查遮挡，并将历史颜色限制在当前邻域范围内。首帧或历史失效时使用 FXAA。运动中的细节仍可能因深度膨胀或双线性采样而变软。

MSAA 尚未实现：RHI 需要多采样附件、PSO 采样数及 resolve，延迟管线还需要多采样 G-buffer 的着色契约。Vulkan／OpenGL／非 Windows 平台尚未有运行验证。

验证时将 `$engineRoot` 指向引擎目录，`$renderExe` 指向本次构建的程序，各输出目录彼此独立。显式指定 Cornell Box 可覆盖镜面球和缎面球的暗部反射。

```powershell
$cornell = Join-Path $engineRoot 'Projects/PathTracing_CornellBox'
& $renderExe --project $cornell --aa-self-test --backend d3d11 --capture-dir $aaOutput11
& $renderExe --project $cornell --aa-self-test --backend d3d12 --no-backend-fallback --hardware-rt --capture-dir $aaOutput12
& $renderExe --project $cornell --aa-self-test --backend d3d11Dxr --no-backend-fallback --hardware-rt --capture-dir $aaOutputHybrid
& $renderExe --project $cornell --aa-ui-self-test --backend d3d11 --capture-dir $aaUiOutput11
& $renderExe --project $cornell --aa-ui-self-test --backend d3d12 --no-backend-fallback --hardware-rt --capture-dir $aaUiOutput12
```

`anti-aliasing.json` 分别记录球体轮廓、暗部倒影和几何边缘相对 GPU 高分辨率降采样参考图的误差。暗部与轮廓都要求 FXAA 和 TAA 比关闭时误差更小。

`aa-ui-report.json` 的 `projectAA` 记录在项目设置中选择 FXAA 和 TAA 后的实际方法与原因。测试在项目副本中点击控件，核对生效的 Pass、界面提示、历史和保存结果。默认 Cornell Box 在具备 DXR 且执行渐进路径追踪时，两项都显示 Off。严格 D3D11 下两项分别执行 FXAA、TAA。涉及 DXR 对齐时，测试还会关闭硬件路径，用同一相机独立验证光栅 FXAA 和 TAA，保留工程中的请求值。

算法背景：[NVIDIA FXAA 说明](https://developer.download.nvidia.com/assets/gamedev/files/sdk/11/FXAA_WhitePaper.pdf)、[Microsoft MiniEngine TemporalBlend](https://github.com/microsoft/DirectX-Graphics-Samples/blob/master/MiniEngine/Core/Shaders/TemporalBlendCS.hlsl)。当前 Shader 为引擎实现，不要求外部 Shader 源码。
