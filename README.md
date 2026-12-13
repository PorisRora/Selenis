<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/logo-dark.svg">
    <img src="./docs/brand/logo-light.svg" alt="Selenis" width="340">
  </picture>
  <p><strong>独立 C++17 / Lua 视觉小说运行时与 Android ARM64 原生播放器</strong></p>
  <p>
    <a href="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml"><img src="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml/badge.svg" alt="Selenis Linux CI"></a>
    <a href="https://github.com/PorisRora/Selenis/releases/latest"><img src="https://img.shields.io/github/v/release/PorisRora/Selenis?color=557D85" alt="Latest Release"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="License: GPL-3.0-or-later"></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-00599C.svg" alt="C++17">
    <img src="https://img.shields.io/badge/Android-ARM64%20API%2028%2B-3DDC84.svg" alt="Android ARM64 API 28+">
  </p>
</div>

---

**Selenis（素月）** 是一款在 Android 上运行 Artemis 视觉小说的播放器，也是一个可嵌入其他启动器的 C++17 / Lua 运行时。安装包内含 [Serica（轻绡）](https://github.com/PorisRora/Serica)，需要 E-mote 动态立绘时会自动加载。请自备游戏文件。

**[下载 Android ARM64 版 v0.1.3](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/Selenis-player-arm64.apk)** · [更新说明与全部附件](https://github.com/PorisRora/Selenis/releases/tag/v0.1.3) · [SHA-256 校验和](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/SHA256SUMS.txt) · [接入自己的启动器](docs/ANDROID_HOST_INTEGRATION.md)

支持 Android 9 及以上的 64 位 ARM 设备。已安装 GitHub 正式版 v0.1.2 的用户可以直接覆盖升级。如果系统提示签名冲突，请保留原应用，先从「存档管理」导出隔离存档。

## v0.1.3 改进

- **打开游戏。** 遇到只能顺序读取分卷的文件提供器，启动台会显示所需空间，确认后再准备副本。体检会指出阻止启动的配置项。
- **切回播放器。** 修复加载期间退出或切到后台时的资源释放问题，避免旧的画面销毁通知影响刚恢复的画面。
- **管理存档。** 导入前列出可能覆盖的剧情、全局进度和设置。导出后逐个读回核对，剧情槽已写入但全局数据写入失败时会单独提示。
- **阅读和切页。** 减少静置时反复检查文字和动画的工作，设置页创建多组按钮时复用已经核对过的图层顺序。两组对白样本的静置渲染线程 CPU 占用相对下降约 **15%–19%**，详见[实测数据](#本版性能对照)。
- **动态立绘。** 修正 `Step`、`Skip` 当帧读取缩放、旋转和颜色时与画面不同步的问题，改进时间轴查询和淡出权重。

## 开始游戏

1. 在启动台点「选择游戏文件夹」，授权访问游戏根目录。保留原目录结构，分卷与主包放在一起。
2. 等待检查完成。若出现「准备分卷」，先确认剩余空间。检查通过后点「进入游戏」。
3. 建议先用隔离模式，播放器将进度写入自己的存档目录。需要与原播放器共用进度时，先备份，再选择官核模式。该模式会直接读写游戏根目录，需要本机可写路径和相应存储权限。

### 文件夹授权与分卷

能随机读取的分卷可直接打开。仅支持顺序读取时，播放器会在应用私有目录准备必要分卷。若提供方没有报告大小或修改时间，启动时可能需要重新读取。将游戏移出游戏库后，可以选择清理本地资源缓存。此操作保留原游戏和存档。

### 备份和导入存档

退出游戏后再操作存档。导入时会列出将被替换的同名文件，包括没有剧情槽时仍可能存在的全局进度和设置。若文件不完整、压缩校验失败或确认后出现新冲突，导入会中止。

手动导入依次检查根目录、`save/`、`savedata/`，优先选取含剧情槽的目录。若都没有剧情槽，则选取首个含全局或系统档的目录。确认框会显示来源。播放器不会跨目录拼接存档，也不会改变官核模式的写入位置。

导出到空文件夹时直接写入。若所选文件夹已有内容，启动台会另建 `Selenis-…` 备份文件夹。恢复时请选择实际存放 `.dat` 的文件夹。若游戏内提示剧情已保存但全局进度或设置保存失败，请保留当前会话，检查剩余空间和目录权限后再保存。

## Android 启动台预览

> 截图使用空游戏库与示例目录，不含商业游戏内容。

| 松夜深色横屏（空库） | 素白浅色横屏 |
| :---: | :---: |
| ![松夜深色横屏](docs/screenshots/launcher-dark.png) | ![素白浅色横屏](docs/screenshots/launcher-light.png) |
| **双存档模式设置弹窗** | **竖屏适配** |
| ![双存档模式设置弹窗](docs/screenshots/settings.png) | <img src="docs/screenshots/launcher-portrait.png" alt="竖屏适配" width="240"> |

---

## 本版性能对照

在 MuMu Android 15、60 Hz 下，用同一套 Java 宿主、同一版 Serica 和相同存档交替测试，仅更换 Selenis 内核。静置测试每组每版各 4 次，每次 30 秒，记录渲染线程占用单个 CPU 核心的比例。

| 场景 | v0.1.2 内核 | v0.1.3 内核 |
| --- | ---: | ---: |
| 样本 A · 进入正文后静置 | 10.38% | 8.82% |
| 样本 A · 从设置返回后静置 | 11.05% | 9.17% |
| 样本 B · 进入正文后静置 | 11.52% | 9.73% |
| 样本 B · 从设置返回后静置 | 12.75% | 10.38% |
| 设置页反复切换 · 每次最长呈现间隔的中位数 | 66.7 ms | 58.3 ms |
| 设置页反复切换 · 同一指标的 P95 | 83.3 ms | 83.3 ms |
| 连续点击 45 次推进对白 · 活动段平均帧率 | 59.355 FPS | 59.347 FPS |

切页每版各测 48 次，记录屏幕相邻两次呈现之间的最长间隔。点击到新页面可见的耗时另需计量，首开也没有观察到稳定提速。对白每版两轮，帧率基本持平。以上数据只用于比较内核，无法据此估算手机续航或温升。

<details>
<summary>历史对照 · Selenis 与官方 Android ARM64 核心</summary>

以下为以往不同阶段在同机 Android 15、60 Hz 模拟环境中各自配对取得的数据，保留作参考。v0.1.3 的变化请看上表。

| 同机历史样本 | Selenis | 官方核心 |
| --- | ---: | ---: |
| 4K 过场切换及返回标题 · 最长呈现间隔 | 141.7 ms | 366.7 ms |
| 高分辨率演职员表 · 最长呈现间隔 | 241.7 ms | 583.3 ms |
| 长演出结局 · 每 900 ms 推进一步时的最长间隔 | 225.0 ms | 316.7 ms |
| 设置页 A · 首开 / 再开 | 133.3 / 50.0 ms | 150.0 / 116.7 ms |
| 设置页 B · 首开 / 再开 | 108.3 / 58.3 ms | 116.7 / 83.3 ms |
| 复杂存读档界面打开 · 中位数 | 100.0 ms | 100.0 ms |
| 连续 45 步对白 · 每 900 ms 推进一步 | 59.30 FPS | 59.55 FPS |
| 图层 Theora 视频 · 稳态帧率 | 60.0 FPS | 60.0 FPS |
| 图层 Theora 视频 · 开片峰值，冷 / 暖 | 108.3 / 50.0 ms | 33.3 / 33.3 ms |
| 对白静置 · 进程 CPU 占单核比例 | 14.4%–17.4% | 4.9%–13.8% |
| 重场景读档至可操作 | 1.50–3.57 s | 1.40–3.19 s |

历史版本的另外两组内部对照中，存档缩略图缩放从 60.2–61.7 ms 降到 13.9–16.6 ms，存档压缩从 16.2–17.8 ms 降到 1.2–1.4 ms。相同画面的提交率从约 59 Hz 降到约 8 Hz。这里的进程 CPU 包含多个线程，与本版表格中的单个渲染线程不可直接比较。

</details>

## 宿主集成和源码

| 用途 | 下载与说明 |
| --- | --- |
| 集成 Android 播放器 | [jniLibs 开发包](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/selenis-v0.1.3-android-arm64-jniLibs.zip) 包含 9 个 ARM64 动态库、7 份宿主 Java 源文件、R8 保留规则、38 份许可声明及校验清单。升级时一并更新 `HostWarning.java`。 |
| 复现随包立绘库 | 在 [Serica v0.1.1 源码](https://github.com/PorisRora/Serica/tree/cfa8d385816a5d7083efbc37df7ed28a72539298) 上应用 [Serica-player-fixes.patch](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/Serica-player-fixes.patch)。[来源清单](android/assets/notices/sources.json) 记录了基准提交与补丁哈希。 |
| 重编随包依赖 | [对应源码与构建脚本](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/selenis-v0.1.3-lgpl-corresponding-source.zip) 包含 FFmpeg 6.1.1、GNU libiconv 1.17 和 libdeflate 1.27。 |

本版保留 14 个 JNI 入口。自定义启动器可指定动态库目录或逐库覆盖路径，使用 `SelenisHost.inspect` 体检游戏。宿主若自己管理存档传输，请按 [Android 宿主集成指南](docs/ANDROID_HOST_INTEGRATION.md) 处理与游戏会话的互斥。

## 技术架构

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/architecture-dark.svg">
    <img src="./docs/brand/architecture-light.svg" alt="Selenis 引擎全栈架构" width="100%">
  </picture>
</p>

- **场景与输入**。图层树分别维护 `CURRENT` 和 `NEXT`，按脚本顺序发布变化。支持属性补间、规则图遮罩转场和 `debugSkip` 回看重建。
- **渲染**。使用 `glslang`、`SPIRV-Tools` 和 `SPIRV-Cross` 将 HLSL 特效转译为 OpenGL ES 2.0 / 3.0 使用的 GLSL，保留 CPU 参考渲染器用于像素对照。
- **图片、文字与影片**。使用 libdeflate 加速 PNG 解压，libjpeg-turbo 解码 JPEG，FreeType 处理文字与注音。FFmpeg 用于图层影片和全屏视频的软解回退。
- **可选的 E-mote 支持**。Android 宿主在需要时加载 `libserica.so` 并校验 ABI。纯 2D 游戏无需加载该库。主引擎和立绘库均采用 GPL-3.0-or-later。
- **Android 诊断**。调试面板显示提交帧率、P95、最长单帧耗时与原生堆占用。对白停住时，播放器会跳过相同画面的重复提交，面板显示的低提交率不代表动画掉帧。

## 桌面构建（Linux / Windows）

需要 CMake 3.20+、C++17 编译器、线程库和 Iconv。根据启用的功能准备 EGL/GLES、FreeType、libjpeg-turbo、FFmpeg、glslang、SPIRV-Tools 和 SPIRV-Cross。

```sh
# 1. 构建并安装 Serica（可选，不用 E-mote 可省略并在下一步设 -DSELENIS_WITH_SERICA=OFF）
cmake -S ../Serica -B build-serica -DCMAKE_BUILD_TYPE=Release -DSERICA_GLES=ON -DCMAKE_INSTALL_PREFIX=dist-serica
cmake --build build-serica --parallel
cmake --install build-serica

# 2. 构建 Selenis
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DSELENIS_WITH_SERICA=ON -DSerica_DIR="$PWD/dist-serica/lib/cmake/Serica" \
  -DSELENIS_GLES_RENDERER=ON -DSELENIS_FREETYPE=ON -DSELENIS_JPEG=ON \
  -DSELENIS_VIDEO_FFMPEG=ON -DSELENIS_HLSL=ON -DSELENIS_PNG_LIBDEFLATE=ON
cmake --build build --config Release --parallel
```

构建产物包括 `selenis` 命令行宿主与 `selenis_debug_host`。若使用 `-DSELENIS_WITH_SERICA=OFF`，引擎可完全独立构建并向脚本报告 `is_emote=0`。

---

## Android ARM64 构建与打包

Android 原生库使用 CMake 3.22+ 和 NDK r28，目标平台为 API 28，使用 `c++_shared`。下面只列主要构建选项。请先准备对应架构的第三方开发库、Android SDK、JDK 和 Python 3.11+。构建随包 Serica 时，在干净的 v0.1.1 源码上应用上文所列补丁。

```sh
# 1. 构建并安装共享库版 libserica.so（含 GLES）
cmake -S ../Serica -B build-android-serica -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=28 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" \
  -DSERICA_GLES=ON -DSERICA_THIN_LTO=ON -DCMAKE_INSTALL_PREFIX=dist-android-serica
cmake --build build-android-serica --parallel
cmake --install build-android-serica

# 2. 构建 libselenis_android.so（编译期仅依赖 Serica::Headers，运行时按需 dlopen）
cmake -S android/host/android/native -B build-android-player -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=28 -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS_RELEASE="-O3 -DNDEBUG" \
  -DSELENIS_ANDROID_CORE_SOURCE="$PWD" -DSerica_DIR="$PWD/dist-android-serica/lib/cmake/Serica" \
  -DSELENIS_THIN_LTO=ON -DSELENIS_GLES_RENDERER=ON -DSELENIS_HLSL=ON \
  -DSELENIS_FREETYPE=ON -DSELENIS_JPEG=ON -DSELENIS_VIDEO_FFMPEG=ON -DSELENIS_PNG_LIBDEFLATE=ON
cmake --build build-android-player --target selenis_android --parallel

# 3. 剥离符号后打包并校验 APK（需通过环境变量提供签名密钥库，仓库不包含私钥。自签时加 --allow-custom-signer）
export APK_KEYSTORE=/path/to/your.keystore
export APK_KEY_ALIAS=your_alias

# 从本地密钥管理工具设置 APK_KEYSTORE_PASSWORD，避免把密码写入脚本或历史记录。
# SELENIS_ANDROID_COMPANION_LIBS 指向 jniLibs 开发包中的 jniLibs/arm64-v8a 目录。

python3 -B android/build_ui_apk.py \
  --so-path stripped/libselenis_android.so \
  --serica-path stripped/libserica.so \
  --companion-lib-dir "$SELENIS_ANDROID_COMPANION_LIBS" \
  --out-dir out-apk \
  --allow-custom-signer
python3 -B android/verify_host_and_ui.py --out-dir out-apk --allow-custom-signer
```

强制 GLES2 对照目标仅在显式设置 `-DSELENIS_BUILD_GLES2_CONTROL=ON` 时编译，不属于正式发布配置。

---

## 测试与已知限制

Linux 下的 [Android 宿主契约测试](tests/android_host_contracts) 和 [回看测试](tests/debug_skip) 可独立运行。启用 `SELENIS_SANITIZERS` 后可以用 ASan 和 UBSan 检查异常路径，完整命令见 [Linux CI](.github/workflows/ci.yml)。[Android 校验工具](android/verify_host_and_ui.py) 还会检查 JVM 宿主行为、JNI 签名、R8 保留规则、ELF 导出和 16 KiB 对齐。

- 体检会检查启动配置和平台表，但不会执行完整脚本。若游戏缺少脚本指定的平台表、图片或影片，仍可能无法启动或在后续演出中缺少内容。
- 非空 `SIDE_PICTURE`、非零 `POWER_SAVING` 和启用 `NO_SAVE` 的配置会被当前宿主拒绝，体检会指出对应字段。
- 部分带裁剪区域的动画按钮和原生控件仍不支持命中测试。极短按压可拖动的存档缩略图时，也可能没有触发点击。
- 本版正式签名包已做静态校验。游戏与性能数据来自同内核的 Android 模拟环境，实体手机上的耗电、温升和蓝牙音频切换仍需实测。

## 许可与第三方组件

Selenis 源码采用 [GNU GPL-3.0-or-later](LICENSE)。第三方组件的版本、许可与来源保存在 [third_party](third_party/) 与 [Android 许可目录](android/assets/notices/)。分发包含动态链接 FFmpeg 或 GNU libiconv 的预编译包时，请一并提供对应源码和构建说明。

本项目根据可观察到的脚本、资源、渲染与存档行为独立实现，不包含商业游戏脚本、图片、音频、个人存档或官方引擎二进制。
