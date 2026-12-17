# PerfLab 2 · Vulkan 内部性能测试

GP 1.1.0 Beta 11 起使用 PerfLab 2，分析工具同时兼容 PerfLab 1。保持生产包默认设置，另建带采集的测试包。只在本地分析，日志里会包含设备信息和路径，对外提供数据时优先使用汇总和 CSV。

## 构建

- 从源码构建 Android 时，在现有 Gradle 构建命令中增加 `-PgpPerfLab=true`。CMake 开关为 `-DGP_PERFLAB=ON`，默认关闭。作用于 video_core 和 citra_common。Gradle 会在内部包版本名加上 `-perflab2`。
- 使用预编译核心时，先用相同开关构建原生库，再给打包命令传入该库目录及 Gradle 开关。仅更改 APK 版本名不能打开监测。检查正常运行的 Vulkan 日志中是否有 `[PerfLab2]`。
- 关闭开关后重新构建正常包。不要把内部 APK 用于在线更新。内部版本把 Vulkan 管线和可转移着色器缓存放在用户目录的 `shaders/vulkan-perflab2`。正常包继续用 `shaders/vulkan`。

## 测试流程

1. 记录设备、程序和游戏版本、分辨率、CPU 和着色器 JIT、图形驱动、帧率限制、纹理滤镜、HD 字体档位。开启磁盘着色器缓存，关闭动态分辨率。保持所有轮次设置一致。
2. 游戏退出后，若之前已有实验缓存，先备份并改名保留实验目录。普通版缓存、系统驱动缓存和存档均无需清除。空缓存只指本次实验用的 GP Vulkan 文件缓存。
3. 从游戏列表冷启动游戏，在固定片段执行同一输入，停留相同时间并截图。用游戏菜单正常退出，等待日志刷新，在下一轮前保存 `log/azahar_log.txt`。用不同文件名保存每轮。之后保留实验缓存，重新启动进程并重复两轮。
4. 运行以下命令。标准库分析器不需要模拟器、ROM 或联网。

```sh
python tools/rf-plus/perflab.py --out results cold.txt warm.txt repeat.txt
python tools/rf-plus/tests/test_perflab.py
c++ -std=c++20 -pthread -DGP_PERFLAB=1 -Isrc tools/rf-plus/tests/PerfLabTest.cpp -o PerfLabTest
./PerfLabTest
python tools/rf-plus/tests/stability3.py stability3.cpp
c++ -std=c++20 -pthread stability3.cpp -o stability3
./stability3
python tools/rf-plus/tests/memory1.py memory1.cpp
c++ -std=c++20 -pthread -Isrc memory1.cpp -o memory1
./memory1
python tools/rf-plus/tests/memory2.py memory2.cpp
c++ -std=c++20 -pthread -Isrc memory2.cpp -o memory2
./memory2
```

每个文件只允许一次 renderer 会话。缺序、混入多轮、样本缺失或退出标记缺失时，默认停止分析。诊断异常退出可加 `--partial` 获取已完整写入的窗口，检查 `finished`、`dropped` 和 `intervals` 后再决定可用性。重复运行同一文件名会更新对应输出。

## 读数

- `summary.json` 按轮次汇总。CSV 每行是约一秒的窗口，最后一行允许不足一秒。时间统一为微秒，内存为字节，序号从 0 开始。每窗口最多保留 240 个换帧间隔，溢出计入 drop。第一帧没有前驱，故不生成间隔。
- `intervals_us` 是游戏上屏提交间的主机时间，包括限帧、转场、模拟负载和暂停。分位数用最近秩，超时计数为严格大于 16.7、33.3、50、100 毫秒。24 或 30 FPS 片段的正常间隔也会超过阈值，不能直接当作掉帧次数。
- `fs` 为片段着色器配置表，`pl` 为进入 GetPipeline 的请求。命中表示已经有条目，含预载或仍在构建的条目，不等于驱动磁盘命中率。连续使用当前管线时不会进入 GetPipeline。Beta 10 的 `pl_fast` 统计最近管线表直接返回的次数，已计入 `pl_hit`，分母为 `pl_hit + pl_miss`。没有该路径的基线按 0 统计。
- `glsl` 是 GLSL 编译器调用，`module` 是 Vulkan 着色器模块创建，包含缓存加载。直接生成 SPIR-V 不经过 GLSL。`frag` 记录运行时新片段着色器从开始生成到模块创建完成的耗时，不含排队。其他程序阶段没有单独的生成计时。
- `pipe` 记录成功的图形管线创建阶段，包括预热、命中的探测、部件链接或后台优化，不含前置等待。`wait` 记录绘制命令执行时 BuildNowOrWait 的实际用时，含当场构建。不同指标可能嵌套、跨窗口或多线程重叠，严禁相加推算掉帧。窗口按操作结束时点归类。
- `rss` 来自 Linux 进程 statm，包含共享页，读不到时为 -1。`pool` 为直接向 Vulkan 申请的图像池，预留包含等待释放的块。`vma` 为 VMA 各堆合计。used 是池内占用，reserved 是块容量。峰值为采样峰值，未覆盖驱动内部开销、独立分配和采样间突峰。和 RSS 可能重叠，不能相加作为总显存或总内存。
- 窗口记录与磁盘写入有成本，建议额外和同条件无采集包复核。MuMu 的主机 GPU、翻译层和 JIT 配置与实体掌机不同。

