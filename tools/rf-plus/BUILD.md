# Android 构建与更新

GP 使用 `performance` 开发线。复现指定版本时先核对对应的 `gp-vX.Y.Z` 标签和 [baseline.json](baseline.json)。使用 PowerShell 7，在仓库根目录按顺序执行。为每次独立构建分配输出目录，避免混入旧核心。

## 1. 准备环境

使用 Git、JDK 17、Python 3、Android SDK Platform 37.0、Build Tools 35.0.0、NDK 27.3.13750724、CMake 3.30.3 和 Ninja。设置 `JAVA_HOME` 和 `ANDROID_HOME`，确保 Python 能通过 `python` 命令运行。Gradle Wrapper 使用 8.14.5。初次编译需要联网下载依赖。Windows 建议使用简短的工作路径。

```powershell
$ErrorActionPreference = 'Stop'
git submodule update --init --recursive --jobs 6
if ($LASTEXITCODE) { throw 'Submodule initialization failed' }
$root = (Get-Location).Path
$out = Join-Path $root ".gp-local/build/$(Get-Date -Format yyyyMMdd-HHmmss)"
New-Item -ItemType Directory -Path $out | Out-Null
$cfg = Get-Content -Raw tools/rf-plus/baseline.json | ConvertFrom-Json
$ndk = "$env:ANDROID_HOME/ndk/27.3.13750724"
$env:PATH = "$env:ANDROID_HOME/cmake/3.30.3/bin;$env:JAVA_HOME/bin;$env:PATH"
$vendor = Join-Path $root '.gp-local/vendor/upstream.apk'
if (!(Test-Path -LiteralPath $vendor -PathType Leaf) -or (Get-FileHash -LiteralPath $vendor).Hash -ne $cfg.upstreamSha256) {
    $vendor = "$out/upstream.apk"
    Invoke-WebRequest -Uri $cfg.upstreamApk -OutFile $vendor
}
python tools/rf-plus/prepare.py $vendor $out --sha256 $cfg.upstreamSha256
if ($LASTEXITCODE) { throw 'RF APK verification failed' }
```

脚本校验上游 APK 后提取驱动、着色器运行库、C++ 共享运行库和 Vulkan 验证层。模拟器核心由下方源码编译。

## 2. 编译 ARM64 原生库

```powershell
$flags = @(
  "-DGIT_TAG=$($cfg.releaseTag)",
  '-G', 'Ninja', '-S', $root, '-B', "$out/obj",
  "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake",
  '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-29',
  '-DCMAKE_BUILD_TYPE=Release', '-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON',
  '-DENABLE_QT=OFF', '-DENABLE_SDL2=OFF', '-DENABLE_GDBSTUB=OFF',
  '-DENABLE_OPENGL=OFF', '-DENABLE_TESTS=OFF', '-DENABLE_LTO=OFF',
  "-DPython3_EXECUTABLE=$((Get-Command python).Source)"
)
cmake @flags
if ($LASTEXITCODE) { throw 'CMake configuration failed' }
ninja -C "$out/obj" -j 8 citra-android hook_impl main_hook file_redirect_hook gsl_alloc_hook yuv_shared SPIRV-Tools-shared
if ($LASTEXITCODE) { throw 'Native build failed' }
$strip = "$ndk/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-strip.exe"
Get-ChildItem "$out/obj" -Recurse -File -Filter '*.so' | ForEach-Object {
    & $strip --strip-unneeded -o "$out/prebuilt/arm64-v8a/$($_.Name)" $_.FullName
    if ($LASTEXITCODE) { throw $_.Name }
}
```

## 3. 打包与签名

