<div align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/logo-dark.svg">
    <img src="./docs/brand/logo-light.svg" alt="Selenis" width="340">
  </picture>
  <p><strong>在 Android 上玩 Artemis 视觉小说</strong></p>
  <p>
    <a href="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml"><img src="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml/badge.svg" alt="Selenis Linux CI"></a>
    <a href="https://github.com/PorisRora/Selenis/releases/latest"><img src="https://img.shields.io/github/v/release/PorisRora/Selenis?color=557D85" alt="Latest Release"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPLv3-blue.svg" alt="License: GPL-3.0-or-later"></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-00599C.svg" alt="C++17">
    <img src="https://img.shields.io/badge/Android-ARM64%20API%2028%2B-3DDC84.svg" alt="Android ARM64 API 28+">
  </p>
  <p>
    <strong><a href="https://github.com/PorisRora/Selenis/releases/download/v0.1.3/Selenis-player-arm64.apk">下载 v0.1.3 · Android ARM64</a></strong>
    &nbsp;·&nbsp; <a href="https://github.com/PorisRora/Selenis/releases/tag/v0.1.3">更新说明</a>
    &nbsp;·&nbsp; <a href="https://github.com/PorisRora/Selenis/releases/download/v0.1.3/SHA256SUMS.txt">SHA-256 校验和</a>
  </p>
</div>

