# Azahar RF-GP Cocoon

![License: GPL-3.0](https://img.shields.io/badge/license-GPL--3.0-blue)
![Platform: Android](https://img.shields.io/badge/platform-Android-green)
![AI-assisted: Codebuff](https://img.shields.io/badge/AI--assisted-Codebuff-blue)
![Last commit](https://img.shields.io/github/last-commit/GoboVR/azahar-rf-gp-cocoon)

> [!WARNING]
> **AI-assisted.** This fork was set up by an AI coding assistant and only lightly reviewed by a human.
> Its code is [BaruaBee/Azahar-RF-GP](https://github.com/BaruaBee/Azahar-RF-GP) with a few changes that an
> automated script applies (package name, version name, update repository), plus the workflows that build,
> translate and release it. The release notes are translated by machine (DeepL) and can be wrong.
> Read the diff and test an update before you trust it with saves you care about.

Azahar RF-GP Cocoon is a personal, unofficial build of the Nintendo 3DS emulator for Android. It is
a GitHub fork of [BaruaBee/Azahar-RF-GP](https://github.com/BaruaBee/Azahar-RF-GP), which is
**Azahar-RF-GP** with one change that matters: the app uses **Azahar's own package name**, so the
[Cocoon](https://cocoon-shell.com) frontend sees it as **Azahar (New)** and can start your 3DS games with it.

It is not affiliated with BaruaBee, rfandango, the AzaharPlus project, the Azahar project or Nintendo.

## The 3DS emulator forks, and how they differ

| Project | Made by | What it is | What it adds |
|---|---|---|---|
| **Azahar** | azahar-emu | The main emulator, a fork of Citra | Nothing extra: the official app |
| **Azahar RF** | rfandango | An experimental Azahar for **Qualcomm Adreno** Android phones | Fast Adreno graphics (direct SPIR-V shaders, ARM64 shader JIT fix), a bundled Turnip driver, bundled per-game mods (60/120 FPS, 16:9, free camera, HD models), FPS badges, fast and safe save states |
| **Azahar Plus** | AzaharPlus | Azahar with extra features | All game file formats, system-file download, Android 9, no SSE4.2 needed, ZipPass (StreetPass by zip), built-in cheats, amiibo generation, CIA files in the game folder |
| **Azahar RF-GP** | BaruaBee | **This fork's base**: Azahar RF with some Azahar Plus features moved in | Azahar RF, plus AzaharPlus's file formats and system-file download page (`.z3ds`, by region), its own installer, safe instant saves, Vulkan fixes, draw compatibility switches |
| **Azahar RF-GP Cocoon** (this repository) | GoboVR | **Azahar-RF-GP with its own package name** | Azahar-RF-GP, with the package changed to Azahar's and the updater pointed at this repository |

Azahar-RF-GP is **not** a full merge of Azahar Plus. It takes the parts it needs (file formats and system
files) and leaves the rest out: no ZipPass, no amiibo generation, no built-in cheat list, no CIA files in
the game folder. Azahar Plus also does not have Azahar RF's Adreno work. (There is another fork named
"Azahar RF+" by DokiOnjouji. It is a different project: Azahar RF with encrypted games and per-game
fonts, and it does not have AzaharPlus features either.)

## What this fork changes in Azahar-RF-GP

Only four things. Everything else is upstream, unchanged.

1. **The package name.** `org.azahar_emu.azahar` instead of `io.github.rfandango.azahar`. That is
   Azahar's package, so Cocoon lists this app under its **Azahar (New)** entry.
2. **The version name.** The release workflow gives each build a version such as `1.0.3` or `1.0.3a`,
   tied to the Azahar-RF-GP version inside it.
3. **The update repository.** The in-app updater checks **this** repository instead of
   `BaruaBee/Azahar-RF-GP`. Azahar-RF-GP's APK has another package name and another signing key, so it
   cannot install over this app; the updater must find our own APK.
4. **The workflow files and this README.** They build, translate and publish the releases described below.

The changes are applied by [`cocoon/cocoon-apply.py`](cocoon/cocoon-apply.py). That script also stops the
build with an error if upstream changes a line it needs, so a broken patch never ships as a silent,
wrong APK.

## Install

1. **Uninstall Azahar first**, if it is installed. This build uses Azahar's package name but has its own
   signing key, so Android refuses to install it over the official app. Your user folder and saves stay
   on the device, in the shared user directory.
2. Install the APK from [Releases](../../releases).
3. Open **Cocoon**. It lists the app as **Azahar (New)** and starts your `.3ds`, `.cci`, `.cxi`, `.zcci`,
   `.3dsx`, `.cia` and bundle files with it.

The app's own name stays **Azahar-RF-GP**, as upstream calls it.

## Moving from Azahar or Azahar Plus

Azahar keeps its data in a **user folder** that you pick. The app does not keep it inside itself, so an
uninstall does not delete it. Move it like this:

1. **Find your user folder.** In Azahar or Azahar Plus: Settings → General → **Select User Folder**. Note
   the path.
2. **If the path is inside `Android/data/...`, copy it out first.** Android deletes
   `Android/data/<package>` when you uninstall the app. Copy the folder to a normal folder, for example
   `Download/azahar-user`. Use a file manager that can open `Android/data` (ZArchiver), or `adb pull`.
3. **Uninstall the old app.** This build has Azahar's package name and its own signing key, so Android
   will not install it over Azahar or over Azahar Plus. Only the **replace** variant of Azahar Plus
   (blue icon, "AzaharPlus") conflicts. The **coexist** variant ("+AzaharPlus+", red icon) can stay
   installed.
4. **Install this APK** from [Releases](../../releases).
5. **Pick the same user folder** on first start. Saves, system files, installed titles, per-game settings
   and shaders come back from the user folder.

What you keep from Azahar Plus: the system file download page (with the region choice) and the extra file
formats (`.z3ds`, `.cci`, `.cxi`, `.3dsx`, `.cia`/`.zcia` install). What this build does not have:
ZipPass, amiibo generation, the built-in cheat list, playing a CIA from the game folder without
installing it, and Android 9 support.

## Updates

- **In the app:** Settings → check for updates. The app looks at this repository's releases and installs
  the APK it finds. Every release is signed with the same key, so updates install over each other.
- **On the releases page:** each release is tagged `gp-v<version>` and carries
  `Azahar-RF-GP-<version>-arm64.apk` and `SHA256SUMS`.

### What a release contains

Each release note has:

- the **AI-assisted warning** at the top,
- a short list of what this fork changes,
- the upstream release notes **translated to English by DeepL**, under a clear
  *translated by machine* warning,
- the **original Chinese notes** from Azahar-RF-GP, as the reference.

If the DeepL key is missing or DeepL fails, the release still goes out, says that it was not translated,
and keeps the Chinese text.

### How the updates get here

One workflow (`.github/workflows/cocoon-sync.yml`) runs every 15 minutes, on a push to `performance`, and by hand. It:

1. **Syncs:** merges new commits of `BaruaBee/Azahar-RF-GP` (branch `performance`) into this repository
   and applies the Cocoon changes again. If the merge conflicts, it opens an issue and stops; nothing is
   pushed and no release is made.
2. **Builds:** builds the arm64 APK with the repository key and gives it the next version number.
3. **Publishes:** translates the notes, writes the release body and creates the release.

The version numbers follow upstream: upstream `1.0.4` after `1.0.3` gives `1.0.4`. A second build of the
same upstream version gets the next letter (`1.0.3a`, `1.0.3b`). The updater parses exactly this form.

## Repository secrets

The workflow needs four secrets in **Settings → Secrets and variables → Actions → Repository secrets**:

| Secret | What it is |
|---|---|
| `ANDROID_KEYSTORE_B64` | `base64 -w0` of the keystore file (JKS or PKCS#12) that signs every APK |
| `ANDROID_KEY_ALIAS` | The alias of the key inside that keystore |
| `ANDROID_KEYSTORE_PASS` | The password of the keystore. The key uses the same password |
| `DEEPL_API_KEY` | DeepL API key for the translation. A free key ends with `:fx` and uses the free endpoint |

Without the three Android secrets the build falls back to the debug key: it installs, but every build has
a different signature, so no update can install over an old one and the in-app updater cannot work.

Never commit the keystore or the keys to this repository.

## License

GPL-3.0, the same as Azahar, Azahar RF, Azahar RF-GP and Azahar Plus. This repository keeps the commit
history and the license files of Azahar-RF-GP. See `LICENSE.txt`.

Thanks to the Citra and Azahar authors, rfandango (Azahar RF), BaruaBee (Azahar RF-GP), the AzaharPlus
authors, and the DeepL translation service.
