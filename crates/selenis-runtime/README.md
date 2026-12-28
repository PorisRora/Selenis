# selenis-runtime

该包持有一份游戏状态和一个 Lua 5.1 虚拟机。游戏资源与存储由同级 `selenis-content` 提供，绘制、设备音视频、平台窗口和模型由宿主实现。运行时自身使用 Rust 并禁止 unsafe。Lua 由 mlua 的 lua51 与 vendored 功能构建。

## 宿主接法

1. 用 `PackagedGame` 打开明确选择的游戏，把宽高、节名和脚本编码填入 `Options`。有存储时，用同一个 `SaveDataPath` 生成 `SaveStore::open_native_saves(path.store_root(), path.directory())`，从 `Host::save_path` 返回它。存储只接收目录内的相对键。测试用 `SaveStore::memory()`。
2. 在游戏线程调用 `Runtime::new(resources, saves, host, options)` 和 `boot(&game.boot)`。脚本文件依次按原名和追加 .iet 查找。ASB 的正文按 UTF-8，IET 使用配置字符集。脚本内 lua 块在首次加载该文件时运行，留下空的已处理块用于定位。
3. 按时间顺序提交 `input(Input)`，每轮调用一次 `tick(delta_ms)`。坐标单位是舞台像素，时间单位是毫秒。宿主只把有效的游戏时间传进来。暂停或输入丢失时投递 Cancel 或 Focus(false)。触摸释放沿用最后一个移动采样。开启 `Host::pc_touch_compat` 会在单击处理器安装同帧零毫秒输入等待时，检查原 rollout 监听仍有效再延后一轮清除。
4. `frame()` 返回共享的不可变图层列表。绘制顺序从后到前。`Draw.bounds` 是局部坐标，`crop` 是源纹理像素，`clip` 在舞台坐标中，`transform` 已合成父节点。文字和图像交给宿主按同一坐标绘制。转场需要同时采样 `transition.previous` 与当前列表。即使 revision 不变，也须检查转场进度、视频和模型的动态内容。
5. `status()` 描述调度状态，`position()` 返回文件和下一条指令的索引。Stopped 仍接收菜单事件，Finished 是根脚本结束，Quit 是脚本主动退出。退出前可调用 `flush()` 保存系统和全局变量。运行时析构会撤销未决弹窗，停止所持有的媒体并释放模型。

### 同步调用和资源寿命

- Lua 只能从同一游戏线程执行。宿主回调不能重入 Runtime。所有输入、已完成的媒体事件和脚本块经一个调度器处理。标签在展开美元表达式后再经过脚本过滤器。Lua 直接提交的标签带行号 -1，可以在过滤器内发替换命令。
- `call` 同时挂起游标、未完成等待、局部变量和 FIFO。返回时恢复原调用者。未命中目标不清空队列。无效的直接 Lua 调用通过 mlua 的受保护边界返回错误。旧版按日志结束的缺资源命令和加载期 Lua 错误仍按该路径记录。未知标签先查宏，再记录来源。
- `lyc`、`lyprop` 等在 NEXT 准备，`flip` 显式发布。零号转场立即发布并等待下一时钟。交叉淡化和规则转场另持上一组图层。相同图像、文字和节点通过 Arc 共享。宿主需要在资源被替换前消费该帧的 actor/video 标识。旧帧的绘制描述不会延长设备对象的生命周期。
- 频道键为 `bgm`、`se:{id}`、`video:{id}` 和全屏 `video`。音量和声像分别为 0 到 1、-1 到 1。系统音量与原始增益相乘后才限幅。宿主负责解析实际媒体扩展名、循环、伴随流和解码。完成回调依附于当次播放实例。
- `Host::begin_dialog` 同步返回结果或返回 None 并持有 ticket。异步完成在游戏线程调用 `finish_dialog(ticket, button, text)`。button 0 确认，-1 取消。最大字符数按 Unicode 标量计算，0 不额外截短。CP932 无法编码时保持原 ticket，允许重试或取消。成功后 `cancel_dialog` 幂等移除平台提示。
- `Host::emote_version` 返回 deferred 时不安装三项 E-mote 方法，空串保留禁用接口。启用时，模型文件列表最后一项为主模型。自动进度按可见 actor 去重，首帧为 0，后续间隔最多取 1000 毫秒，以 f32 乘 0.06。脚本手动 progress 独立转发。clone 由运行时分配新 id 后交给宿主，Lua 克隆代理拥有释放责任。assignState 的参数是来源 actor id。

### 输入、菜单与回看

- 等待归当前脚本位置所有。临时处理器切入、返回时保留原期限。可点击等待真正解除时，先公布状态 0，让 `onClickWaitOut` 读取原等待原因，然后清理。普通定时等待不发这个回调。
- 转场中的图层事件有独立的数量和字节上限。转场结束时，过滤器先看到最后到达的事件。处理器按调用栈恢复，单个事件的消费结果只影响相应输入。媒体、图层删除和按键的执行边界分别保留。
- `lyevent` 对容器执行 enable 或 disable 时更新已有下级控件。init 和 reset 只改指定层。仅属性变化的两份图层共享事件登记。同名层被替换后，旧层只保留原监听。
- `debugSkip` 在脚本的等待点比较索引。0 关闭，显式索引可以大于当前文件长度，单纯文件结束不视为成功。基于行号的查找要求完全命中，失败再查标签。未命中时保留原目标。追赶目标期间继续推进脚本和时间，保留已发布画面，暂不发布中间文字或执行新的翻页、转场。到达目标或 stop 时清掉目标，在内存中重建 BOWS，恢复保留的图层和循环音频，再调用 `onDebugSkipOut` 并结束该次执行。不会借用用户存档。见 [回看测试](tests/debug_skip.rs)。
- 退出自动播放按 `stopbyclick` 选择键位组 10 或 11，命令快进使用组 13，按住快进使用组 14。退出按键由当前模式消费，不会再次推进对白。标准 BOWS 第 57 节保存点击停止策略，缺少该字段的旧 Rust 补充数据默认允许点击停止。
- `sceout` 隐藏当前页。后续等待不会重新显示旧字，`rp` 换页后新文字可正常显示，包括由其他消息层负责点击等待的姓名栏。见 [输入与文本测试](tests/runtime.rs)。
- `avoid` 配置临时遮罩。已配置的角色 15、16 分别进入和退出。宿主应实现 `Host::set_output_muted`，在混音后静音，保持播放时钟。当前支持 windowbutton 为 0 的常规场景，启用时不接受嵌套存读档。见 [遮罩测试](tests/avoid.rs)。

