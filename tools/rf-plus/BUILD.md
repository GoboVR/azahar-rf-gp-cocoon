# Android 构建与更新

请先选择 main（Compat2）或 performance（Azahar-RF-GP 优化版）并初始化子模块。[baseline.json](baseline.json) 记录了固定的上游版本、依赖 APK 摘要和构建版本名。使用 Windows PowerShell 7，在仓库根目录执行以下命令。构建目录放在仓库外。

## 1. 准备环境

使用 Git、JDK 17、Python 3、Android SDK Platform 37.0、Build Tools 35.0.0、NDK 27.3.13750724、CMake 3.30.3 和 Ninja。设置 `JAVA_HOME` 和 `ANDROID_HOME`，确保 Python 能通过 `python` 命令运行。Gradle Wrapper 使用 8.14.5。初次编译需要联网下载依赖。Windows 建议使用简短的工作路径。

```powershell
git submodule update --init --recursive --jobs 6
$ErrorActionPreference = 'Stop'
$root = (Get-Location).Path
$out = [IO.Path]::GetFullPath((Join-Path $root '../rf-plus-build'))
New-Item -ItemType Directory -Path $out -Force | Out-Null
$cfg = Get-Content -Raw tools/rf-plus/baseline.json | ConvertFrom-Json
$ndk = "$env:ANDROID_HOME/ndk/27.3.13750724"
$env:PATH = "$env:ANDROID_HOME/cmake/3.30.3/bin;$env:JAVA_HOME/bin;$env:PATH"
Invoke-WebRequest -Uri $cfg.upstreamApk -OutFile "$out/upstream.apk"
python tools/rf-plus/prepare.py "$out/upstream.apk" $out --sha256 $cfg.upstreamSha256
if ($LASTEXITCODE) { throw 'RF APK verification failed' }
```

脚本校验上游 APK 后提取驱动、着色器运行库、C++ 共享运行库和 Vulkan 验证层。模拟器核心由下方源码编译。

## 2. 编译 ARM64 原生库

```powershell
$flags = @(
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
$env:GIT_TAG_NAME = $cfg.versionName -replace '-vanilla$', ''
$env:GITHUB_ACTIONS = 'true'
Push-Location src/android
try {
    .\gradlew.bat :app:packageVanillaRelease "-PprebuiltCore=$out/prebuilt" "-PgpuDriver=$out/gpu.zip" "-PshaderRuntime=$out/runtime"
    if ($LASTEXITCODE) { throw 'Gradle failed' }
} finally { Pop-Location }
$apk = "$root/src/android/app/build/outputs/apk/vanilla/release/app-vanilla-release.apk"
$tools = "$env:ANDROID_HOME/build-tools/35.0.0"
& "$tools/aapt2.exe" dump badging $apk | Select-String '^package:|^native-code:'
```

没有配置发布密钥时，Gradle 默认用调试签名。要维护自己的长期发行版，请使用自己的签名密钥并妥善备份。现有测试包沿用 AOSP 公开 testkey，只用于兼容测试，不能证明发布者身份。将匹配证书和私钥保留在仓库外，通过本地环境变量 `PLUS_CERT`、`PLUS_KEY` 指向各自文件。使用 Android Build Tools 签名并核实结果。

```powershell
$target = "$out/Azahar-RF-GP-arm64.apk"
& "$tools/apksigner.bat" sign --key $env:PLUS_KEY --cert $env:PLUS_CERT --out $target $apk
if ($LASTEXITCODE) { throw 'Signing failed' }
& "$tools/apksigner.bat" verify --verbose --print-certs $target
if ($LASTEXITCODE) { throw 'Signature verification failed' }
& "$tools/zipalign.exe" -c -P 16 4 $target
if ($LASTEXITCODE) { throw 'Alignment failed' }
Get-FileHash $target -Algorithm SHA256
```

