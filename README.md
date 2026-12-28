<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/header-dark.svg">
    <img src="docs/brand/header-light.svg" width="100%" alt="Selenis 素月">
  </picture>
</p>
<div align="center">
  <p><strong>在 Android 上玩 Artemis 视觉小说</strong></p>
  <p>
    <a href="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml"><img src="https://github.com/PorisRora/Selenis/actions/workflows/ci.yml/badge.svg?branch=main" alt="GitHub Actions 持续集成"></a>
    <a href="https://github.com/PorisRora/Selenis/releases/latest"><img src="https://img.shields.io/github/v/release/PorisRora/Selenis?label=release&amp;color=526498" alt="最新正式版"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0--or--later-66768f" alt="GPL-3.0-or-later"></a>
    <a href="Cargo.toml"><img src="https://img.shields.io/badge/Rust-2021-b46d48?logo=rust&amp;logoColor=white" alt="Rust 2021"></a>
    <img src="https://img.shields.io/badge/Android-9%2B%20ARM64-526498" alt="Android 9+ ARM64">
  </p>
  <p>
    <a href="https://github.com/PorisRora/Selenis/releases/download/v1.0.0/Selenis-player-arm64.apk"><img src="docs/brand/download.svg" width="252" alt="Android ARM64 安装包 v1.0.0"></a>
    <a href="android/HOST.md"><img src="docs/brand/integrate.svg" width="164" alt="开发者接入指南"></a>
    <a href="https://github.com/PorisRora/Selenis/releases/tag/v1.0.0"><img src="docs/brand/notes.svg" width="164" alt="1.0.0 发布说明"></a>
  </p>
  <p><a href="docs/COMPARISON.md">Artemis 运行对照</a>　·　<a href="https://github.com/PorisRora/Selenis/releases/download/v1.0.0/SHA256SUMS.txt">SHA-256</a>　·　<a href="https://github.com/PorisRora/Selenis/issues">问题反馈</a></p>
</div>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/screens/iris.png">
    <img src="docs/screens/moon.png" width="100%" alt="Selenis 的横屏启动器，底部直接选择文件夹、游戏库、存档和设置。">
  </picture>
</p>