## Beta 11 的新增读数

- `upload_calls` 统计 Vulkan Upload 流缓冲区的映射次数。`upload_bytes` 是请求字节总量，`upload_max` 是单次最大请求，`upload_end` 是映射末端最高位置，包含对齐间隙。映射位置不能代表同时在用的内存。容量 `upload_capacity` 只在发生映射的窗口中采样。回绕、扩容、等待次数及等待微秒数分别为 `upload_wraps`、`upload_grows`、`upload_waits`、`upload_wait_us`。零等待只覆盖此缓冲区的对应等待路径。
- `*-long.csv` 来自 `[PerfLab2Frame]`，记录超过 100 ms 的模拟 VBlank 周期。首列是帧号，可以和窗口的 `last` 对照。上屏提交间隔与模拟周期有不同的起止点，两类超时次数可以不同。分析前先区分暂停、长间断和正常运行。前两个周期的时长保存在 `prev2_us`、`prev1_us`。
- `guest` 包含未细分的模拟线程开销，`off` 是未运行的时间估计，`schedule` 为调度延迟，`limiter` 包含限帧睡眠和超时。长间断时部分字段不可用。GPU 等待、编译和管线耗时可能嵌套，0 只说明对应计时点未记录到耗时。io 只统计模拟线程经过已插桩 IOFile 操作的调用次数、总耗时和最大耗时。它不覆盖全部 Android I/O。
- 建议同一游戏分别记录 5 倍冷缓存、相同场景热缓存、持续切换场景三种情况。测试缩小缓冲区时应同时对照等待、回绕、RSS、VMA 及上屏间隔，先在目标 ARM64 设备验证再调整默认值。

## Vulkan 图像空块复用

Android 在按原规则归还空块时，如果其余块的空间或对齐失败记录表明都无法接纳同规格请求，延迟归还队首的一块 64 MiB 空块，最多 3 秒。时间来自旧日志里约 2.34 秒一次的同规格申请。后续申请先尝试活动块，再复用尚未交给释放线程的空块。重新使用并再次变空后会重新判断。读档或重置会取消延迟。低内存设备原有的空闲块回收仍单独生效。

退出时的 Image memory 汇总中，with enough aggregate space 统计等待开始时总空闲字节足够的次数，可能包含对齐限制。empty blocks reused 计入按需和替代预分配的复用。验证时同时比较同场景的等待、长帧、峰值 PSS 和空闲后的内存变化。

## Beta 13 · Memory2

普通版和 Solo 隐藏 Memory1 设置，按 512 MiB 初始容量请求上传缓冲区。旧全局和游戏配置中的 `gp_upload_buffer_mib` 不再参与读取。底层容量转换、自动降档、扩容和采集测试保留。仅在实验构建时给 Android JNI 的 config.cpp 定义 `GP_MEMORY1_EXPERIMENT`，才会读取专用实验键 `gp_lab_upload_buffer_mib`。单独开启 PerfLab 不会改变容量。

Memory2 在 Android 报告物理内存不超过 4 GiB 时启用额外的空块回收。页数或页大小获取失败时仅保留原策略。后台线程仅在多块池上定期检查。最后一次扩容和目标块变空均已过去至少 12 秒，且虚拟分配器也确认该块为空时，才考虑回收。剩余空间至少 24 MiB，其中至少一段连续空闲区达到 16 MiB。一次回收一块，随后冷却 90 秒。回收后将最小预留量从 32 调到 16 MiB，保留按请求大小预留的逻辑，重新扩容后恢复原阈值。不驱逐纹理，不改变 GPU 完成条件或 VMA 的分配规则。

日志中的 `[Memory2]` 给出启用状态和实际释放的块。内部采集包另有 `[Memory2Pool]` 逐块记录占用、低内存设备上的连续空闲时间、等待次数和紧凑状态，`[Memory2VMA]` 记录不小于 4 MiB 的 VMA 纹理申请。比较实际释放、回收后再次增长、分配等待、RSS、PSS 和长帧。池的预留容量与进程驻留内存分开报告。

## Beta 12 · Memory1（历史测试包）

在图形设置的「Vulkan 纹理上传缓冲区」选择 512、256 或 128 MiB。默认及无效配置均使用 512 MiB。游戏单独配置优先，重启游戏后生效。`[Renderer]` 下的键为 `gp_upload_buffer_mib`。此项只影响 Vulkan 上传缓冲区初始申请，仍保留堆大小限制、申请失败降档和超大请求扩容。大纹理扩容会同步等待，且新旧分配可能短暂共存。

内部包的 `pending` 导出为 `upload_pending`，表示每个窗口映射时估算的最大待完成上传区间字节数。它包含本次请求、对齐空隙和已提交但尚未确认完成的区间。通过已有提交记录和最近一次已知 GPU 完成序号计算，不额外向驱动查询。该估计可能偏高，不能换算成可回收的进程内存。扩容时 `[Memory1] grow` 单列新旧分配的字节数之和。旧日志没有该指标时保留缺失。

对照测试每档重启进程，在同一缓存条件下轮换顺序。固定场景和输入，记录 Android 进程 PSS、RSS、交换量、VMA 分配、回绕、等待和 P95/P99。切勿把初始申请量差直接写作实测内存收益。
