# Gryph 独立 Wine 运行环境

此构建流程为 Gryph Launcher 提供完整的 x86_64 Wine、图形组件和第三方依赖，运行时无需安装 CrossOver。它与本仓库原有的 CrossOver 模块替换流程分开：源码仍使用 CrossOver 26.3.0 公开的 Wine 源码，但构建和安装的是独立目录，不复制 CrossOver 应用。

截至 2026-10-22，`finewine-26.3-1.2.5-r3` 已安装并激活，包含 `standalone/0001–0010`，`Runtime/current` 指向该不可变版本目录，旧版本保留。r3 将禁止 QUERY 重入限定在显示模式设置调用，已通过独立全屏和最大化恢复复现检查，见[显示锁修复验证](display-lock-source-review.md)。终末地正式 prefix 已升级至 r3，启用 Retina 后进入实际 3024×1964 的 Vulkan 场景，02:08:44 正常退出并回收辅助父进程及 Wine 服务。明日方舟 r1 已完成主界面和 TR-1 回归，用户确认手动部署、语音及音效正常；r3 在文稿授权后通过正式启动器进入保留登录状态的主界面，于 10:00:32 正常退出，再次启动后观察到关卡作战，实际输出 2560×1440。指针改善时的 15 秒呈现记录约 119.47 FPS，未修改画质或正式配置，原因仍需复测。21 日 22:12 的命名显示 mutex 等待和明日方舟首次启动信号异常仍不能由后续成功重试认定修复。

## 固定输入与产物来源

构建入口为 [`scripts/build-runtime.py`](../scripts/build-runtime.py)，依赖准备入口为 [`scripts/prepare-runtime-deps.py`](../scripts/prepare-runtime-deps.py)。关键输入如下：