**Selenis（素月）** 是开源的 Artemis 兼容播放器。在 Android 上打开游戏目录，使用作品自带的菜单、回看、语音和动态立绘。安装包已内置 [Serica](https://github.com/PorisRora/Serica)，请自行准备有权使用的游戏文件。

## 1.0.0 · 用手机打开 PC 版游戏

相较 [v0.1.3](https://github.com/PorisRora/Selenis/releases/tag/v0.1.3)，这一版用 Rust 重写了播放器内核，保留原应用包名和存档位置。

- **原包直接打开**　部分作品缺少 Android 菜单资源时，播放器能自动选用游戏附带的 PC 界面，无需手工改表。两套配置都声明的影片也可从 PC 目录播放。
- **PC 画面特效**　把支持的 PC 着色器转成手机能运行的程序。双向模糊、透明遮罩和多纹理混合都做过[实际绘制对照](docs/COMPARISON.md#pc-effects)。
- **触摸和回看**　修复设置页刷新示例文字时漏点、点按跳过影片时误触下层按钮，以及读档时短暂重现旧菜单的问题。
- **继续上次进度**　标准存档缺少缩略图时仍可尝试恢复。大图和角色模型提前准备，连续存档时可复用未变的场景、历史文字和同尺寸缩略图。

[完整更新记录](CHANGELOG.md) · [兼容范围](docs/PLAYER.md) · [着色器支持列表](docs/HLSL.md)

## 开始游戏

1. 把完整游戏目录放到手机上。保留所有 `.pfs` 分卷、脚本和影片的相对位置。
2. 打开 Selenis，点 **选择文件夹**，授权包含游戏文件的目录。
3. 查看 **游戏信息**。如果没有启动阻碍，点 **进入游戏**。下次可直接从 **游戏库** 打开。

> [!TIP]
> **从旧版升级时请保留原应用。** 先在「存档」里导出备份，再用同一签名的 APK 覆盖安装。卸载应用会清除应用内的隔离存档。

## 四种外观，横竖屏都能用

<p align="center">
  <a href="docs/screens/themes.png"><img width="24%" src="docs/screens/themes.png" alt="月白主题"></a>
  <a href="docs/screens/aurora.png"><img width="24%" src="docs/screens/aurora.png" alt="极光主题"></a>
  <a href="docs/screens/iris-settings.png"><img width="24%" src="docs/screens/iris-settings.png" alt="星雾主题"></a>
  <a href="docs/screens/gold.png"><img width="24%" src="docs/screens/gold.png" alt="曜黑主题"></a>
  <br>
  <sub>月白　·　极光　·　星雾　·　曜黑</sub>
</p>

在 **设置 → 外观** 选择主题和动效强度。在 **设置 → 播放** 让帧率跟随系统，或选 30、60、90、120 FPS 上限。实际帧率取决于设备和游戏内容。

<details>
<summary>查看启动器、播放设置和横屏布局</summary>

<p align="center">
  <a href="docs/screens/portrait.png"><img width="22%" src="docs/screens/portrait.png" alt="竖屏启动器"></a>
  <a href="docs/screens/playback.png"><img width="22%" src="docs/screens/playback.png" alt="竖屏帧率和动态立绘选项"></a>
  <a href="docs/screens/wide-settings.png"><img width="53%" src="docs/screens/wide-settings.png" alt="横屏播放选项"></a>
</p>

</details>

## 选哪种存档模式？

| 模式 | 存放位置 | 适合 |
| --- | --- | --- |
| **隔离存档**（默认） | 应用私有目录 | 初次游玩。可手动导入原版进度，也能整组导出备份。 |
| **官核共享** | 游戏的原存档目录 | 与原版播放器共用进度。需要可写目录和相应文件权限。 |

切换模式不会自动合并进度。迁移时请复制完整存档目录，部分游戏还依赖缩略图和 `saveg.dat` 等配套文件。

## 与 Artemis Rev3294 同机对照

**从原包到存档互读。** 开发期抽测的 13 款游戏，Selenis 都能从原包进入正文。Rev3294 直接进入 11 款，《变态监狱》《年下彼女》需要额外配置。两边随后都能读回对方写的进度并继续推进。其中 3 款各走完一条剧情路线。

下面统计操作中**相邻两帧之间最长的停顿**，完整操作可能持续更久。数据来自 0.2.1 开发版与 Rev3294 在同一台 MuMu Android 15 上的对照。1.0.0 未在实体手机上重测这组数据。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/load-dark.svg">
    <img src="docs/brand/load-light.svg" width="100%" alt="读 01 槽时最长呈现间隔，拔作岛 2 为 166.7 与 466.7 毫秒，ATRI 为 800 与 1,000 毫秒。">
  </picture>
</p>

**《拔作岛2》同档读回，最长停顿的中位数短了 300 毫秒。** Selenis 测了 4 次，Rev3294 测了 3 次。两张图的其余项目每侧各测一次，横轴刻度各自独立。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/menus-dark.svg">
    <img src="docs/brand/menus-light.svg" width="100%" alt="甜蜜女友3 打开 SAVE 时为 33.3 与 116.7 毫秒，打开设置同为 50 毫秒，切到声音页时为 50 和 16.7 毫秒。">
  </picture>
</p>

在《甜蜜女友3》中，Selenis 打开 SAVE 页时停顿更短，Rev3294 切到声音页时更快。另一组双人立绘同档采样中，两边都保持 **60.0 Hz**。Selenis 的进程内存少 **71.7 MiB**，渲染线程 CPU 高 **3.16 个百分点**。

[查看双向存档流程、CPU、内存和画面还原结果 →](docs/COMPARISON.md)

## 打开菜单后，角色还需要重画吗？

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/coverage-dark.svg">
    <img src="docs/brand/coverage-light.svg" width="100%" alt="菜单有缝时继续绘制后方画面。只有完全覆盖后，才能省下被挡住的角色绘制。">
  </picture>
</p>

Selenis 从完整画布开始，把前景中确定不透明的区域一块块减掉。**哪怕还剩一列像素，也要保留后方绘制。** 完全盖住时才省下不必要的角色纹理请求。动画时钟、按钮命中和存档状态仍然照常更新。

<details>
<summary>再看三处实现 · 透明影片、着色器和存读档</summary>

- **透明影片**　YUV 4:2:0 的四个相邻像素共享一组色度。播放器按 2 × 2 分块，在转换颜色时合并灰度遮罩，ARM64 可以用 NEON 同时处理多个像素。[色度与透明度](crates/selenis-media/src/video/chroma.rs)
- **PC 特效**　把支持的 HLSL 片元程序翻译成 GLSL ES，同时处理采样方式与透明混合。复杂顶点变换等仍有限制。[支持范围](docs/HLSL.md)
- **存读档**　存档时借用未变的场景和历史，同一次截图可复用同尺寸缩略图。读档先准备新状态，失败时回滚。[存档格式](crates/selenis-content/README.md) · [恢复与回滚](docs/PLAYER.md)

[覆盖算法与单像素缝隙测试](src/gpu/coverage.rs) · [Serica 的动态网格](https://github.com/PorisRora/Serica/blob/v1.0.0/docs/MESH.md)

</details>

## 给开发者

**接入 Android，直接用成品即可。** 下载 [Android 宿主包](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-android-arm64-jniLibs.zip)，按[第三方接入指南](android/HOST.md)合入 Java、资源、清单和 R8 规则。包内已经配好 7 个 ARM64 动态库，不用下载 Rust 工具链，也不用另编 Serica。

Selenis 在运行时加载 `libserica.so`，检查 `serica_rust_v1` 的入口和能力位。只播放不含 E-mote 的作品时可以省略该库。包含 E-mote 模型时请使用配套版本。

<details>
<summary>从源码构建 · Rust、Android 与 FFmpeg</summary>

仅当需要自行编译播放器时才需准备下面的源码目录。Rust 编译器从 `Serica-Rust/crates/serica-abi` 读取函数表和类型定义，部分离屏测试还引用该仓的测试工具。构建播放器时可以直接使用[预编译的 Serica 动态库](https://github.com/PorisRora/Serica/releases/download/v1.0.0/libserica.so)，无需再次编译它。完整图形测试需要 Mesa、EGL 和 GLES。

```sh
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Serica.git Serica-Rust
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Selenis.git Selenis-Rust
cd Selenis-Rust
bash tools/cargo.sh test --workspace --locked --all-targets --all-features
```

装配 APK 时可以传入 `--serica /path/to/libserica.so`。Android 构建还需要 JDK 17、Android SDK、NDK r28、Rust 的 `aarch64-linux-android` 目标和配套的 FFmpeg 头文件与动态库。参阅 [Android 构建说明](android/README.md) 和 [FFmpeg 对应源码](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-lgpl-corresponding-source.zip)。

[资源与存档](crates/selenis-content/README.md) · [Lua 与图层](crates/selenis-runtime/README.md) · [音频与影片](crates/selenis-media/README.md) · [构建与测试](CONTRIBUTING.md)

</details>

---

[GPL-3.0-or-later](LICENSE) · [反馈问题](https://github.com/PorisRora/Selenis/issues) · [旧版 C++ 源码](https://github.com/PorisRora/Selenis/tree/legacy-cpp)