```powershell
$solo = $false  # Solo 改为 $true，分别使用对应的证书与密钥
$channel = if ($solo) { 'Solo' } else { 'Vanilla' }
$env:GIT_TAG_NAME = $cfg.versionName -replace '-vanilla$', ''
$env:GITHUB_ACTIONS = 'true'
Push-Location src/android
try {
    .\gradlew.bat :app:packageVanillaRelease "-PgpStandalone=$($solo.ToString().ToLowerInvariant())" "-PprebuiltCore=$out/prebuilt" "-PgpuDriver=$out/gpu.zip" "-PshaderRuntime=$out/runtime"
    if ($LASTEXITCODE) { throw 'Gradle failed' }
} finally { Pop-Location }
$apk = "$out/$channel-gradle.apk"
Copy-Item -LiteralPath "$root/src/android/app/build/outputs/apk/vanilla/release/app-vanilla-release.apk" -Destination $apk
$tools = "$env:ANDROID_HOME/build-tools/35.0.0"
& "$tools/aapt2.exe" dump badging $apk | Select-String '^package:|^native-code:'
```

### GP 签名分流

正式版按 [baseline.json](baseline.json) 核对包名、证书 SHA-256 和版本码。每次发布都要保持同渠道证书不变，版本码高于该渠道上一正式版。普通版沿用历史 AOSP 公开 testkey，证书不能单独证明发布者身份。Solo 使用独立签名。1.1.3 两包沿用各自的 1.1.2 证书，正式版版本码均为 34669504。

| 渠道 | applicationId | 证书 SHA-256 前 16 位 |
|---|---|---|
| 正式普通版 | `io.github.rfandango.azahar` | `a40da80a59d170ca` |
| 正式 Solo | `io.github.baruabee.azahar.gp` | `4256f3e3218b4fac` |
| RC 普通版 · Azahar GP RC | `io.github.rfandango.azahar.rc` | `6f685ff0ae94f2cf` |
| RC Solo · GP Solo RC | `io.github.baruabee.azahar.gp.rc` | `6f685ff0ae94f2cf` |

在 `app/build.gradle.kts` 中，`gpVersion` 包含 `-rcN` 时默认生成独立 RC，两个渠道追加固定的 `.rc` 包名后缀，沿用本机 RC1 测试证书，停用正式更新入口。打包使用项目的 `ANDROID_USER_HOME`。本机维护脚本按包名、版本和完整指纹校验，详见本地 `.gp-local/README.md`。

仅在明确制作覆盖候选包时传 `-PgpUpgradeCandidate=true`，保留正式包名和更新入口。此参数不会启用正式签名。签名前逐一核对包名、版本码与输入 APK 摘要，再用对应渠道的正式证书签名并复验。RC3 四包版本码为 34624500，RC4 独立测试包为 34625000，后续版本须递增。正式发布移除 `-rcN`，按两个正式渠道分别签名。

四个 GP 应用可以同时安装。RF 原版和 GP 普通覆盖包同包名，与 RF 共存请选 Solo 或独立 RC。RC2 支持共用存档目录，Solo 和独立 RC 首次复制原设置，后续分别保存。[共用范围与回归结果](tests/GP-1.1.2-RC2.md)。早期同包名 QA 包无法直接升级到独立 RC。

发布前仍须从原始 1.1.2 普通版和 Solo 分别直升同渠道的正式候选包，检查用户目录授权、设置、存档和预热后的性能。独立 RC 的共存测试不能代替这项验收。

### 其他分支自行签名

没有配置发布密钥时，Gradle 默认用调试签名。独立分支请自行保管长期发行密钥，将匹配证书和私钥保留在仓库外，通过本地环境变量 `PLUS_CERT`、`PLUS_KEY` 指向各自文件。以下通用示例仅供独立分支使用。

```powershell
$target = "$out/Azahar-RF-GP-$channel-arm64.apk"
& "$tools/apksigner.bat" sign --key $env:PLUS_KEY --cert $env:PLUS_CERT --out $target $apk
if ($LASTEXITCODE) { throw 'Signing failed' }
& "$tools/apksigner.bat" verify --verbose --print-certs $target
if ($LASTEXITCODE) { throw 'Signature verification failed' }
& "$tools/zipalign.exe" -c -P 16 4 $target
if ($LASTEXITCODE) { throw 'Alignment failed' }
Get-FileHash $target -Algorithm SHA256
```

检查证书 SHA-256 与记录一致，包名保持不变，版本号高于设备已安装版本。Gradle 按时间生成 versionCode，新构建的哈希会变化。不要在代码或 APK 中保存 GitHub 令牌。

## 4. 核对 RF 更新

