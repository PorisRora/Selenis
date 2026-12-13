# Android 宿主集成指南（第三方启动器 / 插件式加载）

本文说明外部 Android 启动器或宿主 App 如何集成 **Selenis（素月）** 的 `arm64-v8a` 原生运行时（`libselenis_android.so` 及配套库），并由宿主自行管理 `.so` 存放路径。

---

## 1. 包含的 9 个 `arm64-v8a` 动态库与依赖顺序

从 GitHub Release 下载 `selenis-v*-android-arm64-jniLibs.zip`，解压后包含 `jniLibs/arm64-v8a/` 下全部 9 个 **16 KiB 页对齐** `.so`、`java/` 下的全部宿主 Java 源文件、`proguard/consumer-rules.pro`（R8 / ProGuard 保留规则）以及 `notices/` 下 38 份开源许可声明：

| 加载顺序 | 库名（SONAME） | 类型 | 说明 |
| :---: | :--- | :--- | :--- |
| 1 | `libc++_shared.so` | 必需 | Android NDK r28 C++ 共享标准库 |
| 2 | `libiconv.so` | 必需 | GNU libiconv 1.17（Shift-JIS / GBK / UTF-8） |
| 3 | `libavutil.so` | 必需 | FFmpeg 6.1.1 基础库 |
| 4 | `libswresample.so` | 必需 | FFmpeg 6.1.1 音频重采样 |
| 5 | `libswscale.so` | 必需 | FFmpeg 6.1.1 视频缩放与色彩转换 |
| 6 | `libavcodec.so` | 必需 | FFmpeg 6.1.1 编解码器 |
| 7 | `libavformat.so` | 必需 | FFmpeg 6.1.1 容器解封装 |
| 8 | `libselenis_android.so` | 必需 | Selenis 主引擎（内置 `$ORIGIN` RUNPATH，导出 14 个 JNI 接口） |
| 按需 | `libserica.so` | 可选 | [Serica](https://github.com/PorisRora/Serica) E-mote 动态立绘库，仅当游戏存在 PSB E-mote 资源且未禁用时按需 `dlopen` |

> 若宿主自身已打包相同兼容版本的 `libc++_shared.so` 或 FFmpeg 库，可仅覆盖部分 `.so` 路径；若宿主不需要 E-mote 动态立绘，可不附带 `libserica.so`。

---

## 2. 推荐接入方式：使用 `SelenisHost` 公开门面（Java / Kotlin）

1. 将本仓库 `android/host/android/engine/src/main/java/com/tyranor/runtime/selenis/` 下的全部 Java 源文件纳入你的 Android 工程（含包内诊断类 `HostWarning`）；
2. 在 `AndroidManifest.xml` 中注册 `com.tyranor.runtime.selenis.SelenisPlayerActivity`，并**保持 `android:exported="false"`**（安全约束见第 5 节）；
3. **Release 混淆 / R8 规则（必选）**：将 `android/host/android/engine/consumer-rules.pro`（亦随 `jniLibs.zip` 中的 `proguard/consumer-rules.pro` 提供）加入宿主的 `proguardFiles` / `consumerProguardFiles`，防止 R8 裁剪或改名 `presentDialog`、`onNativeExitRequested` 与 `FullscreenMovie.update` 等原生回调。

### 场景 A：标准 `jniLibs/arm64-v8a/` 打包（最简单）

把 9 个 `.so` 直接放进 `src/main/jniLibs/arm64-v8a/`，调用 `SelenisHost` 启动即可：

```java
Intent intent = SelenisHost.launchIntent(context,
        new SelenisHost.LaunchConfig()
                .gamePath("/path/to/game")         // 或 .documentTree(safTreeUri)
                .saveDataPath("/path/to/saves")    // 可选：指定共享存档目录
                .title("My Game")
                .allowSerica(true)
                .backAction(SelenisPlayerActivity.BACK_ACTION_GAME_KEY)
                .pcTouchCompat(SelenisPlayerActivity.PC_TOUCH_COMPAT_AUTO)
                .debugHud(false));
context.startActivity(intent);
```

### 场景 B：宿主自定义插件 `.so` 目录（运行时动态安排路径）

```java
File pluginSoDir = new File(context.getFilesDir(), "cores/selenis/arm64-v8a");

// 方式 1：在首次 inspect() 或启动之前统一配置整个目录（推荐）
// 将按 SelenisHost.nativeLibraryLoadOrder() 顺序加载目录内存在的 .so，
// 且保持 libserica.so 为自动发现模式（同目录优先 -> 默认命名空间回退）。
SelenisHost.configureLibraryDir(pluginSoDir);

// 方式 2：也可以通过 LaunchConfig / Intent 传给尚未加载内核的独立进程 SelenisPlayerActivity
Intent intent = SelenisHost.launchIntent(context,
        new SelenisHost.LaunchConfig()
                .gamePath("/path/to/game")
                .nativeLibraryDir(pluginSoDir));
context.startActivity(intent);
```

### 场景 C：按库精确覆盖路径（复用宿主已有 FFmpeg / `libc++_shared.so`）

```java
Map<String, File> overrides = new HashMap<>();
overrides.put("libiconv.so", new File(coreDir, "libiconv.so"));
overrides.put("libselenis_android.so", new File(coreDir, "libselenis_android.so"));

// 未出现在 overrides 中的库自动沿用宿主默认命名空间；第 2 参数单独指定 libserica.so（传 null 则走自动发现）
SelenisHost.configureLibraryPaths(overrides, new File(emoteDir, "libserica.so"));

// 如需显式禁用 E-mote 加载，可传入空字符串；如需恢复自动发现（在 libserica.so 尚未加载前），传入 null：
// SelenisHost.configureSericaPath("");
// SelenisHost.configureSericaPath(null);
```

### 场景 D：启动前只读体检（SAF 目录）

```java
// 若使用自定义 .so 目录，请务必在首次 inspect() 之前先调用 SelenisHost.configureLibraryDir(...)
// 在后台线程执行。cancelled 是宿主维护的取消标志。
GameInspection report = SelenisHost.inspect(context, safTreeUri, () -> cancelled);
if (report.transportState == GameInspection.TransportState.LOCAL_VOLUMES_REQUIRED) {
    // 向用户展示 report.detail，取得同意后再在后台调用
    // report = SelenisHost.prepareAndInspect(context, safTreeUri, () -> cancelled);
}
if (report.canLaunch) {
    // 静态检查通过。report.hasEmote 指示是否检出 PSB 资源。
}
```

体检和启动使用同一个生效的 `system.ini` 配置节。遇到不支持的选项或无效配置时，`blocked_startup_configuration` 会指出问题字段。静态检查不会运行脚本，不能保证所有剧情可通关。

能随机读取的 PFS 只传只读文件描述符。如果提供方只支持顺序读取，快速体检会返回 `LOCAL_VOLUMES_REQUIRED` 和 `canLaunch == false`。此时还没有完整的内核判定，不能据此认定缺卷、缺表或不含 E-mote。准备分卷时只在宿主私有目录创建副本，要求单卷不超过 4 GiB 并预留 16 MiB 可用空间。提供方未给出可靠长度或修改时间时，副本只在本次挂载期间有效，启动时需要重新读取。跳过体检直接启动也可能复制分卷，请提前告知用户磁盘开销。

`SelenisHost.documentCacheBytes(context, tree)` 返回该授权目录的可清理资源字节数。用户确认后在后台调用 `SelenisHost.clearDocumentCache(context, tree)`，再重新体检。清理与同目录体检串行，当前进程有游戏或存档传输占用时抛出 `IOException`。多进程宿主需自行协调。清理只涉及私有的资源镜像与分卷缓存，保留原目录、授权和存档。

---

## 3. 进程级冻结、多游戏切换与 Serica 约束

Android 进程不支持安全卸载或热替换已映射的同名原生库（SONAME），因此运行时采用明确的进程级冻结策略，**不会静默忽略冲突配置**：

1. **首次加载即冻结（含部分失败保护）**：
   - 一旦进程中任意一个托管 `.so` 完成 `System.load()` / `System.loadLibrary()`（例如调用了 `SelenisHost.inspect()` 或启动过一局游戏），当前进程的加载方案即冻结。
   - 后续重复传入**相同**规范路径的配置属于幂等操作，允许通过；若传入**不同**的 `nativeLibraryDir` 或覆盖表，会立即抛出 `IllegalStateException`（提示需要新进程，例如为 `SelenisPlayerActivity` 配置独立 `android:process`）。
   - 首次加载前若已配置 `configureLibraryPaths(...)` 逐库覆盖，通过 Intent 传入冲突的 `NATIVE_LIBRARY_DIR` 也会抛出 `IllegalStateException`，不会悄悄清空覆盖表。
   - 若多库预加载在中途失败，异常消息会标明失败的 SONAME 并冻结原方案，仅允许修复后按原方案重试（跳过已映射库）或重启进程，避免混用两套同名依赖。
2. **`libserica.so` 的纯 2D 延后加载、会话隔离与并发保护**：
   - 启动纯 2D 游戏（无已挂载 PSB E-mote 资源）时，内核采用延后加载（不触发 `dlopen("libserica.so")`），`engine.getEmoteVersion` 等 E-mote 方法保持 `nil`（与独立版随包带 `libserica.so` 时行为一致）；因此同一进程在后续启动 E-mote 游戏前仍可自由切换 `configureSericaPath(...)`。若第三方宿主刻意省略了 `libserica.so` 且存在旧脚本依赖不可用桩（返回空串 `""`），请显式传入 `LaunchConfig.allowSerica(false)` 或调用 `SelenisHost.configureSericaPath("")`。
   - **单局禁用 vs 进程级禁用**：
     - `LaunchConfig.allowSerica(false)` 与 `LaunchConfig.sericaLibraryPath("")` 均**仅作用于本局会话**，不会修改进程级 Serica 配置（无论冷进程还是已加载 Serica 后，下一局使用默认配置时行为完全一致，都会恢复按进程配置启用），且 `allowSerica=false` 时无论自动还是显式触摸模式都会跳过 PSB 资源探测。
     - 如需对整个进程禁用 Serica，请显式调用 `SelenisHost.configureSericaPath("")`。
   - **并发启动与统一入口保护**：
     - 任一允许 Serica 的会话在进入准备阶段（SAF 挂载、`nativeCreate`）至会话销毁期间会持有 Serica 绑定租约；在此期间，其他并发启动请求、`SelenisHost.configureSericaPath(...)` 与直接调用公开 JNI `SelenisPlayerActivity.nativeSetSericaPath(...)` 均受同一套租约约束，尝试切换到不同绑定时会被拒绝（启动抛 `IllegalStateException`，setter / JNI 返回 `false`），并在 `nativeCreate` 前再次校验绑定一致性。
     - 一旦某一局 E-mote 游戏真正加载了 `libserica.so`，该库将在进程内常驻：后续会话重申同一规范路径幂等放行，切换到另一不同绝对路径会抛出 `IllegalStateException`（需要新进程）；`configureSericaPath(...)` / `nativeSetSericaPath(...)` 仅在原生层接受后才更新 Java 状态，被拒时返回 `false` 且不污染已有状态。

---

## 4. 纯 JNI / 自定义宿主直接调用参考（11 + 3 导出符号）

如果宿主直接加载 `libselenis_android.so` 而不经过 `SelenisHost`：

1. **严格按第 1 节 1→8 顺序**对自定义路径下的依赖库调用 `System.load(absolutePath)`（若库位于 App 自己的 `nativeLibraryDir`，直接 `System.loadLibrary("selenis_android")` 即可）。
2. **`nativeSetSericaPath(byte[] path)` 参数约定**：
   - 传入 **`null`**：恢复自动发现模式（仅在 `libserica.so` 尚未加载，或已以自动模式加载时返回 `true`）；
   - 传入 **空数组 `new byte[0]`**：显式禁用 `libserica.so` 加载（已加载后返回 `false`）；
   - 传入 **非空 UTF-8 绝对路径**（以 `/` 开头、不含 NUL、长度 ≤ 4096 字节）：严格只加载该路径，**不会**回退到默认命名空间（若已加载，仅当指向同一规范路径时返回 `true`，否则返回 `false`）。
3. **自动发现模式的回退顺序**（未调用显式设置，或调用 `nativeSetSericaPath(null)` 恢复后）：
   - ① 通过 `dladdr` 读取已加载 `libselenis_android.so` 所在目录，优先尝试同目录下的 `libserica.so`；
   - ② 若同目录文件不存在、无法打开或 ABI 不兼容（不兼容句柄会被 `dlclose` 释放），继续回退到默认链接器命名空间 `dlopen("libserica.so")`。

### 与存档管理互斥

同一进程中，播放器在准备挂载前为本局隔离目录申请独占访问，直到原生会话销毁后释放。自行管理隔离库存档的宿主应在后台线程以同一隔离目录调用 `SelenisPlayerActivity.reserveSaveTransfer(store)`，使用 Java 的 try-with-resources 将返回的 `StoreLease` 保持到读写和核验结束。目录按规范路径区分。其他进程和绕过 Activity 的外部写入方需另行协调。

等待超时或线程被中断时，申请会抛出 `IOException`，调用方应取消操作并稍后重试。`awaitSessionClosed()` 只观察当前会话，超时或中断会抛出 `IllegalStateException`，返回后也不能阻止新的游戏启动。

剧情槽与全局数据分开提交。剧情已落盘但全局数据保存失败时，C++ 的 `SlotPublishResult` 仍为 `committed` 且带有错误详情，`Runtime::diagnostics()` 会记录 `save_global_failed`。Android 宿主会记录警告并尝试显示短提示，不改变脚本的剧情槽提交结果。

### 导出 JNI 签名总表（共 14 个）

**`com.tyranor.runtime.selenis.SelenisPlayerActivity`（11 个）：**
- `nativeSetSericaPath([B)Z`（`static`）
- `nativeInspect([B[[B[I)[B`（`static`）
- `nativeCreate([B[BZ[[B[I)J`
- `nativeSurface(JLandroid/view/Surface;)V`
- `nativeForeground(JZ)V`
- `nativeFrame(J)Z`
- `nativeDebugInfo(J)[B`
- `nativeTouch(JIIFF)V`
- `nativeKey(JIZ)V`
- `nativeDialog(JJZ[B)V`
- `nativeDestroy(J)V`

**`com.tyranor.runtime.selenis.FullscreenMovie`（3 个）：**
- `sourceSize(J)J`
- `sourceRead(JJ[BII)I`
- `nativeEvent(JIIIZJJ)V`

**Java 回调方法（由原生层反射查找并调用，必须在 R8 规则中保留）：**
- `SelenisPlayerActivity.presentDialog(J[B[BZZI)V`
- `SelenisPlayerActivity.onNativeExitRequested()V`
- `SelenisPlayerActivity.routeDirectNativeSericaPath([B)I`
- `FullscreenMovie.update(Landroid/app/Activity;JIZZ)V`

---

## 5. 安全与平台注意事项（Android 10+ / R8 / 开源许可）

- **禁止对外导出接收路径 Extra 的播放器 Activity**：`SelenisPlayerActivity` 在 `onCreate()` 中会检查自身 `ActivityInfo.exported`。若宿主（或预览构建）将其设为 `android:exported="true"`，携带 `NATIVE_LIBRARY_DIR` 或 `SERICA_LIBRARY_PATH` Extra 的 Intent 会被直接以 `SecurityException` 拒绝，防止外部应用向进程注入任意 `.so` 路径。正式宿主请保持 `android:exported="false"`。
- **Android 10+（API 29+）SELinux 限制**：禁止直接从外部存储（`/sdcard/`）执行 `dlopen`；当宿主 `targetSdkVersion >= 29` 时，动态加载的 `.so` 通常需要位于只读插件 APK（如 Split APK / `createPackageContext` 获得的 `nativeLibraryDir`）或系统允许执行的受控私有路径下。
- **开源许可**：本仓库所有自研代码均为 **GNU GPL-3.0-or-later**，FFmpeg 6.1.1 与 GNU libiconv 1.17 为 **LGPL-2.1-or-later**；第三方宿主打包分发上述二进制时请遵守对应开源许可要求并随包保留 `android/assets/notices/` 中的全部许可声明。
