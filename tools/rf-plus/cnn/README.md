# Android Vulkan 的二维预训练模型

在 Android Vulkan 下选「纹理设置 → 纹理采样方式 → GP 智能增强」。进入「自定义 GP 智能增强」，二维画面重建设为自动，再选择 AI 超分辨率。文字增强单独设置。下表使用新键 `gp_ai_mode`，其中 0 关闭 AI，1 自动选择。

| 配置值 | 预训练文件 | 用途 | 许可 |
| --- | --- | --- | --- |
| 2 | [ACNet F8B4 中性版](https://github.com/TianZerL/ACNetGLSL/blob/c7d2d8dbb5364c550e5bfb738860fc9bcc0ea424/glsl/acnet/acnet_f8b4.glsl) | 动漫图块和线条 | [MIT](../../../misc/licenses/acnet-mit.txt) |
| 3 | [CuNNy veryfast NVL](https://github.com/funnyplanter/CuNNy/blob/906031bb00c15dd6a6bbbaa21c0eb0b724ca8437/pretrained/veryfast-NVL.pickle) | 视觉小说插画及立绘 | [LGPL v3](../../../misc/licenses/cunny-lgpl.txt) |

## 处理流程

1. 检查单纹理、透明混合、实际放大倍率和图块边界。A4 和 A8 仍由字体路径处理。完整上传时记录内容哈希，任何后续局部修改都会让旧标识失效。
2. [缓存策略](../../../src/video_core/heuristics/cnn_atlas_policy.h)要求在不同帧看到同一张贴图后再安排推理。一个后台任务持有原始纹理副本，重新校验内容，只处理新遇到的图块。等待时继续方向重建。合批中如果有图块未就绪、越界或与已有图块重叠，整批保持原路径。
3. [模型实现](../../../src/video_core/texture_filters/gp_cnn.cpp)逐行计算，ARM64 使用 NEON。各卷积层都将边界限制在单个图块内。亮度和透明度分开重建，常量平面跳过推理。确认混合和纹理组合器使用直通透明度时，按透明度加权颜色。预乘混合或独立取色时单独插值 RGB，保留透明度为零处的有效颜色数据。
4. [图集缓存](../../../src/video_core/renderer_vulkan/vk_cnn_atlas.cpp)在渲染线程上传 2× 结果。软件顶点批次使用各自的采样范围，单图块使用归一化边界，正式和临时片段着色器都限制取样。4× 与 5× 由内部分辨率和方向重建继续放大。
5. 以内容、尺寸、格式、模型和透明度解释区分缓存。最多 16 张图集，常驻图集像素预算 32 MiB。保留最近一次成功上传的私有原图，最多 4 MiB，追加图块时仅在同一缓存槽和完整内容键匹配时复用。另有工作内存、上传暂存和等待 GPU 释放的图像。冷页 120 帧可回收。即时保存保留已校验的图集，设备重置或读档后清空，过期任务结果不会上传。图集只在本次运行中存在。
6. 同一批次的图块共用一次 Vulkan 暂存分配、复制和一对屏障。先检查整次绘制的图块边界与重叠，再按 8 MiB 预算选取缺失图块，单个超大图块可独占一次。尚未补齐时继续使用现有重建路径，已就绪的其他绘制可直接使用图集。

## 权重和回归

用上面两个固定版本的文件执行 `python tools/rf-plus/cnn/export_weights.py <目录>`。脚本在导出前校验文件哈希，并仅读取 CuNNy 文件中的数值数组。生成的 `gp_cnn_weights.inc` 随核心一起编译，运行时无需联网。

运行 `[video_core][scaling]` 测试检查两种预训练输出、透明颜色、图集命中、失效、边界、容量和重置。检查 Android 日志中相应模型的 `[UIHD] … bound`，这表示首次使用生成的图集。模式 13 本身只能确认方向重建着色器启用。菜单和性能比较流程见[画质指南](../GRAPHICS.md)。
