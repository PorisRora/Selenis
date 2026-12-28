# selenis-content

只读资源、脚本文档、原生存档和隔离存储。公开项统一从 `selenis_content` 导出，失败返回 `std::io::Result`。子包不执行 Lua，不持有场景、播放器或设备对象。最低 Rust 1.89，磁盘存储用标准库文件锁。

## 挂载与体检

- 私有目录用 `PackagedGame::open(dir, "ANDROID")`。Windows 可以首选 `"WINDOWS"`。缺少首选区段时使用另一区段，保留大小写。启动入口读取 `game.boot`，有效配置读取 `game.display`，完整配置读取 `game.ini`。
- SAF 用 `PackagedGame::mount(Some(mirror), preferred, extra_paths, documents)`。无镜像时传 `None`。每个文档提供显示名和调用方复制的只读 `File`，所有权交给挂载。Unix 定位读取不改变共享游标。管道和未知大小的流无法挂载。
- 选择 root.pfs 或唯一的主包。覆盖顺序为松散启动文件、system、movie、含 PSB 的 image/fg、显式额外包、数字分卷降序、主包。大小写仅用于分卷选择和包内同名冲突检查。资源查找保持原始大小写，反斜杠归一化为斜杠。
- `Arc<Resources>` 可跨线程共享。索引在挂载时合并，减少热路径逐层查找。空文件也能覆盖低优先级文件。命中后读取失败会返回错误。包只读头和目录，单个包最多 4 GiB，目录最多 16 MiB、131072 项。保持底层目录与文件不变，挂载期间不支持外部修改。
- `read` 整读上限 64 MiB。`open` 返回独立拥有的 `ResourceStream`，支持 `Read`、`Seek` 和每次至多 64 KiB 的 `read_at`，位置与大小均按字节。各克隆有独立游标，销毁挂载不会中断已打开的流。
- `game.inspect()` 仅做 Android 静态体检。只识别已知框架的可执行语句，跳过注释和长字符串。强制 Windows 脚本需要 PC 主表，语言变体缺失单独报告。PSB 只检测前 8 字节及最小长度，镜像空占位只用于体检。模型解释与真实可用性由外部动态立绘接口负责。

## Android 自动选用 PC 界面

选择 `ANDROID` 时，体检和启动共用挂载后的只读资源。仅在识别出按平台动态选表的启动脚本后才检查以下情况。已有可用的 Android 配置、脚本指定的平台和用户补好的表优先。

- `ready_pc_tables` 表示整组 Android 表缺失。用包内 Windows 主表与语言表提供对应的 Android 资源名。逻辑尺寸取 Windows 表与 INI 一致的值。
- `ready_pc_ui` 表示 Android 表指向的界面目录完全缺失。两套表的逻辑尺寸相同时，仅在内存中替换主表的界面目录，沿用 Android 语言、影片和缓存配置。

使用第二种方式时，如果 Android 影片目录也整个缺失，播放器会核对两套表中的影片标识和文件名。标识和文件名都一致、且包内有可识别的 PC 影片时，播放请求可使用该文件。原文件优先，文件枚举、透明遮罩和存档内的资源名保持不变。

两种情况都需要核对默认语言和已有语言表中的标题、正文、存档、读档、设置首页图片。仅核对静态路径和非空资源，不执行 Lua，也不保证后续剧情的所有素材可用。配置含动态表达式、资源残缺或无法确定时，保留原有体检结论。该处理不更改系统标识、触摸策略、存档命名和原文件。

## 脚本与编码

`decode_script_with_ini(bytes, source, charset, tag_ini)` 选择 ASB 或原生 IET 前端。输出标签、零基索引、物理字节偏移和警告。条件链生成隐藏跳转，Lua 段保留原始正文，运行时负责加载和标记执行状态。IET 支持行标签、别名、预处理、注释和转义。未支持的结构循环会返回错误。工具便捷入口 `decode_iet` 使用 UTF-8 原生扫描器，没有另建历史 PEG 严格语法分支。

`EngineCharset` 的 0 与 2 分别选择 CP932 与 UTF-8。物理 system.ini 编码由调用方指定，打包启动默认 UTF-8。传统日文编码使用 encoding_rs，少数字符映射可能与平台 iconv 有差异。Lua 字节串和 BOW 字段通过 `lossless_text` 与 `lossless_bytes` 成对传递，保留 NUL 与任意二进制内容。Pluto 数据图只接受布尔、有限数、字节串、表及标量永久标识。表按零基编号，支持共享和回环。字符串长度字段可选 4 或 8 字节，导入必须完整消耗输入。

## 存档与发布

- `decode_bow_archive` 与 `encode_bow_archive` 使用 BOWS、BOWG、BOWX v1003 小端格式和 zlib，解压上限 32 MiB。以根区段范围二分归属子帧，避免逐区段重扫所有帧。修改已加载文档时用 `set_section` 替换已知字段，其余区段原样保留。BOWG 全历史可另行调用 `bounded_bow_history` 取得运行时子集。
- `SaveStore::memory()` 不接触磁盘。`SaveStore::new(root)` 要求宿主明确指定绝对路径。`open_native_saves(root, subdir)` 支持根下选定目录。此时接口参数是所选目录内的相对键，归属清单仍保留在根目录。Android 私有模式传入每作目录和子目录 `save`。只允许受信任的应用专属目录或隔离副本，外部进程不可并发替换路径。目录租约与进程内互斥锁保证单一写入者，所有克隆共享租约。已有未知文件不自动取得写入权。
- `write_group` 一次发布 1 至 5 个相关文件。先持久化完整日志，再逐文件原子替换并更新归属清单。中断后释放所有句柄，重新打开同一目录完成恢复。检测到目标与新旧两代均不匹配时拒绝覆盖。此协议不能让未参与锁的第三方进程同时观察整个文件组。删除与改名使用独立的移动日志类型，中断后须由本实现恢复。
- `StorySlotStore` 在发布前检查 BOWS。存档目录合计上限 64 MiB。`slot_thumbnail` 用像素中心最近邻采样，`screenshot_image` 用双线性采样和像素单位锚点。输入必须明确关联、直通或 RGBX 透明度，输出为直通 RGBA8。`encode_slot_png` 以无滤镜、无压缩的 DEFLATE 数据块写出确定性 PNG，默认上限 8 MiB。`read_png_comments` 检查所有块的 CRC，只提取普通 tEXt。

## 对照与验证范围

实现依据为同项目 Selenis 的 packs.cpp、file_packs.cpp、packaged_game.cpp、game_inspection.cpp、iet_native.inc、asb.cpp、native_bow_serializer.cpp、lua_pluto.cpp、isolated_file_store.cpp 和 slot_images.cpp。未引用私有 SDK 或单作资源。合成用例位于 tests/content.rs 与存储模块，临时数据仅在项目 build/tmp 的独立目录创建。实际兼容性、平台运行及性能结论以对应环境的独立验证记录为准。
