# RF Plus 桌面回归测试

## GP 1.1.0 Beta 14 崩溃反馈回归

- 使用 JDK 17、Gradle 自带的 Kotlin 编译器和 kotlinx-serialization-json、core 依赖，将 CrashArchive.kt、CrashContext.kt、CrashReport.kt、CrashArchiveTest.kt 和 CrashReportTest.kt 一起编译。分别运行 org.citra.citra_emu.utils.CrashArchiveTestKt 与 org.citra.citra_emu.utils.CrashReportTestKt。
- 检查同游戏二次启动早退、旧版归档、可定位文件及顺序流的长日志、16 种以上错误、严重错误优先级、系统升级后的重试、损坏回执和归档轮换。补充检查 16 KiB 上限、长日志的启动信息、默认诊断详情、128 条时间线及去重、未知字段拒绝与旧摘要原样重试。测试不上传日志。
- 进入 tools/gp-reports 后运行 node test.mjs，验证相同时间戳下的分页、按编号查询、版本分组、清理和限额。模拟测试使用本机内存数据库。
- 设备检查使用独立测试目录。异常退出后核对摘要和构建号，取消后重新启动，确认不重复弹窗。线上验证使用虚构记录，验证完成后按同一编号删除并复查。

## GP 1.1.0 Beta 14 手柄输入回归

- 在仓库根目录运行 `python tools/rf-plus/tests/pad_host.py <Gradle 安装目录>`，用 JDK 17 和 Gradle 8.14.5 自带的 Kotlin 编译器验证多设备交错输入、锁定、连发、回调失效和配置导入。普通轴映射应通过“设备一按下、设备二回中、设备一松开”用例。两个设备同时按下同一个键时，最后一个松开才发送释放事件。
- 同一命令会将实际的 `GamepadEventHandler` 和 `StickDpadSwap` 与模拟 Android 事件、记录输出的 JNI 替身一起编译。在普通和增强配置下分别检查菜单清理、热键修饰键顺序、设备断连、事件取消、双摇杆回中、方向键互换和旧会话隔离。实体手柄的驱动事件顺序仍需上机验证。
- 运行 `python tools/rf-plus/tests/input_shutdown.py input_shutdown.cpp`，以 C++20 编译运行生成文件，启用断言和线程支持。测试从当前源码提取工厂访问和 JNI 手柄事件处理函数，使用模拟设备验证未初始化、停止、持有旧引用和并发重建。它不覆盖真实 Android 驱动行为。
- 设备回归时，让同一个游戏同时启用锁定和连发，分别从热键和游戏菜单退出，再启动游戏。检查进程是否存活、新游戏是否仍有旧输入，并验证切后台、断开手柄和两只手柄交错操作。

## GP 1.0.3 · Android ARM64

- 在仓库根目录运行 `python tools/rf-plus/tests/bundled_mods.py mods.cpp`，用 C++20 编译运行生成的文件，保留断言。测试从当前源码提取 MOD 匹配函数，用实际配置检查扩展头优先级、解压代码摘要匹配、变体和拒绝条件。
- 用 Kotlin/JVM 一起编译 `src/android/app/src/main/java/org/citra/citra_emu/features/updatechecker/GpReleases.kt` 与本目录的 `GpReleasesTest.kt`。编译和运行时包含 Kotlin 标准库、kotlinx-serialization-core-jvm 和 kotlinx-serialization-json-jvm。运行 `org.citra.citra_emu.features.updatechecker.GpReleasesTestKt`，检查版本排序、双包选择、预发布开关与异常数据。可选参数为仅含截至 gp-v1.0.2a 公开发布记录的 GitHub Releases JSON 数组文件。

## GP 1.0.2a · Android ARM64

在下方 Stability2 测试基础上增加会话切换和故障留档回归。启动编号在切换游戏时分配，迟到的停止请求必须与当前编号匹配。显示表面就绪、着色器进度、错误弹窗和退出回调均按会话判断。读档进入恢复阶段后若有致命错误，即使同时退出也要保留记录。