**Selenis（素月）** 是开源的 Artemis 兼容播放器，内置 [Serica（轻绡）](https://github.com/PorisRora/Serica) 动态立绘支持。需要 Android 9 及以上的 ARM64 设备，游戏文件请自行准备。

**v0.1.3** 改进了分卷读取、后台恢复和存档保护，降低了对白静置时的 CPU 占用，修正了 E-mote 动画时序。

## 开始游戏

1. 安装 `Selenis-player-arm64.apk`，点「选择游戏文件夹」并授权访问游戏根目录。
2. 保留原目录结构和全部分卷。若提示「准备分卷」，确认可用空间后继续。
3. 检查通过后点「进入游戏」。首次使用建议选择默认的隔离模式。

> GitHub 正式版可直接覆盖升级。如遇签名冲突，请先在原应用中导出隔离存档。

| 深色主题 | 浅色主题 |
| :---: | :---: |
| ![深色主题](docs/screenshots/launcher-dark.png) | ![浅色主题](docs/screenshots/launcher-light.png) |

<details>
<summary>查看存档设置与竖屏布局</summary>

<table>
  <thead>
    <tr>
      <th align="center" width="78%">存档设置</th>
      <th align="center" width="22%">竖屏</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td align="center" valign="middle" width="78%">
        <a href="docs/screenshots/settings.png"><img src="docs/screenshots/settings.png" alt="存档模式与管理" width="650"></a>
      </td>
      <td align="center" valign="middle" width="22%">
        <a href="docs/screenshots/launcher-portrait.png"><img src="docs/screenshots/launcher-portrait.png" alt="竖屏启动台" width="150"></a>
      </td>
    </tr>
  </tbody>
</table>

</details>

## 存档管理

- **隔离模式（默认）** 将进度保存在应用私有目录。卸载或清除应用数据前，请先导出存档。
- **官核模式** 直接读写游戏目录中的存档。需要可写路径与相应权限，建议先备份。

切换模式会保留两边的进度。退出游戏后，可在「存档管理」中导入或导出。恢复备份时，选择实际存放 `.dat` 文件的目录。

## 与 Artemis 原版对比

同一 E-mote 模型、相同操作下，v0.1.3 随包的 Serica 与原版在 **711 个采样点**上的受测动画状态均在容差内一致。整图渲染仍有像素差异。

| 动画行为 | Selenis v0.1.3 | Artemis Rev3294 |
| --- | :---: | :---: |
| `Step` / `Skip` 当帧 | 保持原位 | 保持原位 |
| 下一次有效推进 | 显示位移 | 显示位移 |
| `Pass` 当帧 | 继续动画 | 继续动画 |
| 口型过渡结束时的 `isAnimating()` | `false` | `false` |

### 本版游戏表现

| 场景 | Selenis v0.1.3 内核 |
| --- | ---: |
| 连续推进 45 次对白 | 平均 59.35 FPS |
| 反复切设置页 | 最长呈现间隔中位数 58.3 ms |
| 正文静置 30 秒 | 渲染线程占单核 8.82% / 9.73%（两款游戏） |

数据来自 MuMu Android 15、60 Hz。游戏性能未与原版同条件复测，真机功耗待验。[详细结果](https://github.com/PorisRora/Selenis/releases/tag/v0.1.3)

## 宿主集成和源码

[Android 接入指南](docs/ANDROID_HOST_INTEGRATION.md) · [jniLibs 开发包](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/selenis-v0.1.3-android-arm64-jniLibs.zip) · [第三方依赖源码](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/selenis-v0.1.3-lgpl-corresponding-source.zip)

开发包包含 9 个 ARM64 动态库、7 份宿主 Java 源文件、R8 规则和许可声明。复现随包立绘库时，请在 [Serica v0.1.1](https://github.com/PorisRora/Serica/tree/cfa8d385816a5d7083efbc37df7ed28a72539298) 上应用 [对应补丁](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/Serica-player-fixes.patch)。

<details>
<summary>引擎架构</summary>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/brand/architecture-dark.svg">
    <img src="./docs/brand/architecture-light.svg" alt="Selenis 引擎全栈架构" width="100%">
  </picture>
</p>

- **场景与输入**　图层树分别维护 `CURRENT` 和 `NEXT`，按脚本顺序发布变化。支持属性补间、规则图遮罩转场和 `debugSkip` 回看重建。
- **渲染**　使用 `glslang`、`SPIRV-Tools` 和 `SPIRV-Cross` 将 HLSL 特效转译为 OpenGL ES 2.0 / 3.0 使用的 GLSL，保留 CPU 参考渲染器用于像素对照。
- **图片、文字与影片**　使用 libdeflate 加速 PNG 解压，libjpeg-turbo 解码 JPEG，FreeType 处理文字与注音。FFmpeg 用于图层影片和全屏视频的软解回退。
- **可选的 E-mote 支持**　Android 宿主在需要时加载 `libserica.so` 并校验 ABI。纯 2D 游戏无需加载该库。主引擎和立绘库均采用 GPL-3.0-or-later。
- **Android 诊断**　调试面板显示提交帧率、P95、最长单帧耗时与原生堆占用。在静止画面上，播放器可以复用上次提交的画面。

</details>

<details>
<summary>Android ARM64 构建与打包</summary>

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

</details>

<details>
<summary>桌面构建（Linux / Windows）</summary>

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

</details>

[Linux CI](.github/workflows/ci.yml) · [Android 校验工具](android/verify_host_and_ui.py) · [宿主测试](tests/android_host_contracts) · [回看测试](tests/debug_skip)

## 已知限制

- 缺少平台表或演出资源的游戏可能无法正常运行。当前不支持非空 `SIDE_PICTURE`、非零 `POWER_SAVING` 和启用 `NO_SAVE` 的配置。
- 部分裁剪区域内的控件可能无法点击，极短按压可拖动的存档缩略图时也可能漏点。

## 许可与第三方组件

Selenis 源码采用 [GNU GPL-3.0-or-later](LICENSE)。第三方组件的版本、许可与来源保存在 [third_party](third_party/) 与 [Android 许可目录](android/assets/notices/)。分发包含动态链接 FFmpeg 或 GNU libiconv 的预编译包时，请一并提供对应源码和构建说明。

本项目根据可观察到的脚本、资源、渲染与存档行为独立实现，不包含商业游戏脚本、图片、音频、个人存档或官方引擎二进制。
