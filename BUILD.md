# A15 运行时构建说明（API 35）

本文说明 `runtime/` 下每个产物是什么、从哪来、按什么顺序构建、失败时先看哪里。
与 `STATUS.md` 的分阶段验收、`README.md` 的构建入口配套使用。

> **当前状态：本文是构建契约，不是“已验证”的报告。**
> 镜像取证、源码落盘、编译结果都以 `STATUS.md` 为准；这里写的是“必须满足什么”，
> 不是“已经满足”。

---

## 1. 为什么要有这一套

A15 的运行方式与 A9/A10 相同：宿主 App 扮演 init，项目源码构建的 linker/Bionic
把客体绝对路径映射到 App 私有目录：

- `A10VM_ROOTFS`：客体根文件系统；
- `A10VM_HOST_ROOT`：**客体 .so 的物理根**（2026-11-11 起）。原来是 APK 的
  `nativeLibraryDir`；.so 下沉后它指向 ROM 的 `payload/lib/`（新格式）或
  `files/romlibs/<prefix>/`（旧格式 payload 解包目录），A9/A10 的老清单仍是 `nativeLibraryDir`。
  linker 的 `guest_library_name()`（`dlpi_name` 映射）与 `GuestPaths::hostPath()` 都依赖它；
- `A10VM_STATE_ROOT`：属性/状态目录；
- `A10VM_LD_CONFIG`：私有 linker 配置；
- `A10VM_PROPERTIES`：私有属性区。

这套环境变量名沿用 A10/A9（宿主侧共用），**不是** A15 特有设计。
A15 不能直接用 A9/A10 的二进制：它们的 ABI、ART 版本、APEX 布局都不同。
正确路线是：

```text
AOSP android-15.0.0_r* + 项目文件系统/属性补丁
        ↓
source-linker64 / libc.so / libdl.so / libm.so（全部 API 35）
        ↓
Redroid 15 的 ART / framework / HAL / 系统 APK（原样保留，按 APEX 布局）
```

---

## 2. 固定输入

| 仓库 | 参考 | 用途 |
| --- | --- | --- |
| bionic | `refs/tags/android-15.0.0_r*`（`A15_TAG` 可覆盖） | linker、libc、libdl、libm |
| system/core | 同上 | libutils、libcutils、libsystem、property_service |
| system/libbase | 同上 | `android-base/*.h`（linker 的 macros.h 等；A15 已移出 system/core） |
| system/libziparchive | 同上 | `ziparchive/*.h`（linker 的 zip 支持） |
| system/logging | 同上 | liblog（A15 已移出 system/core） |
| system/core 内的 property_service/libpropertyinfoparser | 同上 | 属性解析器（A15 就在 system/core 里） |
| external/llvm-project（NDK 29 的 libc++ 21 头 + 静态库） | NDK 29.0.14206865 | A15 的 linker/libc 需要 C++20；`external/libcxx` 是 2018 年的 libc++ 8，不能用 |
| external/libunwind_llvm | **不拉取** | r36 已无该仓库；libc.bp 只引用名字 `libunwind-exported`，由 `EXTERNAL_PRELINKED` 交给 NDK 的 libunwind.a（build-libc.sh 链接） |
| external/{gwp_asan,scudo,llvm-libc,arm-optimized-routines} | 同上 | select-libc-sources.py 必须解析这些 Android.bp，否则报 missing blueprint |
| external/zlib | 同上 | linker 的 zip 支持 |
| external/jemalloc_new | 同上 | libc 的分配器（A15 路径） |

Redroid 15 客体：

```text
docker.io/redroid/redroid:15.0.0_64only-latest
architecture: linux/arm64
index:    sha256:b51bde9cef80f7bd7581148192f2b2f4d41f23c6344cfe88eceeb8ddd67490ee
image:    sha256:dc2024a999dd0acb1112a23cddc9537ec8cb60a0dbe5a87ce9fbd75a2f5e94d2
layer 0:  sha256:698f1d07c642a52dec5d3367772fc438cbefdd253b2442da74d653dc135fefbc
         693,612,895 bytes
```

标签是滚动标签。**一旦锁定到某个日期版本（`15.0.0_64only-YYYYMMDD`），
就把 `REDROID_TAG` 固定下来**，否则重新下载的“latest”可能换掉整个用户空间。

---

## 2.1 图形源与 desktop-gpu-host 的入库位置

