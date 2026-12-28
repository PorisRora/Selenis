<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/header-dark.svg">
    <img src="docs/brand/header-light.svg" width="100%" alt="Selenis 素月">
  </picture>
</p>
<div align="center">
  <p><strong>开源 Rust 实现的 Android Artemis 引擎播放器 · 兼容 PC 原包、内置 HLSL 转译与事务存档</strong></p>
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
  <p><a href="docs/COMPARISON.md">Artemis Rev3294 对照</a>　·　<a href="docs/HLSL.md">HLSL 转译规范</a>　·　<a href="https://github.com/PorisRora/Selenis/releases/download/v1.0.0/SHA256SUMS.txt">SHA-256</a>　·　<a href="https://github.com/PorisRora/Selenis/issues">问题反馈</a></p>
</div>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/screens/iris.png">
    <img src="docs/screens/moon.png" width="100%" alt="Selenis 的横屏启动器，底部直接选择文件夹、游戏库、存档和设置。">
  </picture>
</p>

**Selenis（素月）** 是以 Rust 独立重写的开源 Artemis 视觉小说引擎播放器（5.2 万行 Rust + 1.5 万行 Android Java 宿主），通过版本化 C ABI 动态加载独立的纯 Rust E-mote 引擎 [Serica（轻绡）](https://github.com/PorisRora/Serica)。

1.0.0 完全移除旧 C++ 运行时、`libc++_shared.so` 以及 `glslang` / `SPIRV-Cross` 着色器编译依赖。核心资源/存档层（`selenis-content`）与脚本/舞台运行时（`selenis-runtime`）均启用 `#![forbid(unsafe_code)]`，在单一确定性帧路径内依次完成输入处理、Lua 5.1 脚本执行、音视频时钟推进与 `CURRENT/NEXT` 舞台发布。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/highlights-dark.svg">
    <img src="docs/brand/highlights-light.svg" width="100%" alt="Selenis 1.0.0 关键实测指标：PC 原包自动映射 2 作免补表、拔作岛2 内存少 2.16 GiB、覆盖写档中位 33.3 ms、零依赖 HLSL 编译器支持 73 种特效 RGB 0 差。">
  </picture>
</p>

---

## PC 原包自动映射（免手工补表）

部分 Artemis 商业作品的 PC 原包缺失 Android 配置表或移动端 UI 目录，在官方 Android 核心下启动即返回游戏库。Selenis 在挂载阶段基于静态文件与配置表分析（不执行脚本）自动建立只读内存映射：不写入原目录、不修改游戏原包、不改变存档结构与路径。

| 商业原包样本 | Android 官核 Rev3294 | Selenis 1.0.0 行为 |
| --- | --- | --- |
| **《变态监狱》** 缺整套 Android 配置表 | 启动后返回游戏库 | 内存复用 Windows 主表与语言表，以 `1600 × 900` 进入正文与完整菜单 |
| **《年下彼女》** 缺移动端界面目录 | 启动后返回游戏库 | 保留 Android 语言表，映射 PC 菜单目录与原包 WMV3 品牌影片，以 `1280 × 720` 进入正文 |

若原包已有可用 Android 配置或用户手动提供的覆盖表，系统优先采用原配置。[自动判定条件与边界说明 →](crates/selenis-content/README.md#android-自动选用-pc-界面)

---

## 核心子系统设计

- **安全核心与确定性调度**：`selenis-content` 与 `selenis-runtime` 全面禁用 `unsafe`；Lua 5.1 运行在受限沙箱内（禁用本机 IO、系统命令与字节码），JNI 入口统一 `catch_unwind`，阻止 Rust panic 或 Lua 长跳跨语言边界传播。
- **零外部依赖的 HLSL → GLSL ES 1.00 编译器**：[src/gpu/hlsl.rs](src/gpu/hlsl.rs) 仅基于 Rust 标准库在内存中完成词法/语法分析、寄存器校验、固定循环展开与代码生成，显式向 GLES 传递采样与混合状态，并设置源码 256 KiB / 65536 词元 / 512 展开步上限。实测 13 部样本、48 卷封包中挂载的全部 **73 种（372 份）HLSL 着色器**，双环境 744 帧绘制通过，直出混合组双精度核对 **RGB 0 误差**。[完整子集规范 →](docs/HLSL.md)
- **低延迟音频与透明图层影片**：纯 Rust `lewton`（支持 Vorbis `_a`/`_b` 无缝循环及 8 锚点校验续解）与 `hound` 解码 → 48 kHz 固定栈混音 → AAudio 独立写入线程；图层透明影片采用 ARM64 NEON 2 × 2 分块同步完成 YUV420 转 RGBA8 与 `_m.ogv` 遮罩融合；FFmpeg 仅通过受限 `deny_io` AVIO 沙箱读取已挂载流，Android 系统全屏影片支持原生音量、声像与跳转控制。
- **按需加载动态立绘**：16 KiB 页对齐的 `libserica.so` 通过 `serica_rust_v1` 动态加载；纯 2D 作品零加载开销，含 E-mote 模型时支持多角色共享图集、`SR_CAP_PREPARE_GLES` 并行预解与 `SR_CAP_CHECKPOINT` 事务回滚。

[更新记录](CHANGELOG.md) · [主循环与图形契约](docs/PLAYER.md)

---

## 全栈架构与渲染裁剪

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/architecture-dark.svg">
    <img src="docs/brand/architecture-light.svg" width="100%" alt="Selenis 1.0.0 全栈架构：Android Java 宿主、JNI 安全边界、forbid(unsafe) 的 selenis-content 与 selenis-runtime、GPU/HLSL 转译与 selenis-media，以及按需 dlopen 的 libserica.so。">
  </picture>
</p>

| 模块 | Android 官核 Rev3294 | Selenis 1.0.0 |
| --- | --- | --- |
| 脚本与调度 | C++ 运行时 + Lua 5.1 | `#![forbid(unsafe_code)]` Rust 运行时 + `mlua` Lua 5.1 沙箱 |
| 舞台与特效 | 原生舞台 + EGL / OpenGL ES | `CURRENT/NEXT` 严格发布 + `glow` GLES + 零依赖 stdlib HLSL 编译器 |
| 动态立绘 | 引擎内联 E-mote | 运行时按需 `dlopen` [Serica](https://github.com/PorisRora/Serica)（纯 2D 零加载、模型共享） |
| 图片与字形 | libpng、FreeType | `png`、`zune-jpeg`、`ttf-parser`、`ab_glyph_rasterizer` |
| 音频与影片 | Oboe / Vorbis / Theora | Rust 48 kHz 固定栈混音 → AAudio、`lewton`/`hound`、NEON 透明影片 + 沙箱 FFmpeg AVIO |
| 存档与回滚 | BOWS 存档与槽位文件 | 标准 BOWS v1003 + `SR01`、`Pluto` 循环对象图、`zlib-rs`、写前日志 `SaveStore` |

### 精确到单像素缝隙的遮挡裁剪

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/coverage-dark.svg">
    <img src="docs/brand/coverage-light.svg" width="100%" alt="菜单有缝时继续绘制后方画面。只有完全覆盖后，才能省下被挡住的角色绘制。">
  </picture>
</p>

前景菜单覆盖舞台时，Selenis 通过矩形差集（`R_{i+1} = R_i \setminus A_i`）从全画布逐块扣除确定不透明区域。只要剩余区域非空（即便仅剩一列像素），仍完整保留后方绘制；仅当证明完全覆盖时才跳过被遮挡的角色纹理请求，同时保持动画时钟、事件命中与存档状态正常推进。[算法实现与单像素测试 →](src/gpu/coverage.rs)

<details>
<summary>查看三项底层实现细节 · NEON 透明影片、HLSL 寄存器检查、Pluto 与事务回滚</summary>

- **NEON 2 × 2 透明影片**：YUV 4:2:0 四个相邻像素共享色度，色彩空间转换与 `_m.ogv` 灰度遮罩合并在同一向量化循环内完成。[chroma.rs](crates/selenis-media/src/video/chroma.rs)
- **HLSL 静态安全约束**：校验 `Texture2D`/`SamplerState`/`cbuffer` 显式寄存器槽号、打包数组边界与混合状态，拒绝外部 include、函数宏、动态循环与未知语义。[docs/HLSL.md](docs/HLSL.md)
- **Pluto 无损图与读档回滚**：`lossless_text` / `lossless_bytes` 保留含 NUL 的二进制 Lua 字符串及循环表引用；读档先在临时状态完成脚本、资源与回调校验，任一环节失败完整回滚。[selenis-content](crates/selenis-content/README.md) · [selenis-runtime](crates/selenis-runtime/README.md)

</details>

---

## 跨引擎存档兼容与日志事务写盘

在 13 款商业样本上完成了 **`Selenis 写入 → 官核 Rev3294 读回推进并另存 → Selenis 新进程读回续点`** 的往返校验，原槽哈希保留与新进程续点全部通过。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/transfer-dark.svg">
    <img src="docs/brand/transfer-light.svg" width="100%" alt="Selenis 新建并覆盖，官核读回、推进并另存，Selenis 从新进程读回并推进。11 款双方直接使用原包，2 款仅官核补配置。">
  </picture>
</p>

- **BOWS v1003 + `SR01` 分离设计**：原生区段严格兼容标准 BOWS 供官核直接读取；可选 `SR01` 补充区段保存当前/待发布图层、角色姿态与动画时钟，原生区段被外部修改后自动放弃旧 `SR01` 按标准重放。缺失非关键槽位缩略图不阻断恢复，损坏文件与读取错误严格中止并回滚。
- **增量编码 + 写前日志原子发布**：写档时借用未变场景与历史文本、跨同尺寸槽复用缩略图编码，通过 `zlib-rs` 按节压缩；`SaveStore::write_group` 对 1–5 个关联文件先落盘完整日志，再逐文件原子替换并更新归属清单，异常中断后重开目录自动按日志恢复。11 款同条件原包覆盖写档最长停顿中位数为 **33.3 ms**（官核 **66.7 ms**），首次新存中位 **83.3 ms** 与官核持平。[测量口径 →](docs/COMPARISON.md#save-roundtrip)

| 存档模式 | 存储位置 | 说明 |
| --- | --- | --- |
| **隔离存档**（默认） | 应用私有目录 | 推荐默认使用，支持带索引与冲突校验的整组导入和导出备份。 |
| **官核共享** | 已授权游戏根目录 | 直接读写根目录进度，需目录可写权限；切换前建议退出游戏并保留完整备份（含缩略图与 `saveg.dat`）。 |

---

## 与 Android 官核 Rev3294 的同机基准对照

> **测试环境与边界**：以下全部数据采自同一台 PC 上的 **MuMu Android 15 模拟器**（2 vCPU、1280 × 720、60 Hz、ARM64 经 `libnb` 转译），为 1.0.0 发布前开发阶段的同条件实测记录；实体 ARM64 手机的功耗、温升、高刷新率与外放听感仍待真机实测。本仓库不包含任何游戏内容。

### 1. 进程内存占用（《拔作岛》两作）

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/memory-dark.svg">
    <img src="docs/brand/memory-light.svg" width="100%" alt="按正文场景首笔进程 PSS，《拔作岛》为 450 对 1147 MiB，《拔作岛2》为 557 对 2765 MiB。">
  </picture>
</p>

正文采样窗口内双方均保持 **60 FPS**：《拔作岛》少占 **697 MiB（-60.8%）**，《拔作岛2》少占 **2.16 GiB（-79.9%，557 vs 2,765 MiB）**。分级缓存会自动回收可从原包重读的闲置大图，同时在显示、转场、存读档与回看期间保护活跃资源。[缓存策略 →](docs/PLAYER.md#图片缓存)

### 2. 13 款商业作关键流程与菜单/写档峰值

13 款原包全部验证进入正文、设置切页、常用按钮、音频推进计数、存读档与退出（《常轨脱离》《年上彼女》《ATRI》各完整跑通一条剧情路线至片尾）：

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/games-dark.svg">
    <img src="docs/brand/games-light.svg" width="100%" alt="13 款逐作对照，左侧 Selenis，右侧 Rev3294。11 款同条件原包中，覆盖存档时 9 款 Selenis 的峰值较低。首次打开设置能配对的 10 款中，7 款官核较低。">
  </picture>
</p>

统计指标为操作窗口内 SurfaceFlinger 相邻两帧最长呈现间隔：可直接对照的 11 款原包中，**9 款**覆盖存档 Selenis 峰值更低；首次打开设置可配对的 10 款中，**7 款**官核峰值更低（多差 1–2 帧）。正文采样除《变态监狱》在 Selenis 有一次 33.3 ms 间隔外，其余全部保持 **60 FPS（P95 = 16.7 ms）**。

[放大原图](docs/brand/games-light.svg)　·　[逐作明细报告](docs/COMPARISON.md#all-games)　·　[下载 26 行原始 CSV](docs/game-results.csv)

### 3. 新进程同槽冷读

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/load-dark.svg">
    <img src="docs/brand/load-light.svg" width="100%" alt="同一 01 槽读档时最长呈现间隔，拔作岛 2 为 166.7 与 466.7 毫秒，ATRI 为 800 与 1000 毫秒。">
  </picture>
</p>

重启新进程读取同一 01 槽：《拔作岛2》最长停顿中位数缩短 **300 ms**（166.7 vs 466.7 ms，4 次对 3 次），《ATRI》为 800 vs 1,000 ms（各单次）。

<details>
<summary>展开查看专项复测 · 菜单切页、同槽覆盖与双人动态立绘</summary>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/menus-dark.svg">
    <img src="docs/brand/menus-light.svg" width="100%" alt="后续专项复测中，甜蜜女友3 打开 SAVE 为 33.3 对 116.7 毫秒，切到声音页为 50 对 16.7 毫秒。">
  </picture>
</p>

独立专项复测：《甜蜜女友3》打开 SAVE 页为 **33.3 vs 116.7 ms**，同槽覆盖 02 槽 **33.3 vs 66.7 ms**；声音切页官核更短（16.7 vs 50 ms）。双人动态立绘三段 10 秒窗口中位数：双方均 60.0 Hz，Selenis 进程 PSS 少 **71.7 MiB**（397.2 vs 468.9 MiB），渲染线程单核 CPU 为 **16.80% vs 13.64%**（+3.17 个百分点）。[专项测试方法 →](docs/COMPARISON.md#focused)

</details>

---

## 使用说明与界面配置

1. 将完整游戏目录复制到手机，保留 `.pfs` 分卷、脚本与影片的原始相对目录结构。
2. 打开 Selenis，点击 **选择文件夹** 通过 SAF 授权游戏根目录。
3. 在 **游戏信息** 确认体检通过后点击 **进入游戏**；后续可直接从 **游戏库** 启动。

> [!TIP]
> **从旧版升级请直接覆盖安装，勿先卸载。** 建议先在「存档」页面导出备份，再以同签名 APK 覆盖，避免清空应用私有隔离存档。

<p align="center">
  <a href="docs/screens/themes.png"><img width="24%" src="docs/screens/themes.png" alt="月白主题"></a>
  <a href="docs/screens/aurora.png"><img width="24%" src="docs/screens/aurora.png" alt="极光主题"></a>
  <a href="docs/screens/iris-settings.png"><img width="24%" src="docs/screens/iris-settings.png" alt="星雾主题"></a>
  <a href="docs/screens/gold.png"><img width="24%" src="docs/screens/gold.png" alt="曜黑主题"></a>
  <br>
  <sub>月白　·　极光　·　星雾　·　曜黑</sub>
</p>

支持横竖屏布局，**设置 → 外观** 提供四套主题与动效强度调节；**设置 → 播放** 支持跟随系统刷新率或设置 **30 / 60 / 90 / 120 FPS** 上限。

<details>
<summary>查看竖屏启动器、播放设置与横屏布局</summary>

<p align="center">
  <a href="docs/screens/portrait.png"><img width="22%" src="docs/screens/portrait.png" alt="竖屏启动器"></a>
  <a href="docs/screens/playback.png"><img width="22%" src="docs/screens/playback.png" alt="竖屏帧率和动态立绘选项"></a>
  <a href="docs/screens/wide-settings.png"><img width="53%" src="docs/screens/wide-settings.png" alt="横屏播放选项"></a>
</p>

</details>

---

## 第三方宿主接入与源码构建

Android 宿主无需配置 Rust 工具链：直接下载 [selenis-v1.0.0-android-arm64-jniLibs.zip](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-android-arm64-jniLibs.zip)，内含 **7 个 16 KiB 页对齐 ARM64 动态库**、宿主 Java 源码、清单片段与实测通过的 R8 规则（保留全部 **14 个 JNI + 5 个宿主回调**），按 [android/HOST.md](android/HOST.md) 合入即可使用。

- 运行时通过 `serica_rust_v1` 校验 ABI 版本与能力位；纯 2D 宿主可省略 `libserica.so`。
- 支持开启可拖动调试浮层 `DEBUG_HUD`，并通过 `DEBUG_PALETTE` 自定义 8 色调色板。

<details>
<summary>从源码构建 · Rust、Android NDK 与 FFmpeg</summary>

仅当自行编译或修改源码时需要以下目录布局。编译期从同级 `Serica-Rust/crates/serica-abi` 读取接口定义，装配 APK 可通过 `--serica` 直接传入[预编译 `libserica.so`](https://github.com/PorisRora/Serica/releases/download/v1.0.0/libserica.so)。

```sh
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Serica.git Serica-Rust
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Selenis.git Selenis-Rust
cd Selenis-Rust
bash tools/cargo.sh test --workspace --locked --all-targets --all-features
```

Android 打包需 JDK 17、Android SDK、NDK r28、`aarch64-linux-android` Rust 目标及配套 FFmpeg 头文件与库；完整图形回归需 Mesa / EGL / GLES。详见 [android/README.md](android/README.md) 与 [FFmpeg LGPL 对应源码](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-lgpl-corresponding-source.zip)。

[selenis-content](crates/selenis-content/README.md) · [selenis-runtime](crates/selenis-runtime/README.md) · [selenis-media](crates/selenis-media/README.md) · [CONTRIBUTING.md](CONTRIBUTING.md)

</details>

---

[GPL-3.0-or-later](LICENSE) · [CHANGELOG.md](CHANGELOG.md) · [问题反馈](https://github.com/PorisRora/Selenis/issues) · [旧版 C++ 归档（legacy-cpp）](https://github.com/PorisRora/Selenis/tree/legacy-cpp)
