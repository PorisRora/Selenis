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

**Selenis（素月）** 是开源的 Artemis 兼容播放器。选择游戏文件夹即可启动支持的作品。安装包内置 [Serica（轻绡）](https://github.com/PorisRora/Serica)，需要 E-mote 动态立绘时自动加载。开发者也可以将 C++17 / Lua 运行时接入自己的启动器。

[开始游戏](#开始游戏) · [与原版对比](#与-artemis-原版对比) · [游戏表现](#本版游戏表现) · [存档管理](#存档管理) · [开发者接入](#宿主集成和源码)

**v0.1.3 更新**　改进分卷读取和后台恢复，增加存档导入冲突提示与导出校验，减少对白静置和菜单切页时的重复计算，修正动态立绘的动画时序。

## 开始游戏

1. **安装播放器**　需要 Android 9 或更高版本的 64 位 ARM 设备。只需安装 `Selenis-player-arm64.apk`，游戏文件需自行准备。
2. **选择目录**　点「选择游戏文件夹」，授权访问游戏根目录。保持原有目录结构，将 PFS 主包和分卷放在一起。
3. **检查并启动**　若出现「准备分卷」，先确认剩余空间。检查通过后点「进入游戏」。首次使用建议选隔离模式，避免改写已有进度。

> 从 GitHub 正式版 v0.1.2 升级时可直接覆盖安装。若系统提示签名冲突，请保留原应用，先从「存档管理」导出隔离存档。

| 深色主题 | 浅色主题 |
| :---: | :---: |
| ![深色主题的横屏启动台](docs/screenshots/launcher-dark.png) | ![浅色主题的横屏启动台](docs/screenshots/launcher-light.png) |

<details>
<summary>查看存档设置与竖屏布局</summary>

| 存档模式设置 | 竖屏启动台 |
| :---: | :---: |
| ![存档模式设置](docs/screenshots/settings.png) | <img src="docs/screenshots/launcher-portrait.png" alt="竖屏启动台" width="220"> |

截图使用空游戏库与示例目录，不含商业游戏内容。

</details>

## 与 Artemis 原版对比

我们在 MuMu Android 15 上，用同一个 E-mote 模型、同一组指令和相同的时间步长，逐帧对比 **Selenis v0.1.3** 随包的 `libserica.so` 和 **Artemis Android ARM64 Rev3294**。

在 **54 组操作、711 个采样点**中，口型、图层变换和时间轴等受测状态均在容差内一致。下表列出其中几个例子。

| 检查项 | Selenis v0.1.3 | Artemis 原版 Rev3294 |
| --- | --- | --- |
| `Step` / `Skip` 当帧的横向位移 | 0 | 0 |
| 下一次有效推进时的横坐标 | −73.43 → −64.00 | −73.43 → −64.00 |
| `Pass` 当帧的 `isAnimating()` | 真 | 真 |
| 独立口型过渡的 `face_talk` | 0 → 1 → 2 → 3 | 0 → 1 → 2 → 3 |
| 上述各步的 `isAnimating()` | 真 → 真 → 真 → 假 | 真 → 真 → 真 → 假 |
| 叠加时间轴的淡出权重 | 1 → ⅔ → ⅓ → 0 | 1 → ⅔ → ⅓ → 0 |

两边在 `Step` 和 `Skip` 当帧都保持原位，下一次有效推进时才显示位移。这组验证只覆盖指定模型和操作，整图渲染仍有像素差异。

## 本版游戏表现

以下为 **Selenis v0.1.3 内核**在 MuMu Android 15、60 Hz 下的实测。原版没有同条件的游戏性能复测数据。

| 场景 | 实测结果 |
| --- | --- |
| 连续点击 45 次推进对白 | 平均 **59.35 FPS**，两轮的帧间隔 P95 均为 16.7 ms |
| 反复切换设置页 | 每次切页最长呈现间隔的中位数 **58.3 ms**，P95 为 83.3 ms |
| 正文静置 30 秒 | 两款游戏的渲染线程分别占单核 **8.82%** 和 **9.73%** |
| 从设置返回正文后静置 30 秒 | 相同两款游戏分别为 **9.17%** 和 **10.38%** |

<details>
<summary>测试条件、版本改进和已知长帧</summary>

测试使用 ARM64 应用，固定 Java 宿主和 Serica，只替换 Selenis 内核。正式 APK 中的 `libselenis_android.so` 与受测文件逐字节一致。最终随包的 `libserica.so` 另做了上面的动画验证。

- 静置每个场景各测 4 轮，表中取中位数。与上一版 Selenis 相比，四组渲染线程占用相对下降约 15%–19%。模拟器数据无法换算成手机耗电或温升。
- 切页共测 48 次。这里统计相邻两次画面呈现之间的最长间隔。点击到新页面可见的时间另需测量，首次打开设置未测得稳定提速。
- 角色首次出现仍可能有长帧。两轮对白的最长间隔分别为 250.0 ms 和 216.7 ms。调试面板显示的是提交帧率，画面静止时会跳过重复提交。

[查看历史版本与官核的对照记录](https://github.com/PorisRora/Selenis/blob/fa8bd8f46332c42a687c34bbabb0d3b46d091c6e/README.md#与-artemis-原版对比)

</details>

## 存档管理

| 模式 | 进度写到哪里 | 使用建议 |
| --- | --- | --- |
| **隔离模式** | Selenis 的应用私有目录 | 首次使用或想保留原进度时选用。卸载或清除应用数据前请导出存档。 |
| **官核模式** | 游戏根目录 | 与原播放器共享进度。先备份，再授予本机可写目录和所需的存储权限。 |

切换模式会保留两处存档。**退出游戏后**，在「存档管理」中操作备份和导入。

- **导出备份**时，播放器会逐个读回文件并核对。目标文件夹已有内容时，播放器会另建 `Selenis-…` 备份目录。恢复时请选择实际存放 `.dat` 的文件夹。
- **导入**前会列出将被替换的剧情槽、全局进度和设置。文件不完整、压缩校验失败或确认后又出现新冲突时，导入会中止。
- 若提示**剧情已保存，但全局进度或设置写入失败**，请保留当前会话，检查可用空间和目录权限后再保存。

<details>
<summary>手动导入时如何选择存档目录？</summary>

播放器依次检查游戏根目录、`save/`、`savedata/`，优先选择含剧情槽的目录。若都没有剧情槽，则选取首个含全局进度或设置的目录。确认框会显示来源。播放器不会混合不同目录的文件，也不会改变官核模式的写入位置。

</details>

## 常见问题

**为什么需要准备分卷？** 能随机读取的分卷可以直接打开。若文件提供方只能顺序读取，确认后播放器会在应用私有目录准备必要的副本。若提供方没有报告大小或修改时间，启动时可能要重新读取。将游戏移出游戏库时可选择清理本地资源缓存，原游戏和存档会保留。

**为什么通过体检仍会缺文件？** 体检检查启动配置、平台表和已挂载资源，不会执行完整剧情。缺少脚本引用的图像、音频或影片时，仍可能影响后续演出。当前宿主会拒绝非空 `SIDE_PICTURE`、非零 `POWER_SAVING` 和启用 `NO_SAVE` 的配置，并提示对应字段。

**按钮为什么偶尔点不到？** 部分带裁剪区域的动画按钮和原生控件仍不支持命中测试。可拖动的存档缩略图在极短按压时可能漏点，可尝试稍长的点按。

## 宿主集成和源码

| 用途 | 下载与说明 |
| --- | --- |
| 集成 Android 播放器 | [jniLibs 开发包](https://github.com/PorisRora/Selenis/releases/download/v0.1.3/selenis-v0.1.3-android-arm64-jniLibs.zip) 包含 9 个 ARM64 动态库、7 份宿主 Java 源文件、R8 保留规则、38 份许可声明及校验清单。请同时更新全部 Java 文件，包含新增的 `HostWarning.java`。 |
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

- **场景与输入**　图层树分别维护 `CURRENT` 和 `NEXT`，按脚本顺序发布变化。支持属性补间、规则图遮罩转场和 `debugSkip` 回看重建。
- **渲染**　使用 `glslang`、`SPIRV-Tools` 和 `SPIRV-Cross` 将 HLSL 特效转译为 OpenGL ES 2.0 / 3.0 使用的 GLSL，保留 CPU 参考渲染器用于像素对照。
- **图片、文字与影片**　使用 libdeflate 加速 PNG 解压，libjpeg-turbo 解码 JPEG，FreeType 处理文字与注音。FFmpeg 用于图层影片和全屏视频的软解回退。
- **可选的 E-mote 支持**　Android 宿主在需要时加载 `libserica.so` 并校验 ABI。纯 2D 游戏无需加载该库。主引擎和立绘库均采用 GPL-3.0-or-later。
- **Android 诊断**　调试面板显示提交帧率、P95、最长单帧耗时与原生堆占用。在静止画面上，播放器可以复用上次提交的画面。

## 构建与测试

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

Linux 下的 [Android 宿主契约测试](tests/android_host_contracts) 和 [回看测试](tests/debug_skip) 可独立运行。启用 `SELENIS_SANITIZERS` 后可以用 ASan 和 UBSan 检查异常路径，完整命令见 [Linux CI](.github/workflows/ci.yml)。[Android 校验工具](android/verify_host_and_ui.py) 还会检查 JVM 宿主行为、JNI 签名、R8 保留规则、ELF 导出和 16 KiB 对齐。

v0.1.3 已核验签名、9 个动态库和 14 个 JNI 入口。[GitHub CI](https://github.com/PorisRora/Selenis/actions/runs/49058328232) 的 15 个 Linux 测试通过。Android 游戏测试用的是同内核的隔离测试包，正式 APK 尚待实体手机验证。

## 许可与第三方组件

Selenis 源码采用 [GNU GPL-3.0-or-later](LICENSE)。第三方组件的版本、许可与来源保存在 [third_party](third_party/) 与 [Android 许可目录](android/assets/notices/)。分发包含动态链接 FFmpeg 或 GNU libiconv 的预编译包时，请一并提供对应源码和构建说明。

本项目根据可观察到的脚本、资源、渲染与存档行为独立实现，不包含商业游戏脚本、图片、音频、个人存档或官方引擎二进制。
