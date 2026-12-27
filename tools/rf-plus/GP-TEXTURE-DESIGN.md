# GP 二维增强与纹理放大设计

**状态**　Android Vulkan 设计评审稿。现行用户设置见 [画质指南](GRAPHICS.md)。下文的组合模式和对照实验尚未实现。

## 设计决定

采用 PPSSPP 的职责划分，继续用 Azahar 的表面缓存。**缓存回答本次有哪些可用图像，绘制回答当前矩形应该绑定哪一份、如何采样。** 同一页可以先画菜单，再贴到三维物体上。只缓存能复用的像素和内容版本，每次绘制重新判断用途。

- PPSSPP 在[构建纹理时排除重复放大](https://github.com/hrydgard/ppsspp/blob/f98ce2a4b31335f301f8eef00516f6167f96ff59/GPU/Common/TextureCacheCommon.cpp#L3301-L3312)，再[按实际绑定结果选采样器](https://github.com/hrydgard/ppsspp/blob/f98ce2a4b31335f301f8eef00516f6167f96ff59/GPU/Common/TextureCacheCommon.cpp#L2457-L2471)。借用这两个决定的先后关系。其[矩形单轴 1∶1 判断](https://github.com/hrydgard/ppsspp/blob/f98ce2a4b31335f301f8eef00516f6167f96ff59/GPU/Common/SoftwareTransformCommon.cpp#L1080-L1111)仅用作采样提示，不能证明 3DS 上的物体属于 UI。
- Azahar 的[上传路径](https://github.com/azahar-emu/azahar/blob/9103e90217ea1ca7252dd03e2cc73d366fe0c91f/src/video_core/renderer_vulkan/vk_texture_runtime.cpp#L1000-L1013)会预先生成放大图。保留原有上传、缓存和读回路径。首版不增加纹理缓存、线程池、独立 GPU 队列、模型或菜单层级。

## 一次绘制怎样决定

| 步骤 | 负责位置 | 必须交给下一步的信息 |
|---|---|---|
| 解析有效配置 | [EnhancementPolicy](../../src/video_core/heuristics/enhancement_policy.h) 与 Android 配置层 | 基础采样、实际滤镜、字体、二维重建、隔离。保留用户保存值和单游戏覆盖语义 |
| 找可用资源 | [RasterizerCache](../../src/video_core/rasterizer_cache/rasterizer_cache.h) 与现有 Surface | 有效的原图 Base、已放大图 Scaled 或已替换的高清包图像，实际尺寸、内容版本和可用区域。三者不保证同时存在 |
| 验证绘制 | [PICA](../../src/video_core/pica/draw_facts.cpp) 与 [SpritePolicy](../../src/video_core/heuristics/sprite_policy.h) | 纹理单元、深度、混合、UV、矩形与批次边界。使用实际绘制目标的横纵倍率，保留现有多纹理、阴影、渲染目标和缩小采样限制 |
| 选择并绑定 | [Vulkan 光栅器](../../src/video_core/renderer_vulkan/vk_rasterizer.cpp) | 查询可用字形或图块，策略返回本次图像来源、采样方式和边界。由 Vulkan 统一设置尺寸、读依赖、采样器和着色器。资源未命中时按下表降级 |

沿用现有纯 C++ 策略决定取舍。策略只处理事实，内存读取、GPU 绑定、任务提交继续留在各自现有模块。一次绘制只有一个主要图像来源。允许为图集接缝额外读取原图，不允许把传统放大结果送入 AI 或字形重绘。

| 情况 | 本次绘制 | 防止误判的条件 |
|---|---|---|
| 已就绪的高清替换 | 优先使用替换图自己的尺寸和层级 | 跳过自动重建。等待或失败期间保留有效画面，切换后旧图集不得覆盖新图 |
| 普通采样档 0–4 | 沿用普通采样和所选传统滤镜 | 保留既有边缘回采。组合器占用第二绑定时，仅在原图有效且单元已确认时回退到原图单元 |
| GP 下已确认的 A4/A8 字库 | 重绘结果就绪时使用现有 4× 字形 | 识别失败按现有条件走边缘锐化或基础采样。透明遮罩并不必然是字库 |
| GP 下已验证的图标、立绘或彩色 UI | 根据用户配置选择重建方式。自动模式复用已有分类，所需图块全部就绪才绑定 2× 图集 | 冷帧使用原有边缘路径。批次中任一单元未就绪，不混用新旧坐标 |
| 三维物体、用途不确定、原图失效 | 使用本次合法的基础路径 | 不凭格式或地址决定整页用途。相同基础采样下，开关二维增强不应改变三维物体。用户显式强制线性仍有全局作用 |

局部写入后可以存在完整的 Base，但旧的整页哈希可能已失效。必须分别核验可采样原图与可重建内容。失效、同址重用、读档、游戏切换和高清包换图后拒绝过期结果。即时保存沿用现有保留规则。继续使用现有字体、图集与高清包各自的预算，不改 512 MiB 上传缓冲区。

## 首版边界与后续合用

首版保留第六档。选择 GP 仍暂停普通滤镜并保留保存值。当前在[取得纹理](../../src/video_core/rasterizer_cache/rasterizer_cache.h#L975)时就选倍率，在[上传](../../src/video_core/renderer_vulkan/vk_texture_runtime.cpp#L2501)时执行放大。[原图哈希](../../src/video_core/renderer_vulkan/vk_font_atlas.cpp#L344)排除已放大的表面，[绘制路径](../../src/video_core/renderer_vulkan/vk_rasterizer.cpp#L2165)也排除启用传统滤镜的 GP。只移除 Android 互斥会让用户以为两者都在运行。

后续只在用户主动选择时试验合用。复用现有滤镜控件，GP 与普通档的选择分开保存，GP 侧未设置时默认关闭。用户升级后不自动启用休眠的普通滤镜。组合模式按以下规则验收。

1. 同一张图集画菜单和三维模型时，已验证的二维单元直接从内容版本一致的原图生成，模型、未知遮罩及无法证明原图有效的绘制继续使用有效的传统放大结果。高清包优先。
2. 不能只解除 `IsScaled()` 限制。同步核对上传来源、PICA 候选、单图和批次的边界、真实图像尺寸以及临时替代着色器。原图回采、GPU 写入和客机读回必须保持一致。
3. 从原图分别生成两份结果仍可能浪费一次整页滤镜。先测放大后从未被使用的页数、处理时间和峰值显存。如果开销不可接受，再针对稳定且只用于采样的表面评估按需生成。此时优先参考 PPSSPP 的[超预算延期](https://github.com/hrydgard/ppsspp/blob/f98ce2a4b31335f301f8eef00516f6167f96ff59/GPU/Common/TextureCacheCommon.cpp#L3231-L3254)和[下次使用时重试](https://github.com/hrydgard/ppsspp/blob/f98ce2a4b31335f301f8eef00516f6167f96ff59/GPU/Common/TextureCacheCommon.cpp#L661-L675)。GPU 命令仍由现有调度器处理。

## 发布前的反例和对照

**迁移先于合用。** [JNI](../../src/android/app/src/main/jni/config.cpp#L254) 直接启动和 [Android 菜单](../../src/android/app/src/main/java/org/citra/citra_emu/features/settings/model/CitraSettings.kt#L18) 必须得到相同有效值。缺省、显式零和清除单游戏覆盖要分开验证。测试直接启动、先保存全局再启动、清除单游戏覆盖和重启四种顺序。

| 输入 | 目标行为 |
|---|---|
| 旧全局采样 0、旧手动增强等级 3、滤镜 0，游戏只覆盖滤镜 2 | 保留游戏滤镜 2，不能被旧全局自动转换出的第六档吞掉 |
| 用户明确选第六档，游戏仅保存普通滤镜 2 | 首版继续暂停滤镜 2，退回普通档可恢复 |
| 全局第六档，游戏显式选采样 0 和滤镜 2 | 游戏使用采样 0、滤镜 2，清除覆盖后恢复继承 |
| 旧全局采样 0、智能增强开启，游戏仅关闭旧智能增强 | 先保存全局后仍应恢复采样 0，避免把 GP 的基础采样 3 当成旧全局选择 |

旧手动推导与用户明确选择需保持可区分，尤其要防止[先保存全局](../../src/android/app/src/main/java/org/citra/citra_emu/features/settings/utils/SettingsFile.kt#L171)后丢失来源。实现前用上述输入固定两端一致的预期。

**第一项画质对照。** 固定同一 2× 成品图集，4× 和 5× 目标仍有 2× 与 2.5× 的显示放大需求。基线保留 [Edge 方向采样](../../src/video_core/shader/generator/glsl_fs_shader_gen.cpp#L1801)，只在图集命中且[坐标已换算](../../src/video_core/renderer_vulkan/vk_rasterizer.cpp#L2013)后对照有边界的线性采样。该对照不影响冷帧、字库或未命中图块。显式核对实际采样器，单图、批次、GLSL、可用的直接 SPIR-V 及临时着色器应取到同一单元。

以对齐的黑白直边为反例。在 2× 图集上取相邻两行相同的黑白阶跃，输出边界对齐到整像素。按现有着色器公式，边界两侧像素的归一化强度为 0 和 1，普通双线性在 4× 为 0.25 和 0.75，在 5× 为 0.30 和 0.70。该结果仅描述此构造，足以排除无条件改线性。若细线、透明边、滚动稳定性变差，或帧时无收益，保留原实现。

**实机验收。** 同场景对比普通、仅传统、仅 GP，组合原型可用后再加入第四组。固定基础采样，记录实际绑定图、重建次数、P95/P99 帧时、长帧和内存峰值，冷暖缓存分开。《大逆转裁判 1》检查对话文字和下屏接缝，《真女神转生 IV》战斗菜单对比上 5× 下 4× 与同倍率，核对背景、文字、闪黑和菜单重开。另测透明立绘、混用图集、高清包晚到、未完成任务中读档。宿主退出或缺少设备时单列未验项。
