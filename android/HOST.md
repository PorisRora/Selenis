# Selenis 1.0.0 · Android 宿主接入

支持 Android API 28 及以上的 arm64-v8a 应用。Selenis 1.0.0 和 Serica 1.0.0 均以 Rust 重写。Serica 提供独立 ABI，入口为 `serica_rust_v1`，旧 C++ 同名库与此版本的二进制接口不兼容。请整组更新，保留旧存档的独立备份。

## 最小接入

1. 将本包的 `java`、`jniLibs`、`assets`、`res` 分别并入应用主源集。合并清单中的播放器 Activity 与相应权限。保留类的包名和 `android:exported="false"`。应用 ID 可自行选择。
2. 启用 R8 时将 `consumer-rules.pro` 加入收缩规则。14 个原生方法和 5 个宿主回调的完整签名见 `jni.json`。升级时请同步替换 `FullscreenMovie.java` 与收缩规则。新增的 `control` 回调用于调节全屏影片的音量、声像和播放位置，原有方法签名不变。
3. 通过系统目录选择器取得目录树 URI，按返回的 flags 保留读取授权。优先使用应用隔离存档。共享目录需另行取得所需权限，普通文件路径也必须能由应用读取。

```java
SelenisHost.LaunchConfig game = new SelenisHost.LaunchConfig()
    .documentTree(treeUri)
    .frameRate(0)
    .pcTouchCompat("auto");
startActivity(SelenisHost.launchIntent(this, game));
```

游戏内容和存档均由使用者提供。首次使用前可在后台线程调用 `SelenisHost.prepareAndInspect` 体检。体检只检查可识别的资源条件。版本 1 响应中可选的 `missing_ui_root` 表示所选主表明确指定了界面目录，而最终挂载索引在该目录下没有文件。宿主可提示菜单可能缺失，仍以 `can_launch` 为启动依据。动态路径、语言表覆盖及运行时别名无法靠静态体检完整判断。

### 调试浮层

传入布尔值 `SelenisPlayerActivity.DEBUG_HUD` 后，标题区可拖动，轻触可展开性能详情。独立版沿用本次启动时的主题。第三方宿主可选传入 `DEBUG_PALETTE`，其值为长度 8 的 `int[]`，依次为浮层底色、凹面色、主文字、次文字、强调色、轮廓色、分隔线色、深色标记。前七项为 ARGB，末项为浅色 0 或深色 1。不传时使用独立的深色调试样式。浮层不修改游戏画面或帧率。

## 库与进程

播放器的五个 FFmpeg 依赖依次为 libavutil、libswresample、libswscale、libavcodec、libavformat，随后加载 libselenis_android。默认让 Android 链接器处理依赖。兼容入口还认识早期的 libiconv 和 libc++_shared，当前七库交付不需要它们。

第七个库 libserica.so 按需加载。纯二维游戏可省略这个文件。包含模型的游戏需要兼容的提供库才能显示相应演出。显式指定请在首次加载前调用 `configureLibraryDir`、`configureLibraryPaths` 或 `configureSericaPath`。使用受信任且系统允许加载的应用库目录。不要从游戏目录或外部共享存储装载可执行程序。改名或分目录时仍须保留依赖的 SONAME 和正确的加载顺序。

`LaunchConfig.sericaLibraryPath("")` 仅禁用本局。全局配置影响后续启动。已加载的库不能在进程里任意替换，变更绑定前需结束使用者并检查返回结果。切换已装载的提供库请重启进程。

发布衍生包时，应一并提供许可、实际修改后的对应源码及 FFmpeg 可重建材料。仓库中的开源许可适用于播放器代码，游戏资源与授权另行取得。