检查证书 SHA-256 与记录一致，包名保持不变，版本号高于设备已安装版本。Gradle 按时间生成 versionCode，新构建的哈希会变化。不要在代码或 APK 中保存 GitHub 令牌。

## 4. 同步 RF 和维护两个分支

克隆时使用 `git clone --recursive --branch performance https://github.com/BaruaBee/Azahar-RF-GP.git`。进入仓库后，首次配置上游可运行以下命令。已有 `upstream` 时先用 `git remote -v` 检查地址。

```powershell
git remote add upstream https://github.com/rfandango/azahar-rf.git
git fetch upstream --no-tags
git fetch origin --no-tags
git log --oneline origin/upstream-rf..upstream/experimental
git diff --stat origin/upstream-rf upstream/experimental
```

`upstream-rf` 记录已核对的原始 RF 提交。要引入更新，先确认上游提交、发行包及摘要，再从 `origin/main` 新建同步分支。将已核实的 RF 提交合并到该分支，保留原始提交历史。不要把 Plus 改动提交到 `upstream-rf`。

```powershell
$next = git rev-parse upstream/experimental
if ($LASTEXITCODE) { throw 'Cannot locate RF experimental' }
git merge-base --is-ancestor origin/upstream-rf $next
if ($LASTEXITCODE) { throw 'Inspect the upstream history before merging' }
git switch -c "sync-rf-$($next.Substring(0,9))" origin/main
if ($LASTEXITCODE) { throw 'Could not create sync branch' }
git merge --no-ff --no-commit $next
git status --short
```

逐项检查冲突，特别是 Plus 文件加载、Android 设置、绘制规则和子模块。完成合并后，更新 `tools/rf-plus/baseline.json` 和 `src/android/app/build.gradle.kts`，同步子模块并重建。上游没有新提交时无需合并。也可用 `pwsh -File tools/rf-plus/check-update.ps1` 只读检查 RF 是否有更新。

验证通过后把同步分支合入 `main`，并将 `upstream-rf` 快进到相应的 RF 原始提交。再从 `performance` 合并已验证的 `main`，保留 GP的版本名和设置，独立执行回归测试与实机验证。请勿把未验证的整个 GP 分支合回 `main`。

## GP 更新通道

发布 GP 1.1.0 并启用可选崩溃反馈时，两个 Gradle 构建任务均需显式添加 `-PgpReportUrl=https://azahar-gp-console.pages.dev/v1/report`。缺省只提供本地摘要。自行分发的分支请改用自己的服务。部署与回归说明见[崩溃反馈](../gp-reports/README.md)。

1.0.3 起，普通版和 Solo 都从 `BaruaBee/Azahar-RF-GP` 检查更新。上面的 RF 下载链接只供构建时提取依赖。正常构建得到普通版。Solo 使用相同的 Gradle 任务，增加 `-PgpStandalone=true`。分开保存两个任务的产物，Solo 用原有的独立密钥签名。检查两个包各自的包名、证书和递增的 versionCode。

GitHub 标签格式为 `gp-v1.1.0`，两个附件分别命名为 `Azahar-RF-GP-1.1.0-arm64.apk` 和 `Azahar-RF-GP-1.1.0-Solo-arm64.apk`。发布测试版时请勾选 GitHub 的 Pre-release。使用三段数字，可追加一个小写字母，排序示例为 `1.0.2 < 1.0.2a < 1.0.3`。应用的 versionName 在 `-gp-` 之前的部分须与标签版本一致。同版本重传不会再次提示更新。

发布前核对两份 APK 的 SHA-256。更新器默认从 GitHub API 读取最近 30 条发布记录，限流或网络异常时尝试公开发布页，按通道和包型过滤，要求 GitHub 提供对应附件的 SHA-256。未找到对应包时不会切换到另一种包型。下载后还会检查文件大小、摘要、包名、版本名、证书及内部版本号，最后交给 Android 安装器确认。