### 存取与失败边界

- `save_to_memory()` 和 `load_from_memory(bytes)` 处理 BOWS v1003。具名存档额外调用 onSave/onLoad。原版区段保留调用栈、变量、登记事件、音频命令、文字和图层描述。未知区段保留。SR01 是 Rust 扩展，保存时钟、两组图层、动画进度和模型快照。原区段有变更时改用原区段重放。扩展标记只用于发现过期状态，不能用于身份认证。
- 系统和全局数据使用 system.dat 与 saveg.dat。故事档不覆盖当前 g.、s. 和 ini. 状态。具名写入交由 SaveStore 成组发布。截图从宿主已经完成的直通 RGBA 帧生成。
- 载入先持有旧游戏状态、脚本位置、模型和播放位置。在临时状态验证脚本、资源及回调后发布。失败时恢复可达的 Lua 表、元表、过滤器和原资源，尝试撤销已发给宿主的媒体切换。回滚不覆盖函数私有 upvalue、第三方 userdata 内部副作用或外部系统操作。宿主失败也可能使恢复旧媒体失败，错误会保留该信息。
- Lua 虚拟文件只能通过资源和隔离存储访问。Pluto 支持标量、普通表、共享引用、循环和显式永久项。二进制 Lua 字符串通过无损字节表示交接。未开放本机脚本模块、系统命令执行或 Lua 字节码。

## 重构依据与未验证范围

以下位置对应同级旧版 `Selenis` 的静态源码，描述其项目实现。未将其扩展为所有官核版本的通用保证。

| 旧版依据 | 这里的取舍与代价 |
| --- | --- |
| src/runtime.cpp 的 ensure_script_program、process_current_impl 与 consume_script_frame | 用一个入口负责展开、过滤和路由。程序块保留 Arc，只有确需参数替换时才复制。预算耗尽时保留游标到后续帧。 |
| src/scripts.cpp 的 save_caller 与 next_block | 移动整个调用帧，避免业务代码分别复制队列和等待状态。调用深度上限为 32。 |
| src/runtime.cpp 的 edit_ordinary_layer 与 publish_ordinary_layers，src/layer_tree.cpp 的 find_path_child | 使用规范化路径与共享索引，降低反复查找数字别名和复制图像的成本。首次写入共享树仍会复制索引。动态帧仍需更新投影并生成绘制记录。 |
| src/variable_commands.cpp 的 get_layer_info、explode，src/variables.cpp 的 resolve | 多字段写入先验证生成键，再一起提交，避免为单次查询复制无关变量和调用帧。 |
| src/runtime_slots_impl.inc 的 encode_native_bows_slot 与 BowsLoadRollback | 保留旧式命令投影，附加运行时快照。完整快照和 Lua 表检查点仍有内存成本，未作实测性能结论。 |
| emote/src/emote_backend.cpp 的 display，src/runtime_emote.inc 的 create_emote_layer | 使用独立 actor 标识。自动推进与脚本主动调用分开，重复显示不重复推进。 |
| src/dialog_commands.cpp、src/input.cpp 和 src/runtime.cpp 的 advance_touch_release | 显式区分待确认、取消和失效票据。PC 触摸兼容性由宿主选择。 |

目前仍须通过各版本实档、实际脚本、桌面、Android 模拟器和物理设备分别验证。组离屏合成、任意着色器常量和纹理、文字禁则与纵排、完整历史滚动和音声回放、跨引擎模型状态与第三方 Lua 对象恢复未覆盖全部旧版行为。bindSurfaceAsync 在游戏线程按帧分批请求宿主预载，解码线程与缓存淘汰由宿主决定。兼容用例位于 [tests](tests/) 下，只使用合成脚本和内存存储。

## 图像资源查找

图层、蒙版、规则转场、滑块、采样器和预载共享图像候选顺序。先用 MagicPaths 展开别名，再依次尝试原名、`.png`、`.PNG`、`.jpg`、`.jpeg`、`.JPG` 和 `.JPEG`。绘制记录持有实际命中的资源键。异步请求在入队时固定别名解析结果，后续别名变更只影响新请求。文件存在性查询和普通文件读取仍按完整文件名处理。媒体文件交给相应的宿主解析器，不继承图像后缀规则。

静态依据为旧版 `Selenis/src/image_loader.cpp` 的 `ImageLoadRequest::next_candidate`、`decode_bytes`，以及 `runtime.cpp` 的 `layer_reader` 和 `rclick` 配置。旧桌面回放在脚本省略扩展名时仅查原名，日志中出现图像不可用且只剩舞台外的文字图层。新增 `tests/surface_paths.rs` 用合成资源区分别名解析、文件存在性、大小写优先级、解码错误和发布后渲染键。实际语言、目录和视频后缀由游戏脚本及它选中的配置表决定。