`prepare-a15.py` 要求 `bridges/bin/desktop-gpu-host`（宿主 GPU 端点），
`build-graphics-a15.sh` 要求 goldfish/qemu 源与补丁。它们现在都在仓库内：

```text
guest-runtime-a15/
  third_party/graphics/
    container/                      container-probe/graphics 的副本：
                                    platform.patch、desktop/*.patch、
                                    sources.txt / sources.sha256、
                                    build-desktop.sh / build-desktop-host.sh / fetch-sources.sh
    a9/generated/                   emugen 输出（gl2_enc/gl2_dec …）
    a9/definitions/                 renderControl 定义
    a9/framework/                   HAL / nativewindow 头
    a9/patches/gralloc-api28.patch  gralloc 的 API 28 修正
    a9/upstream/                    随仓库提交（pinned，255 文件 / 6.2 MB）；缺失时用 fetch 脚本补齐
    codec-id.txt                    与 pinned desktop-gpu-host 匹配的 codec id
    compat/android/base/Log.h       qemu 子集缺的 Log.h 垫片（只提供 CHECK 宏）
  prebuilt/arm64/desktop-gpu-host   宿主 GPU 端点（6,471,456 B / 6578B9D8…，pinned）
  prebuilt/arm64/desktop-gpu-host.sha256
  scripts/fetch-graphics-sources.sh 仅当 a9/upstream 缺失时按 sources.txt 拉取并校验（429 有重试，缺文件直接报错）
  scripts/install-desktop-host.sh   校验 sha256 后把 prebuilt 复制到 bridges/bin/
  scripts/build-desktop-host.sh     从仓库内源码重编 host（不需要 A10 流水线）
```

**为什么默认用 pinned**：desktop-gpu-host 是宿主侧端点（运行在 app 进程、
与客体 API 级别无关，A9/A10/A15 共用），pinned 版本已经过真机验证，默认不重编。

**没有 A10 流水线也能重编**（2026-10-30 实测，输出 6,460,960 B）：

```sh
sh scripts/fetch-graphics-sources.sh   # 只在 third_party/graphics/a9/upstream 缺失时
sh scripts/build-desktop-host.sh       # 输出 bridges/bin/desktop-gpu-host
```

它只依赖本仓库：`third_party/graphics/container/` 的 desktop/native 源码、
`a9/generated` 的 emugen 输出、`a9/upstream` 的 goldfish/qemu 源码
（含 `android/base/files/Stream.cpp`）、`third_party/graphics/compat/android/base/Log.h`
（qemu 子集缺这个头，只用 CHECK 宏）和 NDK 29。`A15_REBUILD_DESKTOP=1 sh scripts/build.sh`
即走这条路径；不设置时仍安装 pinned 版本。

**构建顺序里新增的两步**：

```sh
sh scripts/install-desktop-host.sh     # 幂等；校验 sha256，复制到 bridges/bin/
sh scripts/fetch-graphics-sources.sh   # 只在 third_party/graphics/a9/upstream 缺失时需要
```

`build.sh` 默认调用 `install-desktop-host.sh`；`A15_REBUILD_DESKTOP=1` 时改为调用
`build-desktop-host.sh`（缺 upstream 会先拉）。`build-a15.ps1` 默认同样装 pinned，
只在要重编图形层时才拉源。

---

## 2.2 桌面窗口渲染器（`liba15vm-desktop-window.so`，GLES1 就在这一份里）

宿主 GPU 端点有两半：`desktop-gpu-host`（进程）与 **app 进程里加载的窗口渲染器**
（`native-display` 模块打包的 `liba15vm-desktop-window.so` / `liba10vm-desktop-window.so`，
同一个 soname 两个名字）。GLES1 的处理（`90cb89e` 的 skip + 29 个 opcode 的应答、
`7f217bd` 的构建接入、`7f217bd` 的堆指针诊断）**只存在于源码**
`third_party/graphics/container/{window,desktop,native}`，只有被编译过才在产物里。

```text
源码   guest-runtime-a15/third_party/graphics/container（+ a9/{generated,definitions,upstream}、compat）
        ↓  guest-runtime-a15/scripts/build-desktop-window.sh   （NDK 29，codec 取自 bridges/bin/desktop-gpu-host）
产物   guest-runtime-a15/artifacts/native-display/{jniLibs/arm64-v8a,assets/native-display-inputs.json}
        ↓  :native-display 的 jniLibs.srcDir / assets.srcDir
APK    lib/arm64-v8a/liba15vm-desktop-window.so + assets/native-display-inputs.json
```