- 在仓库根目录运行 `python tools/rf-plus/tests/session_routing.py session_routing.cpp`，用 C++20 编译运行生成文件。该脚本提取当前 JNI 停止入口和核心循环判断，模拟旧页面迟到退出、正常取消及两种致命错误与停止重叠。
- 运行 `python tools/rf-plus/tests/launch_surfaces.py launch_surfaces.cpp`，用 C++20 编译并运行生成文件。模拟初始化停顿 5.5 秒，验证回调合并、窗口引用保留、发布期间替换、副屏消失和缺失主屏时取消。此测试使用模拟窗口，不覆盖真实驱动和 Android 系统调度。
- 用 C++20 运行 `LaunchControlTest.cpp`，覆盖 200 轮启动与取消竞争、200 轮迟到取消与替换启动竞争。
- 用 Kotlin/JVM 编译 Android 工程的 `utils/EmulationSession.kt`、`utils/SessionExit.kt` 和本目录的 `EmulationSessionTest.kt`。检查新页面创建显示表面前后、屏幕旋转期间、退出结果投递后的回调归属。
- 安卓真机仍需验证多次切换游戏、息屏恢复、错误弹窗期间切换、读档中退出及普通版和独立版各自的覆盖更新。

## Stability2 · GP 1.0.2 Android ARM64 测试包

- 先运行下文 Compat1 和 SaveFix1.2 的主机测试。Compat1 现在还会提取 Vulkan 设备索引验证及构造失败清理路径，检查设备列表为空、索引失效、设备创建失败、分配器回收和系统错误分类。
- 用 C++20 编译运行同目录的 `LaunchControlTest.cpp`，使用线程库。测试覆盖启动前取消、等待时取消、通知丢失、替换启动、200 次停止与启动并发及表面恢复。
- 用 Kotlin/JVM 将 Android 工程的 `utils/CrashArchive.kt`、`utils/CrashContext.kt`（含上文 JSON 依赖）、`utils/SessionExit.kt` 和本目录的 `SessionExitTest.kt` 一起编译运行。另运行原有 CrashArchiveTest。正常退出和常规加载错误不生成中断记录，致命读档失败归档后只关闭界面，避免重复弹窗。
- 真机重点检查启动时立即退出、锁屏后恢复、横竖屏切换、切换游戏后打开菜单、即时读档和再次启动。只用备份副本测试旧档。出现问题时从「主页 → 选项 → 分享日志文件」导出本次记录，分享前先检查隐私信息。主机测试无法替代真实驱动和系统内存压力测试。

## Installer 2.3 · GP 1.0.2 Android ARM64

- 主要面向 CIA 和用户目录位于同一张 TF 卡的场景。为避免依赖 Android 文档路径判断存储卷，所有经 Android 安装队列导入的本地普通游戏、更新和 DLC 在输入达到 2 MiB 时均启用分组。压缩容器、小文件和其他导入沿用单块传输。
- 每次先连续读取一组数据，再按原有的 1 MiB 块依次处理和写入。通常从 4 MiB 开始，读取一组少于 250 ms 时扩大，超过 500 ms 时减小，最高 8 MiB。分配失败会缩小缓冲区。没有并发写入，也没有额外的整包副本。程序按块轮询，约每 150 ms 查询一次取消状态，单次系统读写或同步仍可能阻塞。
- 多内容包在每次写入时顺序计算内容偏移。覆盖仍对完整暂存内容计算摘要并比对。大文件回读时向 Android 提示预读下一块，系统可忽略提示。涉及压缩或额外变换的输出继续走原读取流程。
- 暂存阶段逐文件同步，每个父目录统一同步一次。提交前可以取消，开始提交后停止只影响后续项目。备份和替换操作保留独立目录同步，普通存档、即时存档和扩展数据均不属于安装目标。覆盖成功后旧安装文件的 .bak 副本仍占空间，副本不含存档。

