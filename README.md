<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/header-dark.svg">
    <img src="docs/brand/header-light.svg" width="100%" alt="Selenis 素月">
  </picture>
</p>
<div align="center">
  <p><strong>在 Android 上玩 Artemis 视觉小说</strong></p>
  <p>Android 9+　·　ARM64　·　内置 <a href="https://github.com/PorisRora/Serica">Serica</a></p>
  <p><a href="https://github.com/PorisRora/Selenis/releases/download/v1.0.0/Selenis-player-arm64.apk"><img src="docs/brand/download.svg" width="236" alt="下载 Selenis 1.0.0 安卓安装包"></a></p>
  <p><a href="https://github.com/PorisRora/Selenis/releases/tag/v1.0.0">更新说明</a>　·　<a href="https://github.com/PorisRora/Selenis/releases/download/v1.0.0/SHA256SUMS.txt">校验和</a>　·　<a href="docs/COMPARISON.md">官核对比</a>　·　<a href="android/HOST.md">宿主接入</a></p>
</div>

<p align="center">
  <a href="docs/screens/moon.png"><img src="docs/screens/moon.png" width="49%" alt="月白主题，横屏启动器"></a>
  <a href="docs/screens/iris.png"><img src="docs/screens/iris.png" width="49%" alt="星雾主题，横屏启动器"></a>
</p>

**Selenis（素月）** 是开源的 Artemis 兼容播放器。在手机上使用游戏原有的菜单、语音、回看和 E-mote 动态立绘。请自行准备有权使用的游戏文件。

## 开始游戏

1. 把完整游戏目录放到手机上。保留所有 `.pfs` 分卷、脚本和影片的相对位置。
2. 打开 Selenis，点 **选择文件夹**，授权包含游戏文件的目录。
3. 查看 **游戏信息**。如果没有启动阻碍，点 **进入游戏**。下次可直接从 **游戏库** 打开。

> [!TIP]
> **从旧版升级时请保留原应用。** 先在「存档」里导出备份，再用同一签名的 APK 覆盖安装。卸载应用会清除应用内的隔离存档。

<details>
<summary>查看竖屏布局、主题与帧率设置</summary>

<p align="center">
  <a href="docs/screens/portrait.png"><img width="31%" src="docs/screens/portrait.png" alt="竖屏启动器"></a>
  <a href="docs/screens/themes.png"><img width="31%" src="docs/screens/themes.png" alt="外观设置中的四款主题与动效选项"></a>
  <a href="docs/screens/playback.png"><img width="31%" src="docs/screens/playback.png" alt="播放设置中的帧率上限与动态立绘开关"></a>
</p>

在「设置 → 外观」选择月白、极光、星雾或曜黑。在「设置 → 播放」可以让帧率跟随系统，或选择 30、60、90、120 FPS 上限。实际帧率取决于设备与游戏内容。

</details>

## 选哪种存档模式？

| 模式 | 存放位置 | 适合 |
| --- | --- | --- |
| **隔离存档**（默认） | 应用私有目录 | 初次游玩。可手动导入原版进度，也能整组导出备份。 |
| **官核共享** | 游戏的原存档目录 | 与原版播放器共用进度。需要可写目录和相应文件权限。 |

切换模式不会自动合并进度。迁移时请复制完整存档目录，部分游戏还依赖缩略图和 `saveg.dat` 等配套文件。

## 1.0.0 有什么变化？

相较 [v0.1.3](https://github.com/PorisRora/Selenis/releases/tag/v0.1.3)，播放器内核已用 Rust 重写，保留原应用包名和存档位置。

- **游戏兼容**　部分 PC 版缺少 Android 菜单资源时，可自动选用游戏自带的 PC 界面。启动检查通过仍需以游戏实际运行为准。
- **播放与操作**　改进高刷新率屏幕支持，修复设置页漏点、跳过影片误触和回看后画面恢复问题。
- **画面特效**　支持将一部分 PC 着色器转换为手机可运行的程序，包括双向模糊、透明遮罩和指定纹理槽位。开发期 73 种去重后的样本均在 Android 模拟器上验证了实际效果。[画面对照](docs/COMPARISON.md#pc-effects)
- **加载与存档**　改进大图和角色模型加载，减少连续保存时的重复编码。读取标准存档时允许缺少槽位缩略图。

[完整变更](CHANGELOG.md) · [播放与存档边界](docs/PLAYER.md) · [着色器支持范围](docs/HLSL.md)

## 在同一台设备上，与 Artemis Rev3294 对照

开发期抽测 13 款游戏，Selenis 全部能从原包进入正文。对照端 11 款可直接进入，另 2 款补充配置后完成存档互读。选取其中 3 款，各走完一条剧情路线。

**读《拔作岛2》的同一份存档时，最长画面停顿的中位数短了 300 毫秒。** 切换《甜蜜女友3》的声音页时，Selenis 多停了约 33 毫秒。

下表记录操作期间**相邻画面的最长呈现间隔**。数据来自 0.2.1 各开发版与 Rev3294 在同一台 MuMu Android 15 上的测试。首行分别取 4 次和 3 次的中位数，其余每侧各一次。

| 操作 | Selenis | Rev3294 |
| --- | ---: | ---: |
| 《拔作岛2》读取同一 01 槽 | **166.7 ms** | 466.7 ms |
| 《甜蜜女友3》打开设置 | 50.0 ms | 50.0 ms |
| 《甜蜜女友3》切到声音页 | 50.0 ms | **16.7 ms** |
| 《常轨脱离》打开 SAVE 页 | **33.3 ms** | 50.0 ms |

读回《ATRI》同一份 02 槽时，两张相隔约 22 秒的截图中，角色横坐标均与 Rev3294 一致。画面停顿与完整读档用时须分开看。1.0.0 未在实体手机上重跑这组对照。[测试口径与更多结果 →](docs/COMPARISON.md)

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

把 [Android 宿主包](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-android-arm64-jniLibs.zip) 中的 Java、R8 规则和原生库整组更新。旧版 C++ 的 `libserica.so` 与新版接口不兼容。详见[第三方接入](android/HOST.md)。

<details>
<summary>从源码构建 · Rust、Android 与 FFmpeg</summary>

在 Linux 或 WSL 下，将两个仓库按以下目录名并列检出。Selenis 编译时读取 Serica 的公开 ABI 定义，两个动态库分别构建。完整图形测试需要 Mesa、EGL 和 GLES。

```sh
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Serica.git Serica-Rust
git clone --branch v1.0.0 --depth 1 https://github.com/PorisRora/Selenis.git Selenis-Rust
cd Selenis-Rust
bash tools/cargo.sh test --workspace --locked --all-targets --all-features
```

Android 构建还需要 JDK 17、Android SDK、NDK r28、Rust 的 `aarch64-linux-android` 目标和配套的 FFmpeg 头文件与动态库。参阅 [Android 构建说明](android/README.md) 和 [FFmpeg 对应源码](https://github.com/PorisRora/Selenis/releases/download/v1.0.0/selenis-v1.0.0-lgpl-corresponding-source.zip)。

[资源与存档](crates/selenis-content/README.md) · [Lua 与图层](crates/selenis-runtime/README.md) · [音频与影片](crates/selenis-media/README.md) · [构建与测试](CONTRIBUTING.md)

</details>

---

[GPL-3.0-or-later](LICENSE) · [反馈问题](https://github.com/PorisRora/Selenis/issues) · [旧版 C++ 源码](https://github.com/PorisRora/Selenis/tree/legacy-cpp)
