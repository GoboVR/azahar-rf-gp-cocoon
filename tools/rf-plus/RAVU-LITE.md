# GP 的二维方向重建和 RAVU-Lite R2

## 两种采样方法

在 Android Vulkan 下选择「GP 智能增强」，在自定义页的「二维画面重建」中选择「边缘重建」或「轮廓重建 · RAVU」。两种算法在合成前处理经过验证的图块。保留倍率、单纹理、原始图像和透明混合检查。字库重绘沿用独立路径。高清替换贴图、真实平铺和未确认的几何体不参与图块重建。

- **方向重建**用于「边缘重建」，也用于自动模式等待图块时的绘制。从四个源纹素取亮度与透明度，比较两条对角线的差值。直边或棋盘纹保持原有像素覆盖率。方向明确时，按子像素位置向更接近的一对角分配权重，移出的权重以另一对角的最小权重为限，避免产生范围外的颜色。过渡在相邻采样格边界归零。
- **RAVU-Lite R2** 是独立可选的预训练查表模型。它在九点邻域计算梯度，按 24 个方向、4 档强度和 3 档相干性选择 288 组核中的一组。每组通过五次向量读取恢复九个位置的四相位系数。GP 用透明度加权的亮度分类，对 RGBA 使用同一滤波核，并将结果限制在局部通道范围内。原始 2× 子像素次序为横向索引乘二再加纵向索引。更高倍率在四个相位间插值。模型不会生成矢量字形。

高倍率下仅收紧双线性插值会近似复现最近邻。方向重建借鉴 [WatermelonDS 的 xBR2 邻点比较](https://github.com/SapphireRhodonite/WatermelonDS/blob/5545a7585ea015253fcd68b7c743409f967a5ea2/app/src/main/cpp/renderer/VulkanSurfacePresenter.frag#L1319-L1377)和 [ARMSX2 的局部颜色限制](https://github.com/ARMSX2/ARMSX2/blob/30f990c113a763b4582468be832161604edb57e8/pcsx2/GS/Renderers/HW/GSTextureUpscaleSupport.h#L94-L184)。GP 复用已有图块判定，软件顶点合批时通过停用的两组纹理坐标携带各自边界。硬件单图块使用已有边界常量。无需拆批、整屏后处理或额外中间图片。

## 上游模型和许可

采用 Bin Jin 发布的 [mpv-prescalers 的 ravu-lite-r2.hook](https://github.com/bjin/mpv-prescalers/blob/b3f0a59d68f33b7162051ea5970a5169558f0ea2/ravu-lite-r2.hook#L1-L104)，遵循 [LGPL-3.0-or-later](../../misc/licenses/ravu-lite-lgpl.txt)。上游另有[模型系数](https://github.com/bjin/mpv-prescalers/blob/6b9ba842a05a113a75e5a2ac3d0a7f00f21ffbae/weights/ravu-lite_weights-r2.py)和[导出逻辑](https://github.com/bjin/mpv-prescalers/blob/6b9ba842a05a113a75e5a2ac3d0a7f00f21ffbae/ravu-lite.py#L83-L93)。GP 没有重新训练或修改权重。

[系数表](../../src/video_core/shader/generator/ravu_lite.h)以每四字节一个小端字保存上游文件末行解码得到的 5,760 个 FP32 数，大小为 23,040 字节，SHA-256 为 `a44a58ef7c8c91672d4d919265296f20f059e5bc49659dbd69b1739873019678`。仅在启用模型时上传到 Vulkan 原有的 RGBA 缓冲区头部。后续程序纹理查找表绕回缓冲区开头时跳过这段空间。权重是数据，随核心加载。[着色器代码](../../src/video_core/shader/generator/ravu_lite_glsl.h)的改动会更新磁盘着色器缓存版本。切换模式后重启游戏。

## 回归

运行视频核心测试及独立 HD 采样测试。固定相同游戏场景、画面布局、纹理采样和内部分辨率，关掉屏幕超分及超采样。分别记录常规档与 RAVU 档的图标、头像、对话字形、单像素边线和滚动字幕。日志中着色器编号 12、13 分别对应单图块和合批方向重建，14、15 对应 RAVU。字库就绪日志仅确认重绘资源，不代表全部文字均被重绘。
