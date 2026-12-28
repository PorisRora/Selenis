# Selenis Rust Android 宿主

本目录保留原 Selenis 启动器、主题、首页、应用图标、Android 生命周期、SAF 授权、系统视频层与存档管理。Rust 提供新的 libselenis_android.so，Serica-Rust 通过公开的 serica_rust_v1 接口独立加载。此处没有 C++ 播放器源码、游戏、私有 SDK、旧 APK 或签名材料。

## 本地合包

在 Linux 或 WSL 的 Selenis-Rust 根目录执行，Python 需 3.10 或以上。脚本只负责 Android 资源、Java、DEX、原生库及许可的装配。请先在相邻的两个源码目录中构建 arm64-v8a 目标库。下例使用已安装的 SDK、NDK 和 FFmpeg 头文件及动态库。自行重建 FFmpeg 时请使用下文的路径。

```sh
export SELENIS_TOOLCHAIN="${SELENIS_TOOLCHAIN:-$HOME/.local/selenis-toolchain}"
export ANDROID_NDK_HOME="${ANDROID_NDK_HOME:-$SELENIS_TOOLCHAIN/android/sdk/ndk/28.0.13004108}"
export SELENIS_FFMPEG_PREFIX="${SELENIS_FFMPEG_PREFIX:-$SELENIS_TOOLCHAIN/android/arm64-prefix}"
export SELENIS_FFMPEG_LIB_DIR="${SELENIS_FFMPEG_LIB_DIR:-$SELENIS_TOOLCHAIN/android/arm64-runtime-libs}"
export SELENIS_ANDROID_COMPANION_LIBS="$SELENIS_FFMPEG_LIB_DIR"
(cd ../Serica-Rust && bash tools/cargo.sh build --locked --release --lib --features gles --target aarch64-linux-android)
bash tools/cargo.sh build --locked --release --lib --features gles --target aarch64-linux-android
python3 -B tools/collect_android_notices.py
python3 -B android/build_qa_apk.py
```

第一条命令使用两个项目各自的工具脚本和离线缓存，通过 cargo tree 对照 Android 目标图。默认两个项目均启用 gles。构建选项有差异时，按实际值传入 --selenis-features 或 --serica-features，空字符串表示只使用默认特性。仅收集普通目标依赖，排除过程宏、测试和构建工具。Lua 从当前 mlua-sys 选中的 lua-src 包提取 5.1.5 版权注释，使用锁文件校验过的原始 crate 包。缺少独立许可文件的条目另见 rust/missing-license-files.json。输出目录仅允许更新上次生成且未被手改的清单。

第二条命令的参数如下。

| 参数 | 默认输入 |
| --- | --- |
| --player | build/target/aarch64-linux-android/release/libselenis_android.so |
| --serica | ../Serica-Rust/build/target/aarch64-linux-android/release/libserica.so |
| --notices | build/qa/notices，含 rust 子目录和项目许可 |
| --sdk | ANDROID_HOME、ANDROID_SDK_ROOT，或工具链的 android/sdk |
| --ndk | ANDROID_NDK_HOME，或 SDK 的 ndk/28.0.13004108 |
| --jdk | JAVA_HOME、工具链的 android/jdk-17，或本机 javac 所在 JDK |
| --companion-lib-dir | SELENIS_ANDROID_COMPANION_LIBS，或工具链的 android/arm64-runtime-libs |

工具链根目录取 SELENIS_TOOLCHAIN，缺省为当前 Linux 用户的 ~/.local/selenis-toolchain。SDK 需 API 36 或 35，以及含 d8、aapt2、zipalign、apksigner 的 Build Tools。NDK 使用 Linux x86-64 的 llvm-readelf。原生库所在目录可独立传入。打包过程不联网。

输出为 build/qa/android/Selenis-Rust-qa.apk 和同目录 identity.json。每次打包都在此目录内单独创建临时区、用户主目录、缓存、Java 临时目录和短期签名。进程正常结束后临时区删除。重复合包的签名不同，无法作为先前安装的更新。默认应用 ID 为 org.selenis.rustqa，可与 org.selenis.player 并存。启动器类名和 JNI 包名保持原样。--variant baseline 与 --variant diagnostic 分别使用 org.selenis.rustbaseline 和 org.selenis.rustdiagnostic，输出分置于 baseline 和 diagnostic 子目录。参数只控制安装身份和名称，选择诊断库仍需显式指定对应的 --player 与 --serica。需要在已装 QA 包的设备上并排测试另一份干净包时，可用 --variant trial，输出到 trial 子目录，包名为 org.selenis.rusttrial。各应用的私有数据与目录授权独立。使用隔离存档和测试副本，避免共享模式触及原游戏的存档。脚本不安装、不卸载、不上传。

## 宿主合同