- 正式版会在提交锁内重新核对暂存文件、原路径和备份路径是否存在冲突。提交决定改名后若目录同步失败，保留恢复记录及备份，等待恢复流程处理。新增 4 个用例分别模拟归档冲突、备份冲突、暂存文件消失和提交记录同步失败。同步故障在测试副本中注入。
- 安装过程中请勿用其他应用编辑用户目录。路径和文件类型检查无法识别所有外部同名篡改。备份无法修复损坏的存储介质，也不包含用户进度。

### 实机测速

成功后可在模拟器常规日志搜索 `[Installer2.3]`。比较相同 CIA、相同卡、相同压缩设置和相同安装类型的记录。不要为比较速度卸载已有游戏。首次安装和覆盖安装分开统计，覆盖会多一次完整回读。

| 字段 | 含义 |
| --- | --- |
| replacing、bytes、buffer_KiB、groups | 是否替换、输入字节、缓冲容量、实际分组轮数 |
| read_ms、write_ms | 分组读取和处理写入的累计时间，包含各自的进度回调开销 |
| copy_ms | 复制阶段总时间，已含读写和关闭文件 |
| readback_ms、inspect_ms | 暂存回读及加载器检查时间 |
| sync_ms、publish_ms | 提交前同步和提交阶段时间 |
| transfer_to_commit_ms | 传输开始至提交决策写入的总时间，不含扫描、准备、后续归档和界面刷新 |

### 桌面验证

按下方命令运行同名测试。测试记录在 `installer23-results.txt`。256 MiB 的模拟输入在本次运行中分 33 轮读写，单块路径为 256 轮。这是应用层交替次数，无法据此推算实机提速百分比。94 个事务用例包含同步阶段取消、目录同步故障、备份恢复及中断重启，测试存档和扩展数据保持一致。测试使用临时文件及模拟文件接口，没有覆盖真实 TF 卡、Android 文件系统、真实游戏或硬件断电。

## Installer 2.2.1 · GP 1.0.2 Android ARM64 测试包