**谁来编**，两个入口等价（`r164` 起 IDE 也会编）：

| 入口 | 行为 |
| --- | --- |
| `sh scripts/build-desktop-window.sh` | 直接编，写 `artifacts/native-display/` |
| `gradlew :native-display:buildDesktopWindowRenderer`（`preBuild` 自动依赖） | 同上，跑的就是这个脚本；`bash` / NDK 29 自动探测，源没变则 UP-TO-DATE |
| `build-a15.ps1` / `build.sh` | 先跑脚本，再以 `-PnativeDisplayPrepared=guest-runtime-a15/artifacts/native-display` 交给 Gradle |

**`native-display/build.gradle.kts` 的取用顺序**（第一个命中的生效）：

```text
-PnativeDisplayPrepared=<dir>  →  artifacts/native-display  →  native-display/build/prepared  →  runtime-inputs/native-display
                                  （源码产物，正常路径）        （旧暂存目录，clean 会清掉）        （A10 捆绑那份＝没有 GLES1）
```

**没有静默回退**：`verifyRenderer` 会读 `.so` 里的 `desktop_gpu_es1_query` 标记判断它认不认
GLES1，并核对清单的 `bytes`/`sha256`（运行时的 `files.verifyInputs()` 就是这么查的）与
`codec` 是否真的编进了 `.so`。最后落到 A10 那份就**构建失败**并打印修法；
只做 A9/A10 的场合才用 `-PnativeDisplayAllowA10Renderer=true` 降级成告警。
判定依据是内容标记，不是文件名、大小或 mtime（两者同名同 soname：A10 6,806,024 B，
源码产物 6,350,912 B / `0f9be155…`）。

---

## 2.3 客体 .so 放在哪里（2026-11-11 起）

**不进 APK 的 `lib/arm64-v8a`。** APK 的 `lib/` 只保留宿主侧那两个库
（`liba15vm-desktop-window.so`、`liba15vm-p1-client.so`，`System.loadLibrary` 直接加载）。
1139 个客体 .so 分两种格式承载，位置都由清单 `files[].libPath` 说明：

```text
新格式（分发的 ROM 包）  zip 根/payload/lib/<name>                 rom/pack-rom.py 产出
旧格式（打进 APK）      assets/guest-runtime-a15/lib/<name>       rom/stage-apk-payload.py 产出
                                                ↓ 启动时一次解包、chmod 0755
                        files/romlibs/guest-runtime-a15/<name>    RuntimeFiles 自愈式解包
```

- 运行时用**同一个解析器**找它们（`RuntimeFiles.nativeFile()`）：ROM 优先，其次旧格式 payload，
  最后才是 A9/A10 那种 `nativeLibraryDir`；
- 落点不是"全塞 `system/lib64`"：每个条目按清单的 `guestPath` / `libraryName` / `nativeLinks`
  物化到 `rootfs/system/lib64`、`rootfs/vendor/lib64/hw`、`rootfs/apex/.../bin` 等各自的位置；
- `/data` 可执行性已在真机验证（`STATUS.md` r166 §1），所以 `payload/lib` 里的 linker 能直接 exec。

---

## 3. 构建顺序（有依赖，不能并行乱序）

```text
fetch-a15-sources.sh
        ↓
build-static.sh        生成 liba15vm-bootstrap.a
        ↓
build-linker.sh        生成 bin/source-linker64（含直接执行模式）
        ↓
build-libc.sh          生成 lib/libdl.so、lib/libc.so
        ↓
build-libm.sh          生成 lib/libm.so
```

完整顺序（**一键入口**：Windows `guest-runtime-a15\scripts\build-a15.cmd`（包装 `build-a15.ps1`），
Linux/Git Bash `sh guest-runtime-a15/scripts/build.sh`；已有产物的阶段会跳过，
`A15_FORCE=1` 强制重编原生阶段）：

