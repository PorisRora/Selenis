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

**Selenis（素月）** 是面向 Artemis 引擎生态的独立 C++17 / Lua 兼容运行时，自带完整的 Android ARM64 原生宿主与独立启动台。全栈基于可观察的脚本、资源、渲染与存档契约从零实现，**不包含也不分发任何商业游戏脚本、图像、音频或存档数据**。

与配套的 E-mote 动态立绘引擎 **[Serica（轻绡）](https://github.com/PorisRora/Serica)** 协同工作：两者均采用 `GPL-3.0-or-later`，并在 Android 端通过稳定 ABI 实现**运行时按需 `dlopen` 解耦**。

## 技术架构与亮点

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/architecture-dark.svg">
    <img src="./docs/brand/architecture-light.svg" alt="Selenis 引擎全栈架构" width="100%">
  </picture>
</p>

- **双 Bank 保留式场景图与精确状态提交**：图层树维护独立的 `CURRENT` / `NEXT` 状态槽与确定性翻转语义，完整支持图层合成编辑（`lyedit`）、属性缓动（`lytween`）、规则图遮罩过渡、紧急回避遮罩（`avoid`）及 `debugSkip` 状态重建。
- **跨平台 HLSL → SPIR-V → GLSL 着色器管线**：内置 `glslang`、`SPIRV-Tools` 与 `SPIRV-Cross`，将原生 HLSL 特效着色器在运行时转译为兼容 OpenGL ES 2.0 / 3.0 的 GLSL 程序，同时保留软件 CPU 参考渲染器用于像素级回归验证。
- **高吞吐解码与轻量化媒体栈**：静态链接 `libdeflate 1.27` 加速 PNG 像素解压、`libjpeg-turbo 2.1.5`（Arm NEON SIMD）加速大图解码、`FreeType 2.13.2` 排版注音与描边文本，并动态链接 `FFmpeg 6.1.1` 承载全屏与图层内嵌视频。
- **零常驻开销的 E-mote 扩展**：Android 端 `libselenis_android.so` 编译期仅依赖 `Serica::Headers`，仅在启动实际包含 PSB/E-mote 资源的作品时才按需 `dlopen("libserica.so")` 并校验 ABI 版本与结构体尺寸；支持宿主通过 `SelenisHost` / `nativeSetSericaPath` 自定义全部 `.so` 路径与同目录自动发现，纯 2D 作品零加载开销。
- **现代 Android 宿主工程**：全面满足 Android API 28+ 与 **16 KiB ELF 页对齐**规范；提供「隔离模式 / 官核共享模式」双存档体系（含官核格式导入导出）、公开的外部宿主接入 API（详见 [Android 宿主集成指南](docs/ANDROID_HOST_INTEGRATION.md)）、多主题启动台以及可一键开关的游戏内实时性能 HUD（FPS / P95 / 最长单帧 / 原生堆）。

---

## Android 启动台预览

> 以下截图均采自空库或纯合成占位目录（`Selenis-QA-1201`），不含任何商业游戏资产。

| 松夜深色横屏（空库） | 素白浅色横屏 |
| :---: | :---: |
| ![松夜深色横屏](docs/screenshots/launcher-dark.png) | ![素白浅色横屏](docs/screenshots/launcher-light.png) |
| **双存档模式设置弹窗** | **竖屏适配** |
| ![双存档模式设置弹窗](docs/screenshots/settings.png) | <img src="docs/screenshots/launcher-portrait.png" alt="竖屏适配" width="240"> |

---

## 性能实测：Selenis vs 官方 Android ARM64 核心

以下对比均采自**同主机 Android 15（60 Hz，arm64-v8a 模拟环境）**上的无修改样本对照测试（按实际数据如实呈现优势项与仍待优化项，隐去具体商业作品名）：

| 对比场景（60 Hz Android 15 同机对照） | Selenis | 官方核心 | 实测结论 |
| :--- | :---: | :---: | :--- |
| **4K 过场切换 / 返回标题**（最长呈现间隔） | **`141.7 ms`** | `366.7 ms` | 峰值卡顿缩短约 **61%**（`libdeflate` + `libjpeg-turbo NEON`） |
| **高分辨率滚动演职员表**（最长呈现间隔） | **`241.7 ms`** | `583.3 ms` | 峰值卡顿缩短约 **59%** |
| **长演出结局序列**（同存档 900 ms 节拍最长间隔） | **`225.0 ms`** | `316.7 ms` | 峰值卡顿缩短约 **29%** |
| **复杂设置页首开 / 二次重开**（样本 A 中位数） | **`133.3` / `50.0 ms`** | `150.0` / `116.7 ms` | 首开略快，**二次重开峰值缩短 57%** |
| **复杂设置页首开 / 二次重开**（样本 B 中位数） | **`108.3` / `58.3 ms`** | `116.7` / `83.3 ms` | 首开略快，**二次重开峰值缩短 30%** |
| **复杂存读档界面打开**（匹配路线中位数） | `100.0 ms` | `100.0 ms` | 与官核持平 |
| **连续 45 步对白交互**（900 ms 节拍稳态帧率） | `59.30 FPS` | `59.55 FPS` | 稳态流畅度同处 60 Hz 满帧区间 |
| **图层内嵌 Theora 视频**（稳态 FPS / 冷启首秒峰值） | `60.0 FPS` / `108.3 ms` | `60.0 FPS` / **`33.3 ms`** | 稳态同为满帧 `60.0 FPS`；冷启动峰值官核更低（热启 `50.0 vs 33.3 ms`） |
| **静态对话长时等待**（单核进程 CPU / 提交率） | `14.4%–17.4%`（`~7.9 Hz`） | **`4.9%–13.8%`** | Selenis 较早期版本已减少 ~86.5% 冗余提交，但静帧 CPU 仍高于官核（持续优化中） |
| **重度场景首次读档就绪**（端到端区间） | `1.50–3.57 s` | **`1.40–3.19 s`** | 重度脚本冷读档尾部延迟官核目前更稳 |

**补充：Selenis 自身关键路径优化**
- 存档缩略图缩放：`~60.2–61.7 ms → 13.9–16.6 ms`（约 **3.7×–4.3×** 加速）；存档槽位压缩：`~16.2–17.8 ms → 1.2–1.4 ms`（约 **12×–13×** 加速）。
- 静态对话按需提交：Surface 提交率从早期 `~59.1–59.4 Hz` 降至 `~7.8–8.0 Hz`（降低约 **86.5%–86.8%**），输入与动态演出即时恢复满帧。

> **测量边界声明**：上表数据全部来自 Android 15 60 Hz 模拟环境多轮独立采样的中位数对照，**不含实体手机功耗、发热与高刷屏仪测**；不同 SoC 与驱动的真实表现请以实体设备开启内置性能 HUD 实测为准。

---

## 获取与第三方宿主集成

从 [GitHub Releases](https://github.com/PorisRora/Selenis/releases/latest) 下载对应发布产物（与 `SHA256SUMS.txt` 校验）：

- **独立 Android 播放器**：下载 `Selenis-player-arm64.apk` 直接安装（Android 9+ / `arm64-v8a` / 16 KiB 页对齐；同正式签名证书可直接覆盖升级）。
- **第三方 Android 启动器 / 插件宿主**：下载 `selenis-v*-android-arm64-jniLibs.zip`（含 9 个 16 KiB 页对齐 `arm64-v8a` `.so`、6 个公开宿主 Java 源文件、`proguard/consumer-rules.pro` R8 保留规则、38 份开源许可声明及内部 `SHA256SUMS`），完整接入方式、进程级冻结与 `libserica.so` 会话隔离契约见 **[Android 宿主集成指南](docs/ANDROID_HOST_INTEGRATION.md)**。
- **LGPL 对应源码**：随包提供 `selenis-v*-lgpl-corresponding-source.zip`（FFmpeg 6.1.1、GNU libiconv 1.17 与 libdeflate 1.27 源码归档与重编脚本）。

---

## 桌面构建（Linux / Windows）

依赖：CMake 3.20+、C++17 编译器、线程库、Iconv，以及按需开启的 EGL/GLES、FreeType、libjpeg-turbo、FFmpeg 与 glslang/SPIRV-Tools/SPIRV-Cross。

```sh
# 1. 构建并安装 Serica（可选；若不用 E-mote 可省略并在下一步设 -DSELENIS_WITH_SERICA=OFF）
cmake -S ../Serica -B build-serica -DCMAKE_BUILD_TYPE=Release -DSERICA_GLES=ON -DCMAKE_INSTALL_PREFIX=dist-serica
cmake --build build-serica --parallel
cmake --install build-serica

# 2. 构建 Selenis
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DSELENIS_WITH_SERICA=ON -DSerica_DIR=dist-serica/lib/cmake/Serica \
  -DSELENIS_GLES_RENDERER=ON -DSELENIS_FREETYPE=ON -DSELENIS_JPEG=ON \
  -DSELENIS_VIDEO_FFMPEG=ON -DSELENIS_HLSL=ON -DSELENIS_PNG_LIBDEFLATE=ON
cmake --build build --config Release --parallel
```

构建产物包括 `selenis` 命令行宿主与 `selenis_debug_host`。若使用 `-DSELENIS_WITH_SERICA=OFF`，引擎可完全独立构建并向脚本报告 `is_emote=0`。

---

## Android ARM64 构建与打包

Android 原生库采用 NDK r28、`ANDROID_ABI=arm64-v8a`、`ANDROID_PLATFORM=28`、`ANDROID_STL=c++_shared` 与 16 KiB 页对齐：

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
  -DSELENIS_ANDROID_CORE_SOURCE="$PWD" -DSerica_DIR=dist-android-serica/lib/cmake/Serica \
  -DSELENIS_THIN_LTO=ON -DSELENIS_GLES_RENDERER=ON -DSELENIS_HLSL=ON \
  -DSELENIS_FREETYPE=ON -DSELENIS_JPEG=ON -DSELENIS_VIDEO_FFMPEG=ON -DSELENIS_PNG_LIBDEFLATE=ON
cmake --build build-android-player --target selenis_android --parallel

# 3. 剥离符号后打包并校验 APK（需通过环境变量提供签名密钥库，仓库不包含私钥；自签时加 --allow-custom-signer）
export APK_KEYSTORE=/path/to/your.keystore
export APK_KEY_ALIAS=your_alias
export APK_KEYSTORE_PASSWORD=your_password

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

## 合同测试（Linux ASan + UBSan）

`tests/android_host_contracts` 与 `tests/debug_skip` 支持独立或联合挂载至 CMake 工程，配合 `-DSELENIS_SANITIZERS=ON` 通过 `ctest --output-on-failure` 运行 10 组内存与契约回归测试。Android 宿主与启动台另含 `android/verify_host_and_ui.py`（全量 JVM 契约断言、11+3 JNI 签名与 4 个原生回调核验、R8 规则检查以及 ELF 16 KiB 页对齐与符号可见性校验）。

---

## 已知边界

1. 非默认的 `SIDE_PICTURE`、`POWER_SAVING` 与 `NO_SAVE` 配置属于未启用的非默认运行边界，不作为默认发布行为保证。
2. 经过裁剪区域（clipped region）约束的图层交互命中测试仍属已知边界，复杂裁剪交互场景需按具体作品单独核验。
3. 预编译发布包的验证范围以每次 Release 说明为准；实体 Android 设备与蓝牙音频路由切换建议在目标设备上实测确认。

---

## 许可与第三方合规

- Selenis 源码采用 **GNU GPL-3.0-or-later**（见 [LICENSE](LICENSE)）。
- 第三方依赖的许可、版本与来源声明见 `third_party/` 与 `android/assets/notices/`。
- 若分发包含动态链接 FFmpeg 6.1.1 / GNU libiconv 1.17 的预编译二进制包（如 Android APK 或 Windows 压缩包），需随 Release 一并提供对应的 LGPL-2.1-or-later 源码压缩包与构建说明。