| 输入 | 当前固定内容 |
| --- | --- |
| Wine 源码 | `crossover-sources-26.3.0.tar.gz`，来源为脚本中的 CodeWeavers 公开源码地址 |
| 源码 SHA-256 | `ac99c8ca4b3848f3e81784135f023df266b61c2345726ea55a50b3e030dd6872` |
| FineWine 基线与 backport | 基线 `ab8b9e909c5f5d87f166de0cf4ec00a1a8aa29da`（1.2.4）；`standalone/0007` 追加 `ec1a2843aaa24bad8b09b0459633450b2930e72b` 的 1.2.5 NOP 解码修复 |
| 补丁 | 按 `stage2-dwproton/em-backports`、`misc`、`ace-core`、`stage1-macos`、`standalone` 顺序应用各目录内排序后的补丁 |
| Vulkan-Headers | 当前构建目录使用提交 `e3b1eec08173d6b825cd3ac88c885a63b621504a` |
| DXMT | v0.80 builtin 发布包，使用 `x86_64-unix` 和 `x86_64-windows` 两侧组件 |
| 视频依赖 | GStreamer 1.28.7 universal SDK 的 x86_64 部分及其动态库依赖；只展开 pkg，不运行安装脚本 |
| 基础依赖和字体 | 从固定的 Gcenx Wine Staging 11.16 发布包中提取 FreeType、GnuTLS、SDL2 的动态库闭包和 Wine 字体，不采用该包的 Wine 核心 |
| USB | 官方 [libusb 1.0.29 源码发布包](https://github.com/libusb/libusb/releases/tag/v1.0.29)，本地构建 x86_64 动态库和配套头文件；归档 SHA-256 为 `5977fc950f8d1395ccea9bd48c06b3f808fd3c2c961b44b0c2e6e29fc3a70a85` |
| Wine Mono | 官方 `wine-mono-10.4.1-x86.msi`，放在 `share/wine/mono/`；x86_64 Wine 同样需要这个 `x86` 文件名 |
| Wine Gecko | 官方 `wine-gecko-2.47.4-x86_64.msi`，放在 `share/wine/gecko/` |
| 补丁版 MoltenVK | FineWine 1.2.4 发布产物中的 `libMoltenVK.dylib`，本次没有在本地重新编译 |
| 运行环境 ID | `finewine-26.3-1.2.5-r3`，stage／安装／激活均须显式指定 |

`standalone/0007` 是 [FineWine 上游提交 `ec1a284`](https://github.com/stoicswe/Endfield_FineWine/commit/ec1a2843aaa24bad8b09b0459633450b2930e72b) 的增量 backport：保留 1.2.4 的 stage1 原补丁及其摘要，在后续补丁中将旧 NOP 分支替换为上游独立解码函数，限制读取与完整指令长度为 15 字节，拒绝 LOCK／REP 和保留 ModRM 编码，并仅记录成功读取的指令字节。特权指令异常转换保持原实现；没有引入 patcher 的界面、统计或发布 CI 功能。

该提交是 1.2.4 到 [1.2.5](https://github.com/stoicswe/Endfield_FineWine/releases/tag/1.2.5) 唯一的 Wine 源补丁变化，ACE 和 MoltenVK 补丁树均未变化。1.2.5 标签指向 `ef86f8319f11cae210d18764590cd8edd0182dc2`，当前官方模块包的 `SOURCE.txt` 和发布构建记录指向稍后的 `563f197f35db3e80d2770595d4ad87b721b0e4f9`；中间只有 CI／文档变化。实际比较两个发布包的 MoltenVK 均为 `24bdfa42d71776c8c6aa5cfce5827d3e51a59cb60af3b81190eea4efeb5df5cf`，因此继续复用固定的 1.2.4 文件；本次仍未重新编译 MoltenVK。

源码归档缓存在 `build/standalone-runtime/cache/`，依赖归档缓存在其 `deps/` 子目录。依赖脚本内的 `SOURCES` 固定下载地址和 SHA-256，每次复用缓存也会验证摘要；无效缓存会直接报错。补丁路径及摘要记录到 `build/standalone-runtime/source-patches.json`，已应用补丁的内容变化时要求使用新的构建目录。

基础依赖、GStreamer、libusb 和额外许可证文本的来源记录保存在 `build/standalone-runtime/dependencies/` 中的 manifest 文件。`libusb-manifest.json` 还记录编译参数、头文件摘要、许可证和实际加载版本。stage 同时保留 Wine 的许可证、所用补丁和 `share/licenses/wine/source.json`，便于查回当前构建使用的源码和补丁。

2026-10-22 的部署复核确认，r3 stage 与已安装目录各有 1,445 个文件，路径及大小一致，双方 manifest 的 23 个关键组件摘要全部匹配；全部符号链接有效且解析后留在各自运行环境内。已安装目录的 136 个 Mach-O 未发现非系统绝对动态依赖或绝对 rpath，全部 `@loader_path` 导入目标存在，未发现对 Homebrew、CrossOver 应用或构建目录的硬依赖。此复核不等于全目录内容哈希一致，也不替代其他 macOS 版本的实际运行检查。

性能静态复核未发现正式 r3 误用未优化构建或默认开启诊断：Wine 实际构建参数为 `-O2`；发布 MoltenVK 使用 Release，已安装库的 `getGlobalMVKConfig()` 缺省参数中，DEBUG、PERFORMANCE_TRACKING、PERFORMANCE_LOGGING_FRAME_COUNT、TRACE_VULKAN_CALLS 和 AUTO_GPU_CAPTURE_SCOPE 均为零。正式启动环境另会清除继承的图形诊断变量。终末地后续以 probe 的 `-mvk-log-frames 600` 定位命令编码与提交耗时；该选项仍会在统计事件读取时钟并获取统计锁，不能将其结果直接当作普通运行的性能基线。

## 干净环境的构建顺序

构建需要 Apple Silicon macOS、Rosetta 2、Xcode Command Line Tools、Python 3.12 或更高版本，以及 Homebrew 提供的构建工具和开发头文件。脚本使用 `clang -arch x86_64`、MinGW 和 Apple 的 Mach-O 工具。所需第三方动态库会收集到运行环境内，Homebrew 的 arm64 库不作为 x86_64 动态库来源。

当前实际验证主机为 **macOS 27.0**。Wine 的 deployment target 为 14.0，libusb 的编译参数为 `-mmacosx-version-min=10.15`；这两个设置均不代表已验证的最低支持版本。此次 libusb 配置检测到了新系统的 `pipe2`，编译时产生旧系统可用性警告，因此尚不能声明该依赖包支持 macOS 14 或更早版本。

先安装构建工具和头文件：

```sh
brew install python bison mingw-w64 pkgconf freetype gnutls sdl2
```

当前脚本从 `/opt/homebrew/opt/` 读取 Bison、FreeType、GnuTLS、SDL2 的构建输入。以下命令从本仓库根目录执行；Vulkan-Headers 的准备适用于该目录尚不存在的干净工作区：

```sh
mkdir -p build
git clone https://github.com/KhronosGroup/Vulkan-Headers.git build/vulkan-headers-src
git -C build/vulkan-headers-src checkout e3b1eec08173d6b825cd3ac88c885a63b621504a

python3 scripts/prepare-runtime-deps.py
```

依赖准备完成后会生成 `dependencies/build-env.json`，其中 `FREETYPE_*`、`GNUTLS_*`、`SDL2_*`、`GSTREAMER_*` 和 `USB_*` 指定头文件与 x86_64 库路径。libusb 使用同一源码包安装的 `dependencies/sdk/include/libusb-1.0/libusb.h`，无需 Homebrew libusb。`--base-only` 不生成完整 Wine 所需的视频构建环境，不能代替上面的完整步骤。GStreamer 验证还会把依赖复制到含空格的临时路径，确认插件从复制后的目录加载。

已有完整依赖目录时，可以单独增量准备 USB 并更新 `build-env.json`，或只添加 Mono／Gecko 安装包：

```sh
python3 scripts/prepare-runtime-deps.py --usb-only
python3 scripts/prepare-runtime-deps.py --addons-only
```

Mono／Gecko 使用当前 Wine 源码 `dlls/appwiz.cpl/addons.c` 中的版本、架构和 SHA-256：

| 安装包 | 官方来源 | SHA-256 |
| --- | --- | --- |
| `wine-mono-10.4.1-x86.msi` | [WineHQ Mono 10.4.1](https://dl.winehq.org/wine/wine-mono/10.4.1/wine-mono-10.4.1-x86.msi) | `071f4b2887e1c97a11d791ff3d65be9429eed6dec4c2708888bfd546ba358e23` |
| `wine-gecko-2.47.4-x86_64.msi` | [WineHQ Gecko 2.47.4](https://dl.winehq.org/wine/wine-gecko/2.47.4/wine-gecko-2.47.4-x86_64.msi) | `e590b7d988a32d6aa4cf1d8aa3aa3d33766fdd4cf4c89c2dcc2095ecb28d066f` |

完整依赖准备也会自动下载这两个包，stage 将它们带入运行环境的 `share/wine/`，供 appwiz 从 `WINEDATADIR` 查找。许可证、来源和校验记录保存在 `share/licenses/addons/manifest.json`。包含离线包的运行环境已通过首次 prefix 初始化；Mono 的 .NET 程序兼容性与 Gecko 页面功能尚未专项验收。

另外需将 FineWine 1.2.4 发布包中的补丁版 MoltenVK 放置于：

```text
dist/finewine-1.2.4/endfield-wine-modules/libMoltenVK.dylib
```

脚本要求其 SHA-256 为 `24bdfa42d71776c8c6aa5cfce5827d3e51a59cb60af3b81190eea4efeb5df5cf`。可单独重做共享驱动检查，该检查使用临时依赖副本，不修改用户容器：

```sh
python3 scripts/prepare-runtime-deps.py --check-shared-moltenvk dist/finewine-1.2.4/endfield-wine-modules/libMoltenVK.dylib
```

该步骤检查 Vulkan 导入符号、ABI 标识和真实 x86_64 `vtdec` 插件加载，报告为 `dependencies/shared-moltenvk-validation.json`。检查范围是 ABI 和插件加载，尚不包括真实视频播放。

再准备、配置并构建完整 Wine：

```sh
python3 scripts/build-runtime.py source
python3 scripts/build-runtime.py configure
python3 scripts/build-runtime.py build --jobs 12
```

源码位于 `build/standalone-runtime/source/sources/wine`，构建目录为 `build/standalone-runtime/wine-build`。配置启用 x86_64 Windows 工具、CoreAudio、FreeType、GnuTLS、GStreamer、SDL、Vulkan 和 USB；此处构建整个 Wine，不只构建供 CrossOver 替换的少数模块。

USB 必须随完整运行环境构建。此版本的 `loader/wine.inf.in` 从 `wineusb.sys` 资源安装 `wineusb.inf`；禁用 USB 会缺少对应驱动，使首次 wineboot 报 setupapi 复制错误 1812 并等待安装对话框。当前构建使用 `--with-usb`，stage 同时检查 `wineusb.sys` 和 `wineusb.so`。独立 loader 补丁 `standalone/0004` 将 macOS application bundle 的准备移到 fork 之前，避免 fork 子进程进入 Objective-C 初始化。新增补丁或更改包布局后，应使用新 stage 重新执行临时 prefix 集成检查。

`standalone/0005-gstreamer-classify-raw-caps-without-frame-layout.patch` 修正 `caps_is_compressed` 的分类：`video/x-raw`、`audio/x-raw` 直接按 MIME 类型判为原始数据，不再用要求 fixed caps 的帧布局解析器处理 capability query 返回的范围或格式列表。实际格式协商后的帧布局解析保持原路径。该补丁已经构建、stage 并安装；对应回归范围见文末。

`standalone/0006-mmdevapi-implement-spatial-audio-stream-reset.patch` 回移 Wine 上游 [50b2b383](https://github.com/wine-mirror/wine/commit/50b2b383184b2041b8697ae9276cac12af89856a) 的 `SAORS_Reset()`：调用真实 `IAudioClient_Reset`，把运行中重置错误映射为 `SPTLAUDCLNT_E_STREAM_NOT_STOPPED`。不改变 GetService、缓冲更新或音频后端。旧明日方舟日志包含 Reset 未实现错误；22 日 r1 教学关会话后，用户确认语音和游戏音效均正常，但没有单独开关该补丁的配对测试，不能把听音结果全归因于本修复。

## stage 与安装

每次发布使用独立版本 ID。以下为本次版本的命令；已有同名 stage 或安装目录会拒绝覆盖，后续构建须使用新的版本 ID：

```sh
python3 scripts/build-runtime.py stage --runtime-id finewine-26.3-1.2.5-r3
# 先按下文对 stage 执行独立 prefix 检查，再安装。
python3 scripts/build-runtime.py install --runtime-id finewine-26.3-1.2.5-r3
# 安装不切换 current；激活是独立步骤。
python3 scripts/build-runtime.py activate --runtime-id finewine-26.3-1.2.5-r3
```

stage 在独立临时目录组装完整 Wine 安装树和依赖，修正 Mach-O 的库标识、相对依赖路径和 rpath，验证 x86_64 架构并重新 ad-hoc 签名，完成后原子发布为 `build/standalone-runtime/stage/<runtime-id>/`。GStreamer 的动态库闭包保留在独立目录，避免与 Wine 的同名库混用；Wine Vulkan 和 GStreamer 统一引用根目录下的补丁版 MoltenVK。

DXMT 必须覆盖 Wine 的实际 builtin 位置：将 `d3d10core.dll`、`d3d11.dll`、`dxgi.dll`、`winemetal.dll` 安装到 `lib/wine/x86_64-windows/`，将 `winemetal.so` 安装到 `lib/wine/x86_64-unix/`。此源码的 `dll_dir` 查找先于 `WINEDLLPATH`，仅把 DXMT 放在 `lib/dxmt/` 并调整环境变量会选中 WineD3D。manifest 与启动器均校验实际使用的 `lib/wine/` 组件；运行时不依赖 `lib/dxmt/` 搜索路径。

| 目录 | 内容 |
| --- | --- |
| `bin/` | 自建 `wine`、`wineserver` |
| `lib/wine/x86_64-unix/` | 完整 Wine 的 Unix 组件，以及 DXMT 的 `winemetal.so` |
| `lib/wine/x86_64-windows/` | Wine PE 组件、ACE 兼容链、Wine Vulkan，以及 DXMT 的 `d3d10core.dll`、`d3d11.dll`、`dxgi.dll`、`winemetal.dll` |
| `lib/libMoltenVK.dylib` | FineWine 1.2.4 的补丁版驱动 |
| `lib/libusb-1.0.0.dylib` | 自建 x86_64 libusb；其动态库依赖均为系统 Framework／库 |
| `lib/gstreamer-deps/`、`lib/gstreamer-1.0/` | 独立视频库闭包和插件 |
| `libexec/` | GStreamer scanner 和检查工具 |
| `share/wine/` | 字体、NLS 等 Wine 数据 |
| `share/wine/mono/`、`share/wine/gecko/` | 与当前源码匹配的官方 MSI 安装包 |
| `share/licenses/` | Wine、补丁和第三方许可证／来源记录 |

`runtime.json` 的 schema 为 1，包含 ID、`architecture: x86_64`、`backends: [dxmt, vulkan]` 和关键组件的 SHA-256。当前版本将 ACE 路径使用的 `lib/wine/x86_64-windows/kernel32.dll` 纳入必需组件，共列出 23 个文件。manifest 仅列关键组件，安装时和启动器发现时的摘要检查均不覆盖全部文件，不能据此宣称整个包经过完整性验证。

安装目标为 `~/Library/Application Support/Gryph Launcher/Runtime/<runtime-id>`。`install` 在临时目录复制并校验清单所列组件，再原子发布版本目录，不修改 `current`。`activate` 校验所选安装版本，再用相对符号链接原子替换 `current`。安装与激活使用跨进程锁，已有版本目录不原地覆盖，旧版本不自动删除；激活本身也不修改任何 prefix。

## 启动器接入与验收

Gryph Launcher 固定读取 `Runtime/current`，分别使用 `Prefixes/Arknights`、`Prefixes/Endfield`。首次创建 Windows 11 prefix 并查询注册表后，先等待同 prefix 的 `wineserver -w`，让注册表落盘，再检查 `system.reg`、必要文件和 `Z:` 映射，最后写入 Ready。同版本后续启动只执行文件与标记检查，不重复 wineboot 或注册表命令。明日方舟以 `-force-d3d11` 使用 DXMT，终末地以 `-force-vulkan` 使用 Wine Vulkan／MoltenVK；SDK 可以使用 DXMT，但不能据此把终末地主游戏记为 D3D11 验收。

已由 Gryph 标记的旧 prefix 可直接升级，不需要打开旧运行环境的 manifest。`Prepare` 通过 prefix 准备锁串行执行；发现版本 ID 改变时，先按当前 Wine 源码定义的 server 锁检查活动状态，有运行中的 server 就返回 `ErrPrefixBusy`，不更新、不终止进程。空闲时先记录 `ready=false` 和 `pendingRuntimeId`，保留旧 `runtimeId`，再实际执行 `wineboot --update`、注册表设置与查询、等待落盘和必要文件检查；全部成功后才原子写入新 ID 与 Ready。失败保留待完成目标，只允许使用同一目标版本重试。更换图形后端或采用未标记的已有容器仍会明确拒绝。

启动器显式隔离 Wine、图形和 GStreamer 环境，使用自带插件目录、scanner 和每 prefix registry。主游戏退出后等待同 prefix 的 `wineserver -w`，回收全部剩余进程后才释放对应启动锁。关闭启动器不终止游戏。

旧 CrossOver 容器和原 `Bottles/Arknights` 保留。所列用户目录与注册表键已迁入各游戏的新 prefix；迁移检查和游戏运行检查分别记录。

## 用户数据与注册表迁移

下表中的目录相对各源 prefix 的用户 `AppData`，目标为对应新 prefix 的用户 `AppData`。目标 prefix 位于 `~/Library/Application Support/Gryph Launcher/Prefixes/`。

| 游戏／目标 prefix | 源 prefix | 已迁移目录 |
| --- | --- | --- |
| 明日方舟／`Arknights` | 原启动器 `Bottles/Arknights` | `LocalLow/HyperGryph`、`Local/PlatformProcess`、`Local/cache` |
| 终末地／`Endfield` | `~/Library/Application Support/CrossOver/Bottles/AKEndfield-Vulkan` | `LocalLow/Hypergryph/Endfield`、`LocalLow/Hypergryph/33a0a6296a20400d503c59ac0fd6341e`、`Roaming/Hypergryph`、`Local/PlatformProcess`、`Local/cache` |

源文件保留，两款游戏迁移的 LocalLow 目录均经 `diff -rq` 比对一致。每个目标 prefix 中有 `gryph-appdata-migration.json`。旧 PSO 缓存也已保留并迁入，但尚未验证能否在新运行环境复用。

真实 Windows 注册表迁移工具已在各游戏 prefix 内分别迁移 `HKCU\Software\HyperGryph\Arknights` 或 `HKCU\Software\HyperGryph\Endfield`，以及各自的 `HKCU\Software\HyperGryph\sdk_data`。源 `user.reg` 的 SHA-256 未改变。工具拒绝覆盖已存在的目标键：重复迁移检查返回 error 183，并正常卸载临时 HKU 挂载，记录见 `/tmp/gryph-migrate-registry-existing-target.log`。这些检查确认数据复制和注册表迁移行为，账号有效性仍待实际登录验证。

## 真实 Windows 验证命令

以下命令会执行独立 Wine 和真实 Windows API。先完成安装，并在 `gryph-launcher` 仓库按其约定配置 Go／direnv。普通 `make check` 不启用 Wine 集成检查；需要显式运行：

```sh
direnv exec . env GRYPH_WINE_INTEGRATION=1 go test -race -count=1 -timeout 7m -v ./internal/wine \
  > /tmp/gryph-standalone-wine-integration.log 2>&1
```

该测试创建 DXMT、Vulkan 两个临时 prefix，验证初始化、Win11 和 builtin 注册表设置、Ready 复用、工作目录及退出码 7，随后等待各自的 wineserver。输出使用实际文件，避免捕获管道被后台 Wine 服务继承。测试不启动游戏，也不验证 Vulkan 呈现。

可额外指定 `GRYPH_WINE_RUNTIME=<候选 stage 的绝对路径>`，让 `TestRuntimeIntegration` 校验并执行该候选；仍需设置 `GRYPH_WINE_INTEGRATION=1`。不指定路径时只测试已安装环境。

升级检查还需指定两个可通过完整校验且 ID 不同的真实运行环境；测试始终创建临时 prefix，不升级游戏 prefix，也不修改输入 runtime：

```sh
GRYPH_WINE_INTEGRATION=1 \
GRYPH_WINE_RUNTIME="$HOME/Documents/Projects/Endfield_FineWine/build/standalone-runtime/stage/finewine-26.3-1.2.5-r1" \
GRYPH_WINE_PREVIOUS_RUNTIME="$HOME/Documents/Projects/Endfield_FineWine/build/standalone-runtime/stage/finewine-26.3-1" \
direnv exec . go test -race -count=1 -timeout 7m -v ./internal/wine \
  -run '^TestRuntimeUpgradeIntegration$'
```

Windows API smoke 的源码为 [`tests/runtime-smoke.c`](../tests/runtime-smoke.c)。回到 FineWine 仓库根目录编译：

```sh
mkdir -p build/standalone-runtime/probes
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
  -Ibuild/vulkan-headers-src/include tests/runtime-smoke.c \
  -o build/standalone-runtime/probes/runtime-smoke.exe \
  -lwinhttp -ld3d11 -ldxgi -lole32 -luuid -lmfplat -lmfreadwrite -lmfuuid
```

以下示例假设 `gryph-launcher` 与本仓库同级，使用独立测试目录，每项单独运行并写日志。视频输入为此次真实回归使用的终末地官方背景缓存，文件须已存在；也可将变量改为另一段至少含 30 帧的现有 MP4。`video` 最后一个参数显式请求 30 帧，允许范围为 1–600；省略时只解码 1 帧，短样例应使用相应帧数。

```sh
GRYPH_SMOKE_EXE="$PWD/build/standalone-runtime/probes/runtime-smoke.exe"
GRYPH_SMOKE_VIDEO="Z:$HOME/Library/Caches/Gryph Launcher/official-media/e5399be53a767b382e6a80abe744f5d1f20496ff0891380225db29e68a6bd159.mp4"
GRYPH_SMOKE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/gryph-runtime-smoke.XXXXXX")"
cd ../gryph-launcher

direnv exec . go run ./internal/wine/probe -prefix "$GRYPH_SMOKE_ROOT/dxmt" -backend dxmt \
  "$GRYPH_SMOKE_EXE" tls https://www.hypergryph.com/ > "$GRYPH_SMOKE_ROOT/tls.log" 2>&1
direnv exec . go run ./internal/wine/probe -prefix "$GRYPH_SMOKE_ROOT/dxmt" -backend dxmt \
  "$GRYPH_SMOKE_EXE" d3d11 > "$GRYPH_SMOKE_ROOT/d3d11.log" 2>&1
direnv exec . go run ./internal/wine/probe -prefix "$GRYPH_SMOKE_ROOT/dxmt" -backend dxmt \
  "$GRYPH_SMOKE_EXE" audio > "$GRYPH_SMOKE_ROOT/audio.log" 2>&1
direnv exec . go run ./internal/wine/probe -prefix "$GRYPH_SMOKE_ROOT/dxmt" -backend dxmt \
  "$GRYPH_SMOKE_EXE" video "$GRYPH_SMOKE_VIDEO" 30 > "$GRYPH_SMOKE_ROOT/video.log" 2>&1
direnv exec . go run ./internal/wine/probe -prefix "$GRYPH_SMOKE_ROOT/vulkan" -backend vulkan \
  "$GRYPH_SMOKE_EXE" vulkan > "$GRYPH_SMOKE_ROOT/vulkan.log" 2>&1
```

probe 通过启动器的 Runtime API 准备 prefix、执行指定程序并等待该 prefix 的 wineserver，未使用 CrossOver wrapper。各模式仅在相应检查成功后输出 `PASS`；下表说明成功覆盖的范围，具体通过记录见文末。

测试候选 stage 时，probe 可显式传入 `-runtime <绝对路径>`，使用与已安装环境相同的清单及组件校验；省略时仍只读取已安装的 `Runtime/current`。候选测试必须使用独立 prefix，不能复用活动游戏的 prefix。例如，从启动器仓库运行：

```sh
direnv exec . go run ./internal/wine/probe \
  -runtime "$HOME/Documents/Projects/Endfield_FineWine/build/standalone-runtime/stage/finewine-26.3-1.2.5-r1" \
  -prefix /tmp/gryph-spatial-audio-versioned-runtime -backend dxmt \
  "$HOME/Documents/Projects/Endfield_FineWine/build/standalone-runtime/probes/runtime-smoke.exe" spatial-audio
```

| 模式 | 成功检查 | 未覆盖的行为 |
| --- | --- | --- |
| `tls` | WinHTTP HTTPS 请求、证书验证、状态码和响应读取；不跟随重定向 | 游戏登录与账号服务 |
| `d3d11` | 确认 `winemetal.dll` 已加载且 `wined3d.dll` 未加载，再检查硬件设备、128×128 纹理清屏与逐像素回读，输出 `backend=dxmt` | 游戏渲染和长时间稳定性 |
| `spatial-audio` | 默认真实输出设备、支持格式、静态前左右对象；初始 Reset、运行中拒绝 Reset、停止后 Reset，以及两轮启动／停止 | 未提交音频帧，不证明实际发声、游戏音效或缓冲时序 |
| `spatial-audio-stream` | 真实事件驱动的 Begin／左右对象 GetBuffer／静音填充／End，100 个周期后停止重置，再运行 25 个周期；检查缓冲区长度和帧数推进 | 不证明可听音效、动态对象或游戏长时间音频时序 |
| `vulkan` | 枚举硬件 GPU，创建 graphics queue，在 128×128 RGBA8 图像上清屏、复制到缓冲区，经屏障与 fence 同步后逐像素回读 | swapchain、画面呈现、终末地场景 |
| `audio` | Windows 音频输出设备枚举，输出 `playback_tested=no` | 实际发声和游戏音效 |
| `video` | 按请求帧数返回非空 RGB32 解码帧；多帧时检查时间戳不倒退且最终推进，本次回归请求 30 帧 | 实际呈现、游戏内播放器、长时间播放和音画同步 |

## 显示锁只读取证

[`tests/display-lock-probe.c`](../tests/display-lock-probe.c) 用于游戏挂起时保留同 prefix 的进程、线程和 `display_device_init` mutex 状态。它只打开已有对象，不等待或获取该 mutex；可按 Windows PID 读取目标线程挂起数和 `PEB.Ldr`，不暂停、恢复、写入或结束目标进程。Wine 当前只支持 mutex 基本查询，不能通过此工具直接取得 owner PID/TID；需结合各进程线程栈判断。

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
  tests/display-lock-probe.c -o /tmp/gryph-display-lock-probe.exe -lntdll

GRYPH_DIAG_RUNTIME="$HOME/Library/Application Support/Gryph Launcher/Runtime/finewine-26.3-1.2.5-r1"
env WINEPREFIX="$HOME/Library/Application Support/Gryph Launcher/Prefixes/Endfield" \
  WINESERVER="$GRYPH_DIAG_RUNTIME/bin/wineserver" WINEMSYNC=1 \
  "$GRYPH_DIAG_RUNTIME/bin/wine" /tmp/gryph-display-lock-probe.exe
```

可在命令末尾追加十进制 `WINDOWS_PID [INITIAL_TID]`；这不是 macOS `ps` 的 PID。正式 bootstrap 日志记录了父进程 Windows PID。工具标出的最早存活线程只是候选，不自动认定为初始线程。健康状态下这个临时 mutex 可能不存在，此时明确输出 `present=no`；其他查询失败返回非零。

`standalone/0008` 给 msync mutex 查询增加仅在 `trace+sync` 启用时输出的 owner TID／count／type snapshot，保留 BasicInformation API、锁语义和服务器协议。诊断候选 `finewine-26.3-1.2.5-diag1` 已完成增量构建和独立 stage，尚未 install／activate；候选 TRACE 开／关及 r1 基线均在全新隔离 prefix 中通过十个真实跨进程 mutex 阶段。另已验证 r1 静默持有者与 diag1 查询进程的组合，只有查询进程启用 TRACE 即可取得 owner；不需要给游戏全程开启 TRACE 或迁移活动 prefix。owner 的十进制 Windows TID 可与 probe inventory 对照，但字段组合及 inventory 不是联合原子 snapshot。详情、原始日志和验证边界见[显示锁 owner 的诊断 snapshot](display-lock-probe-owner-snapshot.md)。该补丁不构成显示锁挂起修复。

22:44 在仍运行的终末地 r1 会话中已完成真实只读检查：官方父进程 Windows PID 220 只有一个线程，挂起计数为 1，`PEB.Ldr` 为 NULL，显示 mutex 当时不存在；探针正常退出。记录为 `/tmp/gryph-display-lock-healthy.txt`。这支持当前父进程尚未执行图形初始化，不能倒推早先挂起时的锁持有者，也不代表挂起已修复。

## 真实游戏启动入口

`gryph-launcher/internal/launch/probe` 调用真实 `launch.Start`，与界面共用完成记录、运行环境、prefix、启动锁和日志流程，并通过 `session.Wait()` 等待游戏及同 prefix 的进程退出。它不同于前面的 Windows API 探针。

以下命令会启动真实游戏。从 `gryph-launcher` 仓库运行，以当前下载根目录为例：

```sh
direnv exec . go run ./internal/launch/probe -game arknights -download-root "$HOME/Documents/Gryph"
direnv exec . go run ./internal/launch/probe -game endfield -download-root "$HOME/Documents/Gryph"
```

2026-10-21 已经通过此入口实际启动两款游戏。终末地 Unity 日志明确选择 Vulkan，加载本运行环境的 `winevulkan.so` 和补丁版 MoltenVK，并创建 1512×982 swapchain；采样进入 `vkWaitForPresentKHR`，旧 PSO 缓存的 Metal 管线后台回放完成后编译负载回落。明日方舟日志明确选择 D3D11、Apple M5 Pro 和 feature level 11.1，加载本运行环境的 DXMT，采样进入 `WineMetalLayer nextDrawable`。两款实际进程检测和重复启动锁检查通过。

上述后端检查日志位于 `~/Library/Logs/Gryph Launcher/endfield/20261021-184100-2496019998/` 和 `arknights/20261021-184353-3456563632/`。后续原生入口的终末地会话 `20261021-222622-3759524452` 已确认 Vulkan 实景、剧情、菜单操作及正常退出；最终原子 job helper 会话 `20261022-003127-1564396078` 再次验证 Vulkan 实景及 00:38:11 正常退出、父进程回收。明日方舟会话 `20261022-002315-3952851711` 已确认已登录主界面、动态画面、设置点击及正常退出；`20261022-004032-2896966131` 进一步进入零消耗 TR-1，观察到敌人移动、暂停、结算及返回，用户确认手动部署、语音和游戏音效正常，00:54:45 正常关闭。上述日志均为 `Result: <nil>`，相应游戏和 wineserver 已退出。自动化拖放未成功，不能据此认定 Wine 输入故障；攻击／治疗特效仍未验收。明日方舟首次会话 `20261022-001408-4177201094` 的信号异常和终末地显示锁挂起仍待定位，完整登录流程、游戏内视频、终末地实际音效及长时间稳定性另行验证。

## 当前验证状态

依赖 manifest 和验证报告位于 `build/standalone-runtime/dependencies/`。当前已激活 r3，安装记录为 `/tmp/gryph-r3-install.log`；它保留 r1 的核心、ACE 和图形组件，并增加显示锁诊断及修复。终末地会话 `20261022-014938-903521360` 已完成 Retina Vulkan 实景、设置和正常退出，结果为 `Result: <nil>`。实际原生交换链、帧时间和资源数据记录在启动器仓库 `docs/performance-baseline.md`。

以下为先前 r1 的组件与生命周期验证记录：r1 含七个 standalone 补丁，23 个关键组件摘要、补丁来源记录、x86_64 `ntdll.so` 签名和新 NOP 实现字符串已检查。原有补丁摘要保持不变，新增 `0007` 的源码可通过上游 1.2.5 stage1 补丁的逆向检查；没有将这些静态检查记为真实 NOP 异常路径验收。

该版本的 `TestRuntimeIntegration` 通过两后端首次初始化、Win11／builtin 注册表、Ready 复用、工作目录、退出码 7 与 wineserver 等待的真实 `-race` 检查，合计 70.68 秒，通过记录位于 `/tmp/gryph-versioned-runtime-integration.log` 的该测试段。全自动升级检查也通过，两后端合计 117.36 秒：覆盖真实活动／空闲 server 锁、活动时拒绝且不改 marker、实际取消后保留 pending、拒绝其他目标、同目标重试，以及 Windows 创建的用户文件和注册表值保留，日志为 `/tmp/gryph-versioned-runtime-upgrade-fixed.log`。两个升级输入是具有完整清单、ID 不同的真实 `0007` 包，验证版本切换流程，不作为旧安装包 `0005` 到新补丁的游戏回归。

真实完整 payload 在临时安装根目录的检查确认：`install` 不切换 `current`，重复 ID 被拒绝，显式 `activate` 保留旧目录和文件摘要，活动 stage 不能被覆盖；记录为 `/tmp/gryph-versioned-install-check.log`。随后已完成用户运行环境的实际安装与激活，两款 prefix 的 marker 均为 r1／Ready。明日方舟真实升级耗时 15.88 秒，注册表及服务退出检查通过，日志为 `/tmp/gryph-arknights-r1-upgrade-20261021.log`；游戏退出和再次启动由上述会话单独验证，不能只据 marker 判断。

空间音频修复的独立对照中，旧实现初始 Reset 返回 `E_NOTIMPL`；修复后初始／停止后 Reset 为 `S_OK`，运行中为 `SPTLAUDCLNT_E_STREAM_NOT_STOPPED`，两轮 Start／Stop 成功。静音流检查使用真实默认设备的 48 kHz 单声道 float32 格式，分别提交 100 和 25 个非空事件周期，共 250 个静音缓冲区，耗时 1,263 ms，日志为 `/tmp/gryph-runtime-smoke-spatial-stream.log`。没有复现游戏日志中的 `AUDCLNT_E_BUFFER_TOO_LARGE`，没有据此改动缓冲大小或设备周期，也不据此宣称游戏音效已修复。

| 层级 | 当前证据与剩余工作 |
| --- | --- |
| 依赖 | 已通过 x86_64 架构／库路径检查、GStreamer 插件及移位加载、共享 patched MoltenVK 加载、libusb 1.0.29 实际加载 |
| 完整 Wine／stage／安装 | `finewine-26.3-1.2.5-r3` 已安装并激活，含 `0001–0010`；旧版本保留，23 个关键组件摘要已验证 |
| Mono／Gecko | 官方包校验与包含离线包的首次 prefix 初始化已通过；.NET 程序及 Gecko 页面功能未专项验证 |
| prefix 与 Windows 工具 | 新 ID 的两后端首次初始化和真实升级 `-race` 均通过；两款实际 prefix 已升级，原生入口已重启并分别完成一次正常退出 |
| TLS | `/tmp/gryph-runtime-smoke-tls.log`：证书验证开启，HTTP 200，读取 256 字节，不跟随重定向 |
| D3D11／DXMT | `/tmp/gryph-runtime-smoke-d3d11.log`：确认 DXMT，feature level 11.0，128×128 逐像素回读通过；未测游戏场景 |
| Vulkan | `/tmp/gryph-runtime-smoke-vulkan-readback.log`：在 Apple M5 Pro 的 graphics queue 0 上完成 128×128 清屏、复制和全像素回读，RGBA 为 64、128、191、255（容差 1）；未测 swapchain 或呈现 |
| 音频 | `/tmp/gryph-runtime-smoke-audio.log`：枚举到 1 个有效输出设备；未测实际发声 |
| 视频 | `/tmp/gryph-runtime-smoke-video-fixed.log`：同一官方 MP4 解码 30 帧 RGB32，时间戳推进，未再出现上述断言；未测呈现、长时间播放和音画同步 |
| 用户数据与注册表 | 所列目录和游戏／SDK 注册表键已迁移；源文件保留、LocalLow 比对一致、源 `user.reg` 摘要不变、重复导入拒绝且卸载挂载；两款游戏均进入保留登录状态的画面，未重做完整登录流程 |
| 两款游戏 | 终末地正式入口通过 SDK 检查，Vulkan 实景、移动、剧情、最终原子 job 构建正常退出和服务回收已观察；明日方舟 r1 已确认 DXMT／D3D11、主界面、菜单、TR-1 敌人移动及结算、用户手动部署、正常退出，用户确认语音和游戏音效正常；仍有终末地显示锁挂起与明日方舟首次启动异常，攻击／治疗特效、终末地实际音效和长时间稳定性待验收 |