| 阶段 | 命令 | 产物 |
| --- | --- | --- |
| 镜像 | `python scripts/fetch-redroid15.py` | `downloads/*.tar.gz`、`downloads/manifest.json` |
| 解包 | `python scripts/extract-rootfs.py` | `rootfs/`、`rootfs-index.json` |
| APEX | `python scripts/extract-apex.py` | `rootfs/apex/*` + `com.android.art/.expanded` |
| 运行时源码 | `sh runtime/fetch-a15-sources.sh` | `runtime/upstream/` |
| 静态 Bionic | `sh runtime/build-static.sh` | `runtime/build/lib/liba15vm-bootstrap.a` |
| linker | `sh runtime/build-linker.sh` | `runtime/build/bin/source-linker64` |
| libc / libdl | `sh runtime/build-libc.sh` | `runtime/build/lib/libc.so`、`libdl.so` |
| libm | `sh runtime/build-libm.sh` | `runtime/build/lib/libm.so` |
| 属性桥 | `sh bridges/build-property.sh` | `bridges/lib/liba15vm-property-client.so` |
| Binder 桥 | `sh bridges/build-binder.sh` | `bridges/lib/liba15binder.so`、`bridges/lib/liba15vm-binder-devices.so`、`bridges/bin/binder-broker` |
| 设备桥 | `sh bridges/build-devices.sh` | `bridges/lib/liba15vm-guest-devices.so` |
| guest 日志 | `sh bridges/build-guest-log.sh` | `bridges/lib/liba15vm-guest-log.so` |
| JNI 注册 | `sh bridges/build-jni-register.sh` | `bridges/lib/liba15vm-jni-register.so` |
| 图形源（已入库，仅补救） | `sh scripts/fetch-graphics-sources.sh` | `third_party/graphics/a9/upstream/`（已提交；脚本会校验 sources.sha256 与必需文件） |
| 宿主 GPU 端点（默认） | `sh scripts/install-desktop-host.sh` | `bridges/bin/desktop-gpu-host`（pinned，sha256 校验） |
| 宿主 GPU 端点（源码重编） | `sh scripts/build-desktop-host.sh` | 同上；需 NDK 29 + 已拉取的图形源，不需要 A10 流水线 |
| 桌面窗口渲染器（必需） | `sh scripts/build-desktop-window.sh`（`gradlew :native-display:buildDesktopWindowRenderer` 等价） | `artifacts/native-display/{jniLibs/arm64-v8a,assets}`；见 §2.2 |
| 图形层 | `sh bridges/build-graphics-a15.sh` | `bridges/graphics/lib/*`（EGL/GLES/gralloc/HWC） |
| HAL 程序（必需） | `sh bridges/build-host-hal.sh` | `bridges/bin/host-devices`（vibrator/sensors/thermal）；`liba15vm-hal-modules.so` 目前未产出，prepare 会跳过 |
| 开机动画素材 | `python scripts/make-bootanimation.py` | `bootanim/bootanimation.zip` |
| prepared | `python scripts/prepare-a15.py` | `prepared/`（含 `system/media/bootanimation.zip`） |
| ROM 包（新格式） | `python rom/pack-rom.py --prepared prepared` | `dist/versebox-android15-<ver>.zip`（客体 .so 在 `payload/lib/`） |
| APK 侧旧格式 payload | `python rom/stage-apk-payload.py --prepared prepared --out prepared-apk` | `prepared-apk/`（客体 .so 在 `assets/guest-runtime-a15/lib/`，`jniLibs/` 为空） |
| APK | `gradlew :app:assembleDebug`（消费 `prepared-apk`） | `app/build/outputs/apk/debug/app-debug.apk` |

**传感器链路的增量构建**。首次切换到支持非空传感器列表的源码时，在已构建过的目录内依次运行 `sh bridges/build-binder.sh` 和 `sh bridges/build-host-hal.sh`，再执行 `sh scripts/build.sh --skip-apk`。增量脚本按产物是否存在决定复用，单独重新生成清单会沿用旧代理和旧 HAL。全新目录按正常入口构建即可。CI 缓存覆盖 `vendor/binder` 与 `vendor/native`，校验准备目录中两个 ELF 的实际字节，并在 Linux 上运行 `scripts/SensorContractTest.cpp`。

Android 15 由 SystemServer 的 `StartNativeSensorService` 启动传感器服务。`runtimeProfile.services` 不可再启动独立的 `system/bin/sensorservice`。导入完整 ZIP 后，在同一次冷启动内核对以下记录。

1. `framework-server.log` 中原生服务启动成功，`framework-manager.log` 无同名服务被不同进程重新注册的警告。
2. `framework-host-devices.log` 中 HAL 正常初始化，订阅后出现事件。重连时核对服务进程，防止事件队列和应用绑定分属两个服务。
3. 应用随手机转动持续更新，退出后撤销多出的订阅。枚举、首个事件和系统自动旋转均不能单独证明第三方应用收到数据。