2.2 在完成复制后只读打开暂存文件并调用 `IOFile::Sync()`。其中的 `fflush` 在 [Android 16 Bionic](https://github.com/aosp-mirror/platform_bionic/blob/android-16.0.0_r1/libc/stdio/stdio.cpp#L1004-L1016) 遇到只读流时返回 EBADF，提交因此提前结束。2.2.1 用 `r+b` 打开已存在的暂存文件，不截断内容。保留文件同步、目录同步、取消、覆盖前回读、备份和恢复流程。安装结果分别报告读取、写入、同步、备份和改名错误。提交失败会在常规日志标记失败步骤。

在桌面执行 `recovery21.py`。测试使用实际事务代码和临时文件，文件接口模拟 Bionic 对只读刷新的拒绝。新增打开、关闭和目录同步失败用例。结果见 `installer221-results.txt`。桌面测试无法覆盖真实设备、真实 CIA、SD 卡或硬件断电。

## Installer 2.2 · GP 1.0.2 Android ARM64 测试包

在 GP 1.0.1 上对照 AzaharPlus 的本地安装代码（`d9e6c5cb0`）调整。主页的 CIA 安装器对本地游戏本体、更新和 DLC 默认使用 Plus 兼容策略。不用开启开关，单文件与文件夹队列相同。安装前重新选择文件，列表中已装同版本的项目需要手动勾选。

- 旧版本可能把多种验证失败统一显示为“拒绝替换”，首次安装也可能遇到。新版允许原始内容摘要、发行签名与汉化内容不一致。此模式不能证明文件来源或内容可靠，请只安装自己信任的文件。系统组件、网络安装和模拟系统内部请求的验证策略保持原样。
- 容器仍须可读取，标题、目标和预览清单必须一致。加密数据仍需要可用的解密条件。空间不足、文件截断、读取或写入失败、恢复记录冲突仍会中止。安装成功无法保证游戏能启动或与旧进度兼容。
- 首装不增加全量回读。覆盖时将实际写出的游戏内容与暂存文件回读结果比较，允许旧清单保留原始摘要。覆盖本体时仍检查主程序能否读取。额外回读只影响安装阶段。
- 提交前取消可丢弃本项暂存，提交开始后只停止后续项目。中断后由事务日志决定回滚或完成本次提交。覆盖成功后，旧内容、旧清单和被替换的票据保留在各自原目录，文件名追加 `.gp-<任务标识>-<序号>.bak`。每次覆盖都可能新增一组并占用空间。普通游戏存档和扩展数据不在安装事务目标中。
- 这些文件是原安装文件副本，不含游戏存档或即时存档，没有一键还原入口。请在升级前另行备份用户目录。切勿为重试安装而卸载原游戏、清空用户目录或删除正在恢复的临时文件。

### 桌面验证

运行 `installer22.py local.cpp` 后用 C++20 编译并链接 OpenSSL libcrypto。测试提取本地导入判断、Plus 初始化和回读函数，文件接口用测试替身。另执行 `recovery21.py`、`installer_test.py`、`stability1.py`、`InstallerTest.kt` 和 `worker21.py`，详见下方原有测试命令。原始记录见 `installer22-results.txt`。恢复测试使用独立的临时目录与真实文件重命名，未模拟硬件断电、安卓文件提供器和真实游戏。

## Compat1 · GP 1.0.1 Android ARM64

本版本接续 SaveFix1.2，保留图形后端、分辨率倍率、双遍绘制和存档设置。

- Vulkan 提交、同步、显示及图形管线出现已处理的致命错误时，记录首个故障，退出相关等待并尝试结束本局。单次等待超时仍会重试。故障退出不会自动写入即时存档，未保存的进度可能丢失。
- 按实际分配容量检查映射和提交。超出范围的加速绘制可回退到已有 CPU 路径，CPU 三角形列表可分批处理。上传和下载缓冲区按需扩容，延迟回读完成后在下次映射时释放旧缓冲区。扩容时新旧缓冲区可能同时占用内存。无法满足请求时会尝试结束本局。
- 在 Android 应用私有目录记录会话。正常退出清除标记。已识别的故障在退出时归档，其他中断在下次初始化日志前归档。每份包含版本、会话、游戏 ID 和最多 512 KiB 的日志末尾，只保留最近三份。进程被系统回收或强制停止也会留下中断标记。没有刷入磁盘的日志可能丢失。应用不会自动上传记录。
- 从主页设置选择「分享日志文件」，有记录时按时间选择。日志可能含游戏、设备信息和文件路径，分享前请检查。

### 桌面测试

发布前增加了交换链获取图像的返回值测试，覆盖成功、次优图像、显示过期、表面丢失、设备丢失与窗口关闭。内存测试增加了非一致性内存对齐和普通映射对照。

使用 Python 3 运行本目录的 `compat1.py compat.cpp`，按文件开头的命令编译运行 C++20 测试。用 Kotlin/JVM 同时编译 `CrashArchiveTest.kt` 与 Android 源码下的 `utils/CrashArchive.kt`、`utils/CrashContext.kt`（含上文 JSON 依赖），运行 `org.citra.citra_emu.utils.CrashArchiveTestKt`。在相同环境重跑 `perf3.py` 和 `savefix1.py`。输出见 `compat1-results.txt`。

C++ 用例提取实际代码段，使用模拟队列、缓冲区和绘制目标。日志测试使用本机临时文件。尚未用真实游戏、安卓存储提供方或 GPU 驱动注入故障。分批和 CPU 回退可能造成短时卡顿。正常场景帧率和峰值内存仍需实机对照。驱动内部崩溃、永久阻塞或系统杀进程仍可能中断应用。

## SaveFix1.2 · GP 1.0.1

### SaveFix1.2 修复与兼容性检查

- Android 存档菜单把无法读取的主档标成受保护的槽位。菜单选槽后，核心在开始序列化和最终替换前检查槽位。快速保存会在执行时记录目标并于替换前复核。目标消失、空槽被占用、文件头或末尾特征变化时中止。写入和读档共用 1 GiB 解压大小上限。
- 检查使用文件头、文件长度和末尾四字节。它不会完整解压旧档，也不能阻止其他应用在最后一次检查后同时改文件。请勿把运行中的即时存档目录交给同步软件并发写入。正常覆盖前请另行备份重要进度。
- 旧 3DS 和新 3DS 的内存布局不同。跨机型读档时，在关闭当前模拟系统前停止并提示切回原机型。在游戏启动流程里处理缺失的硬件参数、无效的内存模式、资源类别和缺失的文件系统服务。合法游戏继续走原来的启动流程。
- Vulkan 缓冲区分配失败重试前，按实际分配阶段解除映射、销毁缓冲区及释放显存，并遵守驱动的专用分配要求。Android 文件接口释放目录列表和路径查询的 JNI 字符串，减少重复获取构建类型。
- 未复现用户反馈的具体游戏闪退。Compat1 增加了对设备丢失和缓冲区分配失败的处理。没有更改全局渲染设置、GPU 驱动或强制切换后端。

### 即时存档使用与恢复

- 快速槽为 0，普通槽为 1～10。Android 在读档菜单保留旧版槽 11，禁止向它写入。快速键长按只触发一次，已有请求时新请求会提示未受理。
- 主档、`.gp-bak` 备份和 `.gp-prev` 恢复副本独立列出。菜单检查文件头、压缩标识、大小和尾部，读档时再校验内容。即使主档打不开，仍可手动选取可识别的副本。加载副本不会覆盖主档。确认进度正确后请另存到空槽，再用游戏自身的存档功能保存。
- 新档先写入同目录 `.gp-tmp`，同步、关闭并逐字节回读。支持原子替换的存储直接重命名。非原子存储先把主档移到空闲的备份位置，替换后再次比对，失败时尝试回滚。若主档存在且两个备份位置均被占用，则停止覆盖，请换槽。只在成功后清理本次操作产生的临时备份。已有备份会保留。正常覆盖不提供永久的上一版副本。
- 保留 256 字节 CST 头、序列化顺序和版本判断。支持旧版空版本字段、无校验和的单帧 Zstd 数据。无校验和的旧档仍有静默损坏风险。游戏更新、补丁、核心版本差异也可能阻止恢复。未修改游戏内存档格式。
- 预检在重建模拟系统前完成，拒绝截断、附加压缩帧、尾随数据和解压结果超过 1 GiB 的文件。若恢复已进入系统重建阶段且出现错误，将结束本局，避免继续运行不完整的状态。

### 开销和测试范围

存档直接压缩序列化数据，省去输出缓冲区预清零。读档保留两遍解压，第一遍进行预检。压缩数据不超过 8 MiB 时临时保留并复用该数据，更大的文件分块读两遍。8 MiB 是额外压缩缓存的上限。Android 只查询当前游戏的 36 个候选路径，含旧槽和副本。占用的槽位需要额外读取文件尾。正常游戏循环没有增加逐帧文件检查。

此前 SaveFix1.1 的 Windows 桌面压缩测试使用两组 96 MiB 合成数据，开头分别为 2 和 12 MiB 伪随机字节，其余填零。两种压缩函数交替运行，预热一轮后各测 9 次。中位耗时分别从 34.68 降至 19.27 ms，从 36.79 降至 21.89 ms，输出逐字节一致。这里只测压缩函数，未计入序列化、写盘、回读和游戏恢复时间。真实掌机的完整耗时、旧游戏档和帧率仍需实测。

### 桌面回归

使用 Visual Studio x64 开发者命令行，在仓库根目录运行。设置 ZSTD 指向本机含 include、lib 和 bin 的安装目录。启用断言，按本机文件名选择 zstd.lib 或 libzstd.lib。

~~~bat
python tools/rf-plus/tests/savefix1.py savefix11.cpp
python tools/rf-plus/tests/bench_savefix11.py savefix11.cpp
set "PATH=%ZSTD%\bin;%PATH%"
cl /nologo /std:c++20 /O2 /EHsc /utf-8 /DFMT_HEADER_ONLY /Iexternals\fmt\include /I"%ZSTD%\include" savefix11.cpp /link /LIBPATH:"%ZSTD%\lib" zstd.lib
savefix11.exe
cl /nologo /std:c++20 /O2 /EHsc /utf-8 /DFMT_HEADER_ONLY /Iexternals\fmt\include /I"%ZSTD%\include" bench11.cpp /link /LIBPATH:"%ZSTD%\lib" zstd.lib
bench11.exe
python tools/rf-plus/tests/perf3.py perf3.cpp
cl /nologo /std:c++20 /O2 /EHsc /utf-8 perf3.cpp
perf3.exe
~~~

测试提取核心代码，使用模拟文件系统和真实 Zstd，覆盖槽位边界、游戏与录像隔离、旧档头、损坏数据、同槽覆盖、改名失败、中断、回滚和遗留备份。结果见 [savefix1-results.txt](savefix1-results.txt)。Vulkan 清理测试使用模拟对象。没有运行 Android 文件提供器、真实 GPU 驱动或模拟器游戏。

### 实机复测

先备份用户目录并在游戏内保存。用副本测试 GP 1.0.0、SaveFix1 和旧槽 11，读档后检查剧情进度、声音与画面。另存新槽后重启读回，再测试快速键、连续读档和息屏恢复。故障模拟仅使用可丢弃的副本。出现问题时附设备型号、游戏与存档版本、槽位、日志中的 `[SaveFix1]` 及 `LoadState phases`。

## Stability1

沿用下方的 Installer 2.1、Perf2.1 和 Perf3 测试命令。当前 recovery21.py 包括内容目录暂时缺失、恢复失败时按标题隔离及损坏日志拒绝放行的检查。worker21.py 另测线程互斥、停止时补记回执和关联项目跳过。cache21.cpp 增加文件尾部损坏隔离、记录数与长度不符、隔离失败及重建后写入的测试。

在仓库根目录用 Visual Studio x64 开发者命令行运行以下补充测试。保留断言。测试提取 Android 的卸载与清理函数，模拟文件系统和卸载后端。没有连接掌机。

~~~bat
python tools/rf-plus/tests/stability1.py stability1.cpp
cl /std:c++20 /EHsc /utf-8 /O2 /Iexternals\fmt\include stability1.cpp
stability1.exe
~~~

结果见 stability1-results.txt。旧版未开始的队列缺少清单指纹，需要重新扫描确认。实机回归请使用有独立备份的测试目录，覆盖同一游戏时检查停止、强制退出后的恢复、未完成回执、DLC 候选选择以及其他游戏缓存是否保持不变。

## Installer 2.1

在仓库根目录打开 Visual Studio x64 开发者命令提示符，使用 Python 3、Kotlin/JVM 和 C++20。编译时保留断言。

~~~bat
kotlinc src/android/app/src/main/java/org/citra/citra_emu/utils/CiaPlan.kt tools/rf-plus/tests/InstallerTest.kt -include-runtime -d installer-tests.jar
java -jar installer-tests.jar
python tools/rf-plus/tests/installer_test.py installer_test.cpp
cl /std:c++20 /EHsc /O2 /utf-8 installer_test.cpp
installer_test.exe
python tools/rf-plus/tests/recovery21.py
python tools/rf-plus/tests/worker21.py WorkerCheck.kt
kotlinc WorkerCheck.kt -include-runtime -d worker-tests.jar
java -jar worker-tests.jar
~~~

恢复测试编译原生事务头文件，在独立目录中创建模拟标题文件、存档及扩展数据，按文件重命名顺序中断进程，重启另一个进程检查恢复、重复恢复和重试。使用真实桌面文件和重命名，平台同步接口使用测试替身，未模拟物理断电造成的设备缓存丢失。队列测试提取生产代码中的停止、提交、重试、回执和排队逻辑，模拟安卓服务与文件安装。传输测试使用模拟读写。

实机回归请在单独备份的用户目录中进行。先安装可验证的本体和更新，建立游戏内存档，再测试覆盖中取消、提交阶段停止后续项目、锁屏安装和回到前台。核对安装记录、游戏版本、存档读取以及是否出现残留文件。请保留原始备份。

## Perf3

在仓库根目录用 Python 3 生成测试文件，在 Visual Studio x64 开发者命令提示符中执行以下命令。保留断言。

```bat
python tools/rf-plus/tests/perf3.py "%TEMP%\perf3_test.cpp"
cl /std:c++20 /O2 /EHsc /utf-8 /Fo"%TEMP%\perf3_test.obj" /Fe"%TEMP%\perf3_test.exe" "%TEMP%\perf3_test.cpp"
"%TEMP%\perf3_test.exe"
```

脚本从当前源码提取任务领取、完成通知、着色器等待、缓冲区记录和帧统计逻辑。线程竞争测试要求片元着色器只能编译一次。缓冲区测试用固定种子的随机操作，对比 Perf2.1 逐条等待模型和 Perf3 每次映射所需的提交进度。帧间隔测试覆盖分位数、50 毫秒边界、暂停和窗口长度。测试使用模拟调度器，不调用真实 Vulkan 驱动。调用次数包含对已经完成的提交进行检查的次数，不能换算为设备加速比例。

## Perf2.1

这两个独立 C++ 测试程序包含 Perf1 和 Perf2.1 的相关代码片段。请在有 RF Plus 源码和子模块的机器上，从 Visual Studio 2022 x64 Native Tools 命令行进入本目录。RF 指向项目根目录，ZSTD 指向含 include、lib 和 bin 的 Zstd 安装目录。启用断言，使用 C++20。

```bat
set "PATH=%ZSTD%\bin;%PATH%"
cl.exe /nologo /std:c++20 /O2 /utf-8 /EHsc /I"%RF%\src" /I"%RF%\externals\xxHash" /I"%ZSTD%\include" cache21.cpp /link /LIBPATH:"%ZSTD%\lib" libzstd.lib
cache21.exe
cl.exe /nologo /std:c++20 /O2 /utf-8 /EHsc /I"%RF%\externals\boost" gpu21.cpp
gpu21.exe
```

cache21 使用真实 Zstd 和 XXH3，文件系统和工作队列由测试代码模拟。测试覆盖中途短读、缓存损坏、短写、同步或重命名失败、备份回滚与恢复、跨读取窗口的替换和后续追加。文件写入调用次数为集中排队时的模拟值。gpu21 使用模拟时序、容器和驱动返回值测试纹理回收、并发申请、低内存回退和已有内存块的复用。测试没有连接 Android 掌机。

当前结果来自桌面模拟测试。实机对照建议固定设备、驱动、倍率和测试场景，分别记录首次进入、再次进入及切后台恢复后的帧耗时与峰值内存。

## GP 1.1.0 Beta15 回归

- 从仓库根目录运行 `python tools/rf-plus/tests/pad_host.py <Gradle安装目录>`。快捷键测试用记录调用的 JNI 替身，检查跨设备按键、同一按键与摇杆方向共用、修饰键提前松开和拔出设备。不会写入实际存档。
- 运行 `python tools/rf-plus/tests/driver_cache_header.py header_check.cpp`，使用 C++20 编译生成文件并加入 `externals/vulkan-headers/include` 头文件目录。运行测试程序，校验预读和完整载荷的长度边界。无需连接 GPU。
- 运行 Kotlin 的 `CrashReportTest.kt`，并在 `tools/gp-reports` 下执行 `node test.mjs`，覆盖两端的倍率格式及无效值。
- `python tools/rf-plus/tests/font_host.py <Gradle安装目录>` 在临时目录模拟 NAND 字库，覆盖固定地区、自动回退、文件损坏以及切换游戏和数据目录。此测试替代 Android 文件接口与原生校验，不检查实际字形。
