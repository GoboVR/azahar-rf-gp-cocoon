# Agent Guidelines

## GP 开发与验收

- 开工先核对 HEAD、目标标签、工作树和暂存区。GP 开发线为 `performance`，RF 基点以 [baseline.json](tools/rf-plus/baseline.json) 为准。保留已有修改，按问题划分差异和测试，尤其留意同一文件里的独立工作。
- 取证、实现、回归和复核各自给出可检查的结果。简单任务直接完成。需要多人协作时按当次授权分工，写入范围不重叠，复核者根据目标、待审差异和原始证据独立判断。
- **先写能推翻当前解释的对照。** 记录设备、构建、游戏版本、驱动、倍率、缓存和复现步骤。分开描述用户观察、自动测试与源码推断。若对照不支持假设，撤回本次无效试验，回到最早出现差异的阶段。证据不足时记录缺口，避免继续叠加补丁。
- **兼容性修复守住性能，性能优化守住兼容性。** 区分每帧开销与低频操作。按 [README](README.md) 的同场景方法比较冷暖缓存、长帧和峰值内存。没有可比实测时明确标为待验。临时探针随试验撤下，保留可复用回归用例。
- 改双屏、缓存或复制路径时，用《真女神转生 IV》战斗菜单对照上 5 倍下 4 倍与同倍率，分别检查整屏闪黑、背景、文字和帧时。提交次数正常仍需检查图层。读档异常先固定同一份副本，分开检查预检、恢复和退出，最近一次访存记录本身不能证明崩溃原因。
- 保护游戏、存档、备份和配置。普通版与 Solo 分目录测试。反馈协议改动同步核对预览、手动发送、旧报告重试、服务端兼容和 [隐私说明](PRIVACY.md)。默认使用本地合成数据。发布、部署和外发按当次授权执行。
- 交付写明改动范围、实际运行的检查、未测项和回退方法。原生代码变更后重新链接并核对 APK 内的核心。内部记录、私钥、日志和构建产物留在本地。交接只更新现状和下一项可执行验证，历史按需查阅。

## Heuristic & Policy Standard

Every new or modified runtime heuristic (renderer, rasterizer cache, PICA, Vulkan, timing/memory) **must** follow the Phase 2 policy-isolation standard established in `src/video_core/heuristics/` and `src/core/heuristics/`:

1. **Isolated pure-C++ policy class:**
   - Place renderer/cache heuristics in `src/video_core/heuristics/<name>_policy.h` (or `src/core/heuristics/`, `src/video_core/pica/<name>_policy.h`, `src/video_core/renderer_vulkan/vk_<name>_policy.h` when scoped to that subsystem) and add the header to its `CMakeLists.txt`.
   - Keep policy headers pure C++ with **no** Vulkan, OpenGL, `RasterizerCache`, or `PicaCore` dependencies so they compile and run headlessly in unit tests.
   - Keep callers (`PicaCore`, `RasterizerCache`, `RasterizerVulkan`, etc.) thin: extract inputs, delegate decisions to the policy, and act on its returned decision struct.

2. **Named `Thresholds` with provenance comments:**
   - Put all tuning constants inside a nested `struct Thresholds` as `static constexpr` `UPPER_SNAKE_CASE` members, each with a `///` provenance comment explaining why that bound exists.
   - Add the new policy file to `DEFAULT_PATHS` in `tools/threshold_census.py` and verify `python tools/threshold_census.py --missing-only` reports **0 without**.

3. **Bounded state & clean `Reset()` lifecycle:**
   - Bound all tables with an explicit cap and eviction rule (e.g. LRU) and expire address-keyed entries when VRAM can be reused across scenes.
   - Provide `Reset()` and wire it into reset / save-state-load paths (`RasterizerCache::ClearAll(!flush)`, `PicaCore::ResetHeuristics()`, etc.).
   - Prefer general structural signals over title-ID checks; include explicit opt-out guards (e.g. depth usage, screen-sized buffers, MSAA) where applicable.

4. **Headless unit tests:**
   - Add Catch2 unit tests in `src/tests/video_core/renderer_policies.cpp` (or `pica_policies.cpp` / `src/tests/core/`) covering positive detection, rejection guards, opt-out/expiry, capacity/LRU eviction, and `Reset()`.
   - Run the `[video_core]` (or relevant) test suite and confirm all assertions pass before finishing.

5. **Diagnostic switches:**
   - Do not add permanent legacy fallback switches; keep `python tools/switch_census.py` clean (`asked for nowhere: 0`).