> Windows 上原生阶段用 **Git Bash**（`build-a15.ps1` 自动探测 PATH、
> `%ProgramFiles%\Git`、`D:\Program\Git`、`C:\msys64`）+ NDK 29。
> 都找不到时只跑镜像/解包/APEX/素材/prepared/APK，并以退出码 2 列出要补的
> `sh` 命令，不会静默复用旧库。2026-10-30 用 Git Bash 重编
> `bridges/build-jni-register.sh`，产物与既有 `D88FEC7D…` 逐字节一致。

桥接阶段在 API 35 上是否要改源码，取决于阶段 2 的实际编译结果；不要假设 A9 的
`build-*.sh` 原样可用。

---

## 4. 产物与验收

| 产物 | 位置 | 验收 |
| --- | --- | --- |
| 静态 Bionic | `runtime/build/lib/liba15vm-bootstrap.a` | 不含 A9/A10 符号；路径补丁生效 |
| 私有 linker | `runtime/build/bin/source-linker64` | 无未定义符号、无 `DT_NEEDED`、AArch64、SONAME `ld-android.so` |
| libdl | `runtime/build/lib/libdl.so` | 导出 `android_set_application_target_sdk_version@@LIBC_PLATFORM` |
| libc | `runtime/build/lib/libc.so` | 含 `A10VM_ROOTFS` 等映射逻辑、属性区补丁 |
| libm | `runtime/build/lib/libm.so` | 无未定义符号，依赖 `libc.so` |
| 闭包审计 | `runtime/libart-closure.json` | A15 `libart.so` 的未定义符号全部由 API 35 域解析 |
| 桌面渲染器 | `artifacts/native-display/jniLibs/arm64-v8a/liba15vm-desktop-window.so` | 含 `desktop_gpu_es1_query`（＝认 GLES1）；清单 `bytes`/`sha256` 与文件一致；`codec` 编进 `.so` |

符号闸门（阶段 1 退出条件）与 A9 相同：**A15 `libart.so` 的每个未定义符号
都必须能在 API 35 域的 libc/libdl/libm/ART 闭包里找到定义**，不允许用 shim 掩盖。

---

## 5. 失败时先看哪里

| 现象 | 首先检查 |
| --- | --- |
| `Unsupported source` | 源清单是否混入 CRLF / 拼错路径 |
| `fatal error: 'xxx' file not found` | A15 是否把该文件移到了别的目录（liblog、propertyinfoparser、jemalloc_new） |
| `undefined symbol`（链接） | 静态/共享源清单缺文件，或版本脚本要求了未编入的符号 |
| `version script assignment ... failed` | 版本脚本包含未编入符号；先确认对象是否在链接行 |
| jemalloc 编译错误 | 是否带上了 Android 参数与 `-include async_safe/log.h` |
| linker 配置不生效 | `A10VM_LD_CONFIG` 是否被私有 linker 读取（`patch-linker-a15.py` 是否真的应用） |
| ART 阶段缺符号 | 该符号属于哪个 API 域；不要用 shim 掩盖 |

---

## 6. CI

`.github/workflows/build.yml`：push tag `v*` 或手动触发，在 ubuntu-24.04 上跑
`sh scripts/build.sh`（`A15_SKIP_APK=1`），产出 `prepared/` 的 tar.gz 与
`SHA256SUMS`；tag 触发时自动创建 Release。手动触发可勾选
`rebuild_desktop` 从源码重编 `desktop-gpu-host`。

APK 不在本仓库构建（需要宿主工程的 `:app`）；等 Gradle 外壳补上后，工作流里
那个 AAR 步骤会自动生效。

---

## 7. 不变量

1. A15 产物只允许来自 API 35 源码或 Redroid 15 原文件；
2. `liba15vm-*` 与 `liba9vm-*`、`liba10vm-*` 不交叉；
3. 路径/属性/身份映射只由源码 libc/linker 提供；
4. 任何 helper 进程不得把自己的库预加载进客体进程；
5. ART 自检不过，不启动系统服务；
6. 桌面渲染器只允许来自源码构建（`artifacts/native-display`）；`runtime-inputs` 那份 A10 渲染器
   不得成为默认或静默回退——它没有 GLES1，ES1 应用会以 `EGL_BAD_ALLOC → code=137` 死。
   判定用内容标记 `desktop_gpu_es1_query`，不要用文件名/大小/mtime。
