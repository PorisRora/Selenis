# selenis-media

音频设备、Android 生命周期与绘制由宿主负责。播放器只从 `Arc<Resources>` 读取数据。音频以纯 Rust 的 lewton、hound 解码。视频通过外部注入的 `VideoSource` 或编译时指定的 FFmpeg 6+ 公共接口解码。

## 接入和线程

1. 游戏线程创建 `MediaHost::new(resources)`。使用自选视频后端时调用 `MediaHost::with_video_source`。媒体命令由 `media(&Media)` 处理。时间使用毫秒，音量范围 0 到 1，声像范围 -1 到 1。游戏负责将系统和分组音量合成后再传入。
2. 设备启流时呼叫 `set_output_active(true)`。设备回调传入 `mix(&mut [i16])`，固定每秒 48000 帧，双声道左右交错，整个输出缓冲区由此方法覆盖。回调不做文件读取、解码或资源释放，无法立即获得混音锁时输出静音。
3. 游戏线程每帧调用一次 `tick(delta_ms)`，用于补充预解码样本、选取画面和回收资源。设备运行时按实际消费帧推进。设备不可用时调用 `set_output_active(false)`，由 tick 推进同一时间线。应用进入后台先 `pause_all(true)`，恢复后再解除暂停。
4. `playback(id)` 查询状态与尺寸。`video(id)` 返回直通 RGBA8 的 `Arc<Bitmap>`。全屏通道名为 video，命名图层使用 video 加冒号及图层名。替换与跳转先准备资源，成功后再对外发布。停止回调后调用 `shutdown()` 回收所有通道。

需要区分静音原因时，可改调 `try_mix`。只有 `Busy` 表示未消费样本且允许重试。`Starved` 表示至少一路缺少样本，其余声道可能已经推进，不能重播整块。`Poisoned` 表示混音器异常。正常暂停、静音和自然结束不计作断供。

Android 独立写入线程用 `mix_for_writer` 每次取 480 帧，只在争用时等混音锁，拿到后混音一次。调用设备写入前已释放该锁。实时回调仍用非阻塞的 `mix` 或 `try_mix`。流关闭时的 `Selenis` 日志中，`recovered` 是恢复的块数，`missed` 是未取得混音器的块数，`starved` 是有声源断供的块数，`xruns` 是设备报告的欠载增量。无法读数时使用 `None`。`peak_lock_wait_us` 是本次流的最大混音等锁时间，单位为微秒。

命令和解码由同一控制锁串行化。解码期间不持有混音锁。解码器不可从回调重入该播放器。每个视频由一个工作线程独占主流及透明伴随流。同步通道只允许多解一个单元。关闭时先断开接收端，再在混音锁外回收线程。无声图层从首次显示请求开始由游戏时钟推进，首张画面时间戳大于零时也会等待到期，音频设备的突发写入不会推进它。非循环图层自然播完保留终帧，直到脚本替换或移除。混音使用固定栈缓冲区分批累计，最后统一限幅。短片段最多缓存 2 秒 PCM，长片段保留流和有限采样窗口。每个轨道预读至多 16384 帧，同时保留最多 128 路含正在淡出的旧轨道。任意位置跳转通过重新建立解码状态保证旧播放实例在失败时可继续使用，长文件跳转可能有额外解码成本。

长 Vorbis 曲目再次定位时，播放器可使用同一挂载内已成功解码的区间。每个播放器最多记录八份固定资源的采样位置、对应的时间戳和末尾的一个立体声采样。重新打开解码器后先恢复重叠窗口，时间戳和采样都对上才从记录的位置续解。重采样仍使用绝对输出帧。未验证部分、散文件和无法对齐的流按顺序读取。这些记录不进入存档。

## 格式与边界

- 支持单声道、双声道 Ogg Vorbis 与 RIFF WAVE 整数 PCM 8/16/24/32 位及浮点 32 位。输入采样率上限 192000 Hz。声道插值按整数相位线性计算。资源上限 64 MiB，输出最多 16777216 帧。无扩展名按原名、.ogg、.OGG、.wav、.WAV 搜索。Vorbis 的 _a 和可选 _b 接续，重复播放时从 _b 开始。拒绝串联逻辑 Ogg 流。
- 设置环境变量 `SELENIS_FFMPEG_PREFIX` 指向目标平台的头文件及库前缀，包含 include、lib。可用 `SELENIS_FFMPEG_LIB_DIR` 覆盖动态链接目录。构建脚本只在明确给出前缀时使用 cc。需匹配目标 ABI 的 avformat、avcodec、avutil、swscale、swresample。随包提供对应许可和源码，确认目标库实际启用的解码器。未给出前缀且未注入自有 VideoSource 时视频请求明示不可用。
- 允许 Ogg、MOV 系列、ASF 容器及 Theora、H.264、HEVC、MPEG-4、WMV3 视频，伴音支持 AAC、Vorbis、Opus、PCM S16LE 及 ASF 的 WMAv2、WMA Pro、WMA Lossless。真实可用性依赖所选 FFmpeg 配置。只允许挂载流进入 AVIO，拒绝外部 IO。AVIO 短读只初始化实际返回的前缀，文件尾探测不改写缓冲，避免破坏尚待回读的包。资源回调捕获 panic，C 端负责释放 FFmpeg 上下文及其缓冲区。
- `VideoUnit` 时间戳使用有符号微秒，以容器开始为原点，负的音频预滚裁去。声画统一换算为 48 kHz 帧。最多 32 路视频，播放器当前展示与排队的画面共计不超过 96 MiB，视频 PCM 队列合计不超过 4 MiB。此数不含解码器工作区、外部仍持有的旧帧或 GPU 纹理。单幅画面不超过 4096 × 4096，图层 Theora 由 Rust 使用原始 Y、Cb、Cr 转换。命名图层自动读取同名 _m.ogv 的 Y 平面，尺寸和时间必须匹配。单次播放允许末尾保持最后一帧透明度，循环时严格配对。

## 验证入口

默认合成测试覆盖内存 WAV、控制、失败回滚和可注入的帧序列。另有显式测试 `cargo test -p selenis-media --test codecs -- --ignored`，用 `SELENIS_FIXTURE_FFMPEG` 指定本地生成器，默认从 PATH 选择 ffmpeg。测试通过管道接收合成正弦波、色块和测试图，不需要游戏素材。若编码器和测试环境不在同一系统，可以先运行 `python -B tools/media_fixtures.py create /path/to/ffmpeg`，再在项目根目录下指定 `SELENIS_FIXTURE_FFMPEG="$PWD/tools/media_fixtures.py"`。实码用例逐块验证音量、时钟、伴随遮罩、自然结束及跳转后的 PCM 和画面。真实平台测试与计时须分别记录。行为对照来自同项目 Selenis 的 sound_resources.cpp、audio_vorbis.cpp、audio.cpp、runtime.cpp 的视频装载入口、video_decoder.cpp 和 video_theora_color.hpp。
