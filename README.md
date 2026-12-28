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
    <a href="https://github.com/PorisRora/Selenis/releases/tag/v1.0.0"><img src="https://img.shields.io/badge/release-v1.0.0-526498" alt="Selenis v1.0.0"></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0--or--later-66768f" alt="GPL-3.0-or-later"></a>
    <a href="Cargo.toml"><img src="https://img.shields.io/badge/Rust-b46d48?logo=rust&amp;logoColor=white" alt="Rust"></a>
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

## 1.0.0 · 用手机打开 Artemis 的 PC 版游戏

**一些在 Android 上启动就退回游戏库的 PC 版作品，现在选中原目录就能进游戏。** Selenis 会检查作品自带的 Windows 配置与菜单图片。满足条件时，自动在内存中补上 Android 需要的资源映射。无需另找补表文件，也不会改写游戏原包或存档路径。

| 原包实测 | Android 官核 Rev3294 | Selenis 自动处理 |
| --- | --- | --- |
| 《变态监狱》缺整套 Android 配置 | 启动后返回游戏库 | 借用 Windows 主表和语言表，以 1600 × 900 进入正文 |
| 《年下彼女》有配置却缺界面目录 | 启动后返回游戏库 | 保留 Android 配置，改用 PC 菜单图片，以 1280 × 720 进入正文 |