- 唯一导出入口为 org.selenis.player.LauncherActivity。首页使用播放器主题，游戏目录通过 SAF 授权。没有测试用预置书库或快捷入口。
- 宿主进程内用 SelenisHost.launchIntent 和 LaunchConfig 选择 gamePath 或 documentTree。播放器 Activity 保持非导出。目录模式与 SAF 模式沿用相同的 Rust 挂载规则，传入的描述符仅在同步调用期间借用，Rust 必须复制需要保留的文件句柄。无法随机读取的文档沿用原授权和镜像流程。
- 默认私有存档根为应用 files/selenis 下的每作独立目录。归属清单位于根目录，数据位于 save 子目录。Rust 宿主使用 SaveStore::open_native_saves(root, "save")。手动导入、导出与直接兼容目录由原存档界面控制。
- jni.json 记录 11 个 Activity 原生方法、3 个 FullscreenMovie 原生方法和 5 个 Java 回调。构建同时检查 javap 描述符、静态或实例接收者与 Rust 动态导出。consumer-rules.pro 供需要代码收缩的外部宿主使用。本脚本使用 D8，无额外收缩阶段。

### 隔离库迁移

- 从游戏目录导入时，启动器先检查文件列表是否完整，再显示待覆盖的文件和需要移除的旧缩略图。若发现同名冲突、目录仍在加载或提供方报告错误，请重新扫描。
- 选“手动导出”后请保留整个备份文件夹，包括 `Selenis-backup-v1.index`。索引记录相对路径、大小和摘要，以便恢复自定义文件。选“从其他文件夹手动导入”时指向该备份目录。恢复按文件合并，未选中的槽继续保留。
- 批量导入使用启动器私有的 `SaveManager.nativeCommitImport([B[B[B)V`。原生存档层在同一存档库锁下验证候选并记录回滚信息。中断后如提示有未完成的写入，请先用隔离模式打开该作一次。第三方宿主沿用 `jni.json` 中的接口，无需实现此启动器方法。
- 体检只读取小型启动文件。大文件、深层脚本及散装模型可按名称参与判断。流式卷成功挂载后再回收已知的过期卷副本。

## 依赖与来源

Java 和品牌资源来自同项目 Selenis/android/standalone/src/main 与 Selenis/android/host/android/engine，合并到一个 src/main。版本信息从当前 AndroidManifest.xml 获取。去掉旧预览分包、旧签名查找、旧 C++ 工程入口及不再使用的依赖清单。保留显式外部库加载顺序，默认通过 Android 链接器解析实际动态依赖。

脚本从目标 Rust 两库的 DT_NEEDED 递归选择五个 FFmpeg 共享库，只有依赖图实际引用才装配 GNU libiconv 或 libc++_shared。其他非系统依赖必须明确核对。native-sources.json 与 notices/ 来源于同项目 Selenis 的 FFmpeg 6.1.1、GNU libiconv 1.17 和 Android NDK r28 对应记录。替换原生运行库时必须同时核对其版本、构建配置和来源。APK 内的 native-sources.json 另记录使用的动态库散列。构建清单保留所有 APK 成员的散列及临时公钥证书指纹。此 QA 装配不包含发行所需的完整对应源码，不产生发布结论。

## 1.0.0 正式版

发行版应用 ID 为 `org.selenis.player`，版本号 1.0.0，versionCode 8。可覆盖同一证书签署的 0.1.3（4）及同签名的 0.2.0（5 或 6）、0.2.1（7）。升级前保留隔离存档的导出副本。卸载会丢失应用私有数据。对拍记录和实体机验证须分别确认。

沿用上文的两个锁定工作区，先用对应源码包在空目录运行 `bash rebuild-lgpl.sh <输出目录>`。设置 SELENIS_FFMPEG_PREFIX 为其中的 sysroot/usr，SELENIS_ANDROID_COMPANION_LIBS 与 SELENIS_FFMPEG_LIB_DIR 为其中的 arm64-v8a。构建两个 Android 目标库后重新收集许可。

```sh
python3 -B tools/collect_android_notices.py
python3 -B android/build_release_apk.py
```

签名环境须事先提供 APK_KEYSTORE、APK_KEY_ALIAS 及 APK_KEYSTORE_PASSWORD。私钥放在仓外。发行路径核对既有证书，拒绝临时证书、意外依赖和缺失的许可。只写入空的 `build/release/1.0.0`。独立的 QA 脚本只会生成隔离应用，不能覆盖正式版。

装配程序以独立包名编译第三方宿主示例，通过 R8 生成 DEX，按实际方法定义核对 14 个原生入口和 5 个回调。另核对正式包中的 DEX、签名、ABI 和压缩包清单。[第三方接入](HOST.md)列出 SDK 内容与 Serica 接口边界。最终分发还需随包提供匹配的播放器、模型库源码与 FFmpeg 对应源码。