新克隆可用 `git clone --recursive --branch performance https://github.com/BaruaBee/Azahar-RF-GP.git`。在已有工作区先核对本地修改、HEAD 与开发线。只想查询 RF 是否有更新，可运行 `pwsh -File tools/rf-plus/check-update.ps1`。需要对比代码时，确认 `origin` 指向 GP，`upstream` 指向 `https://github.com/rfandango/azahar-rf.git`。若缺少后者，用 `git remote add upstream https://github.com/rfandango/azahar-rf.git` 添加。

```powershell
$base = (Get-Content -Raw tools/rf-plus/baseline.json | ConvertFrom-Json).rf
git fetch origin --no-tags
if ($LASTEXITCODE) { throw 'Cannot fetch GP' }
git fetch upstream --no-tags
if ($LASTEXITCODE) { throw 'Cannot fetch RF' }
git merge-base --is-ancestor $base HEAD
if ($LASTEXITCODE) { throw 'Check the current GP checkout and its RF baseline' }
git merge-base --is-ancestor $base upstream/experimental
if ($LASTEXITCODE) { throw 'Inspect the upstream history before merging' }
git log --oneline --left-right HEAD...origin/performance
git log --oneline "$base..upstream/experimental"
git diff --stat $base upstream/experimental
```

`main` 保留 Compat2，`upstream-rf` 是早期对照。先检查开发线是否已合入目标提交，再核对 RF 发布提交和对应 APK 的摘要。上游分支尖端可能包含尚未发布的修改。需要集成时，从已核对的 GP 开发提交建立独立分支和干净工作树，保留 RF 提交历史。逐项检查文件加载、Android 设置、绘制规则及子模块。按实际变更同步依赖清单和 Gradle 配置，分开验证两种包型。

## 内置更新日志

普通版和 Solo 共用 [gp_changelog.xml](../../src/android/app/src/main/res/values/gp_changelog.xml)。每次发版将新条目放在 `gp_changelog` 数组首位，保留旧版本和项目起源。每条按版本号、标题、带分组的正文排列。版本号使用应用版本名中 `-gp-` 之前的部分，供页面识别当前版。同步同名[简体中文](../../src/android/app/src/main/res/values-b+zh+CN/gp_changelog.xml)与[繁体中文](../../src/android/app/src/main/res/values-b+zh+TW/gp_changelog.xml)资源。构建后在「选项 → 更新日志」检查当前版、历史条目和折叠状态。页面不需要访问更新服务器。

## GP 更新通道

发布 GP 1.1.3 并启用可选崩溃反馈时，两个 Gradle 构建任务均需显式添加 `-PgpReportUrl=https://azahar-gp-console.pages.dev/v1/report`。缺省只提供本地摘要。自行分发的分支请改用自己的服务。部署与回归说明见[崩溃反馈](../gp-reports/README.md)。

1.0.3 起，普通版和 Solo 都从 `BaruaBee/Azahar-RF-GP` 检查更新。上面的 RF 下载链接只供构建时提取依赖。正常构建得到普通版。Solo 使用相同的 Gradle 任务，增加 `-PgpStandalone=true`。分开保存两个任务的产物，Solo 用原有的独立密钥签名。检查两个包各自的包名、证书和递增的 versionCode。

GitHub 标签格式为 `gp-v1.1.3`，两个附件分别命名为 `Azahar-RF-GP-1.1.3-arm64.apk` 和 `Azahar-RF-GP-1.1.3-Solo-arm64.apk`。发布测试版时请勾选 GitHub 的 Pre-release。使用三段数字，可追加一个小写字母，排序示例为 `1.0.2 < 1.0.2a < 1.0.3`。应用的 versionName 在 `-gp-` 之前的部分须与标签版本一致。同版本重传不会再次提示更新。

发布前核对两份 APK 的 SHA-256。更新器默认从 GitHub API 读取最近 30 条发布记录，限流或网络异常时尝试公开发布页，按通道和包型过滤，要求 GitHub 提供对应附件的 SHA-256。未找到对应包时不会切换到另一种包型。下载后还会检查文件大小、摘要、包名、版本名、证书及内部版本号，最后交给 Android 安装器确认。
