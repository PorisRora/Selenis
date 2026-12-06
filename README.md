<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/logo-dark.svg">
    <img src="./docs/brand/logo-light.svg" alt="Selenis" width="320">
  </picture>
</p>

<p>
  <a href="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml"><img src="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml/badge.svg" alt="Selenis Linux CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="License: GPL-3.0-or-later"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-17-00599C.svg" alt="C++17">
  <img src="https://img.shields.io/badge/Android-ARM64%20API%2028%2B-3DDC84.svg" alt="Android ARM64 API 28+">
</p>

# Selenis（素月）

Selenis 是 Artemis 引擎的独立 C++17 / Lua 兼容运行时，附带完整的 Android ARM64 宿主与独立启动台。项目仅依据可观察的脚本、资源、渲染与存档合同自行实现，**不包含也不分发任何商业游戏脚本、图像、音频或存档数据**。

- **协议**：GNU General Public License v3.0 or later（`GPL-3.0-or-later`，详见 [LICENSE](LICENSE)）
- **配套 E-mote 动态立绘库**：**[Serica（轻绡）](https://github.com/PorisRora/Serica)**（独立仓库，同样采用 `GPL-3.0-or-later`，Android 运行时按需 `dlopen("libserica.so")` 加载）
- **主要参考目标**：Android ARM64（API 28+，16 KiB ELF 对齐）与桌面端（Linux / Windows）

---

## Android 启动台预览

> 以下截图均展示空库或纯合成占位目录（`Selenis-QA-1201`），不含任何商业游戏资产。

| 松夜深色横屏（空库） | 素白浅色横屏 |
| :---: | :---: |
| ![松夜深色横屏](docs/screenshots/launcher-dark.png) | ![素白浅色横屏](docs/screenshots/launcher-light.png) |
| **双存档模式设置弹窗** | **竖屏适配** |
| ![双存档模式设置弹窗](docs/screenshots/settings.png) | <img src="docs/screenshots/launcher-portrait.png" alt="竖屏适配" width="240"> |

---

## 架构与性能说明

### 核心管线设计
- **渲染与着色器**：支持 OpenGL ES（GLES2 / GLES3）硬件渲染与 CPU 参考渲染，集成 HLSL → SPIR-V → GLSL 着色器编译链（glslang / SPIRV-Tools / SPIRV-Cross）。
- **图像与媒体解码**：静态集成 `libdeflate 1.27` 加速 PNG 像素解压、`libjpeg-turbo 2.1.5`（Arm NEON）加速 JPEG 解码、FreeType 2.13.2 字体排版以及 FFmpeg 6.1.1 视频/音频解码。
- **按需加载 Serica**：Android 宿主仅在编译期依赖 `Serica::Headers`，运行时检测到 E-mote 演出时才 `dlopen("libserica.so")`；不含 E-mote 的作品零常驻加载开销。
- **静态等待按需提交**：处于静态对话或菜单等待时自动降低冗余 Surface 重复提交频率；遇到输入事件、过渡动画或动态立绘时即时恢复满帧提交。
- **内置实时性能调试 HUD**：可在 Android 启动台「设置 → 游戏内调试信息」一键开启，悬浮实时显示提交帧率（FPS）、P95 帧耗时、最长单帧、原生堆占用及 GLES 状态。

### 模拟环境基准摘要（Android 15 · 60 Hz · arm64-v8a）

| 观测维度 | 优化前 / 基线 | 当前表现 | 说明 |
| :--- | :--- | :--- | :--- |
| 静态等待期 Surface 提交率 | ~`59.1–59.4 Hz` | ~`7.8–8.0 Hz` | 冗余提交降低约 **86.5%–86.8%**，动态演出自动恢复满帧 |
| 存档缩略图转换缩放耗时 | ~`60.2–61.7 ms` | ~`13.9–16.6 ms` | 同机无修改样本对照，约 **3.7×–4.3×** 加速 |
| 存档槽位压缩耗时 | ~`16.2–17.8 ms` | ~`1.2–1.4 ms` | 同机无修改样本对照，约 **12×–13×** 加速 |
| 稳态连续演出 P95 帧耗时 | — | `16.67 ms` | 60 Hz 模拟器稳态处于单帧预算内（超大资源首次解码峰值视分辨率而定） |

> **测量边界声明**：以上数据全部采自同主机 Android 15 60 Hz 模拟环境（单因子重复采样中位数），**不包含实体手机功耗与温控仪测**。不同实体 Android 设备的 SoC、驱动与高刷屏表现请以目标机型实测为准。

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

`tests/android_host_contracts` 与 `tests/debug_skip` 支持独立或联合挂载至 CMake 工程，配合 `-DSELENIS_SANITIZERS=ON` 通过 `ctest --output-on-failure` 运行 9 组内存与契约回归测试。Android 宿主与启动台另含 `android/verify_host_and_ui.py`（475 项 JVM 断言与 10+3 JNI 签名核验）。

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