两作都在 PC 上的 MuMu 模拟器验证过菜单和存读档。已有可用配置优先。若游戏本身缺少必要素材，播放器无法凭空补齐。[自动选择的条件](crates/selenis-content/README.md#android-自动选用-pc-界面)

### 画面、操作与进度

本版用 Rust 重写播放器内核，保留原应用包名和存档位置。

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

## 从官核接着玩，还能换回去吗？

在 **PC 上的 MuMu Android 15 模拟器**中，开发期测过的 13 款样本都完成了往返验证。Selenis 写出的进度交给官核 Rev3294 后能继续玩。官核另存的新进度也能带回 Selenis，重启后读档、续点。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/transfer-dark.svg">
    <img src="docs/brand/transfer-light.svg" width="100%" alt="Selenis 新建并覆盖，官核读回、推进并另存，Selenis 从新进程读回并推进。11 款双方直接使用原包，2 款仅官核补配置。">
  </picture>
</p>

- **保留原进度。** 默认隔离存档，先导入副本再试。导入时检查备份索引和文件冲突。每次切换播放器前，建议整组备份并退出当前游戏。
- **恢复更多画面状态。** Selenis 保留标准 BOWS 数据。普通存档的 `SR01` 补充区段还会记录当前和待发布的场景、角色状态与时钟。官核读回时使用标准部分。来回切换可以续玩，过渡动画的起点有时会不同。
- **减少重复写档工作。** 复用未变的场景、历史文字和符合条件的缩略图。11 款同条件原包中，覆盖时最长停顿的中位数为 **33.3 ms**，官核为 **66.7 ms**。首次新存可配对的 10 款中，两端中位数均为 **83.3 ms**。[测量条件](docs/COMPARISON.md#save-roundtrip)

### 选哪种存档模式？

| 模式 | 存放位置 | 适合 |
| --- | --- | --- |
| **隔离存档**（默认） | 应用私有目录 | 初次游玩。可手动导入原版进度，也能整组导出备份。 |
| **官核共享** | 已授权的游戏根目录 | 与原版播放器共用进度。需要可写目录和相应文件权限。 |

共享模式只读写游戏根目录。其他子目录里的进度可以手动导入隔离存档。切换模式不会自动合并进度。迁移时请复制完整存档目录，部分游戏还依赖缩略图和 `saveg.dat` 等配套文件。

## 与 Android 官核 Rev3294 对照

**测试环境为 PC 上的 MuMu 模拟器**，Android 15，ARM64 转译，2 个虚拟 CPU，1280 × 720，60 Hz。以下为发布前的开发版记录。正式版还需在实体手机上验证功耗、温升和高刷新率。

### 《拔作岛》两作的内存差距

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/memory-dark.svg">
    <img src="docs/brand/memory-light.svg" width="100%" alt="按正文场景首笔进程 PSS，《拔作岛》为 450 对 1147 MiB，《拔作岛2》为 557 对 2765 MiB。">
  </picture>
</p>

本篇少约 **697 MiB**，第二作少约 **2.16 GiB**。两作在所测正文窗口里，双方都呈现 **60 FPS**。第二作仍在后台解码，这组数字只代表当时的进程内存。

Selenis 会回收可以从原包重新读取的闲置大图。仍在显示、转场或等待发布的资源继续保留。读档、存档或回看重建期间会暂停回收。[图像缓存规则](docs/PLAYER.md#图片缓存)

### 13 款游戏，逐款看设置和存档

Selenis 在 **13 款原包**中都进入了正文。逐款检查了设置切页、常用按钮、音频计数、存读档和退出。《常轨脱离》《年上彼女》《ATRI》各走完一条剧情路线。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/games-dark.svg">
    <img src="docs/brand/games-light.svg" width="100%" alt="13 款逐作对照，左侧 Selenis，右侧 Rev3294。11 款同条件原包中，覆盖存档时 9 款 Selenis 的峰值较低。首次打开设置能配对的 10 款中，7 款官核较低。">
  </picture>
</p>

统计的是操作时**相邻两帧之间最长的停顿**，完整操作可能更久。可直接对照的 11 款中，覆盖存档有 **9 款** Selenis 停顿更短。打开设置有 10 款计时完整，其中 **7 款**官核停顿更短。

[放大查看](docs/brand/games-light.svg)　·　[逐作查看帧率、CPU、内存、读写和续点记录](docs/COMPARISON.md#all-games)　·　[查看 26 行原始精度数据](docs/game-results.csv)

### 同一份存档，重新启动后读取

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/load-dark.svg">
    <img src="docs/brand/load-light.svg" width="100%" alt="同一 01 槽读档时最长呈现间隔，拔作岛 2 为 166.7 与 466.7 毫秒，ATRI 为 800 与 1000 毫秒。">
  </picture>
</p>

另做同档对照时，《拔作岛2》最长停顿的中位数短了 **300 ms**，两边分别测了 4 次与 3 次。《ATRI》每侧一次，双方仍有明显停顿。

<details>
<summary>查看后续专项复测 · 菜单、同槽覆盖和双人动态立绘</summary>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/menus-dark.svg">
    <img src="docs/brand/menus-light.svg" width="100%" alt="后续专项复测中，甜蜜女友3 打开 SAVE 为 33.3 对 116.7 毫秒，切到声音页为 50 对 16.7 毫秒。">
  </picture>
</p>

这组数据来自独立复测，和 13 款同轮结果分开列出。《甜蜜女友3》打开 SAVE 时 Selenis 停顿更短，切换到声音页时官核停顿更短。双方覆盖同一场景的 02 槽，停顿分别为 **33.3 ms 和 66.7 ms**。

双人动态立绘另按同一快存采样。两边都呈现 60 FPS，Selenis 的进程内存中位数少 **71.7 MiB**，渲染线程 CPU 中位数高 **3.17 个百分点**。[专项对照方法](docs/COMPARISON.md#focused)

</details>

## 两套播放器的技术栈

| 环节 | Android 官核 Rev3294 | Selenis 1.0.0 |
| --- | --- | --- |
| 游戏脚本 | C++ 运行时、Lua 5.1 | Rust 运行时，通过 `mlua` 执行 Lua 5.1 |
| 图层和画面 | 原生舞台、EGL 与 OpenGL ES | Rust 管理当前画面和待发布图层，`glow` 调用 GLES，可转换部分 PC 着色器 |
| 动态立绘 | 引擎内的 E-mote 播放器 | 按需加载 [Serica](https://github.com/PorisRora/Serica)，可共享模型，分开维护角色动作 |
| 图片和文字 | libpng、FreeType | `png`、`zune-jpeg`、`ttf-parser`、`ab_glyph_rasterizer` |
| 音频和影片 | 可见 Oboe、Vorbis、Theora 等组件 | AAudio 输出，`lewton`、`hound` 读音频，FFmpeg 处理图层影片，支持系统全屏播放 |
| 存读档 | BOWS 存档、脚本状态与槽位文件 | 兼容标准存档，按需附加恢复数据，`zlib-rs` 压缩，写入失败可回滚 |

官核列只列已辨认的组件和行为。下面以菜单遮挡为例，说明 Selenis 如何减少绘制，同时保留每一拍的动作更新。[逐层实现与适用条件](docs/COMPARISON.md#stack)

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
