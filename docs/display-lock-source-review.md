# 显示锁重入复现与修复验证

2026-10-22，独立 Win32 GUI 在 r1 下真实复现了进程内 `display_lock` 自锁，完整线程栈见下文。r2 的 `standalone/0009` 通过了同场景全屏检查，但真实 Win32 最大化后拖边恢复增加约300ms等待。r3 用 `standalone/0010` 将禁止查询抢先执行限定到显示模式设置调用；已完成全屏和最大化恢复回归，01:48 安装并激活。此前终末地挂起只确认了 `get_display_device_init_mutex()` 内等待，没有当时的 owner TID；它与本次进程内自锁的关系仍未闭合。owner 的按需获取方式见 [owner snapshot 说明](display-lock-probe-owner-snapshot.md)。

## 两把锁和已确认的调用顺序

`dlls/win32u/sysparams.c:167` 的 `display_lock` 是进程内普通 pthread mutex。`lock_display_devices()` 在 `:2821` 取得它，缓存需要更新时又在 `update_display_cache_from_registry():2547` 等待会话命名 mutex。`get_display_device_init_mutex():327–343` 使用 `NtCreateMutant(OBJ_OPENIF)` 后调用无超时、不可警醒的 `NtWaitForSingleObject`。Windows mutex 可以由同一 Windows 线程递归取得；pthread 的 `display_lock` 没有递归属性。

首个 `add_gpu():1703` 取得命名 mutex，直到 `release_display_manager_ctx():2226` 才释放。其间 `winemac.drv/display.c:1109–1168` 继续枚举 adapter、monitor 和模式，进入 `cocoa_display.m:928–1014` 的 NSScreen、CoreGraphics、IOKit／EDID 读取。这条路径确实扩大了跨进程锁的持有范围，但这些枚举函数没有显式 `OnMainThread`；不能直接宣称这里存在一个等待mac主线程的锁环。AppKit内部的同步行为也不能仅靠Wine源码证明。

已检查的普通返回路径有配对释放：三个 source registry helper（`:517–580`）、registry cache刷新（`:2547–2604`）和 device-manager context收尾。`lock_display_devices()` 的成功早退是向调用者返回“锁仍持有”；由调用者配对 `unlock_display_devices()`，不是单凭早退即可判断泄漏。

`display_mode_changed():4300–4326` 在 `update_display_cache(TRUE)` 和 primary mode查询均返回、各自解锁后，才同步发送桌面 `WM_DISPLAYCHANGE`。不能用这个发送点闭合“持命名 mutex 同步跨进程消息”的环。

## 值得保留的具体候选

**进程内 QUERY 重入。** `apply_display_settings():4345–4383` 持有 `display_lock` 调用 driver。非虚拟桌面且 `EmulateModeset` 未启用时，`macdrv_ChangeDisplaySettings()` 经 `macdrv_set_display_mode()` 进入 `OnMainThread`。后者在等待同步block完成期间主动处理已有的 `QUERY_EVENT`（`cocoa_event.m:489–539`）。`QUERY_MIN_MAX_INFO` 可依次进入 `query_min_max_info()`、`sync_window_min_max_info()`、`NtUserGetWinMonitorDpi()`、`monitor_dpi_from_rect()`，最终再次进入同一线程的 `lock_display_devices()`（`sysparams.c:4690`）。

若QUERY在这个时间窗口进入，形成“线程T持有display_lock → OnMainThread处理QUERY → 同一线程T再次等待display_lock”。即使Cocoa端query超时或主线程block已完成，T也必须先从当前handler返回，才能检查finished；外层超时本身不能解除这次pthread自锁。本次真实栈经 `QUERY_RESIZE_START → sync_window_min_max_info` 进入相同的 DPI 查询链。该driver调用阶段通常不持有命名mutex；同PID其他线程因display_lock排队也只能解释pthread锁等待，不能自动解释此前的命名mutex等待。要连接旧挂起，还缺实际命名mutex owner及它到这条自锁链的另外一条依赖边。

复现程序在同一窗口线程上调用真实模式设置，操作者同时执行原生zoom／fullscreen；没有人为持锁、注入query或修改API返回值。模式设置可能影响macOS全局显示，因此在游戏退出后运行，并由Wine外部监督进程记录、核对原生显示配置。鼠标操作和线程时序仍影响是否命中；一次300轮成功不等于该版本绝无重入。

## 当前配置中的可达条件

2026-10-22再次核对，本分支没有“默认启用模式模拟”的保护：`sysparams.c:169` 的静态 `emulate_modeset` 初值为false；`:5943` 仅在读到配置时覆盖，真值接受y／t／1及大写。配置来自HKCU的 `Software\Wine\X11 Driver`，应用专用 `Software\Wine\AppDefaults\<exe>\X11 Driver` 优先（`get_config_key():5780`）。名字虽含X11，win32u的这个开关同样控制macdrv调用。

本次只读检查Endfield的落盘 `user.reg`、`system.reg` 没有 `EmulateModeset` 值，user hive的 `Software\Wine\AppDefaults` 下也没有应用覆盖。因此配置文件支持“保持false”的判断；它不是旧挂起当时内存变量的回溯证明，也没有向当前游戏发起注册表查询。`is_virtual_desktop()` 则读取server共享desktop上的 `DF_WINE_VIRTUAL_DESKTOP`，不由这个registry开关决定；本项没有读取旧挂起时的该flag，不能仅凭没有看到desktop配置就宣称它必为false。

| 必要条件 | 支持或排除证据 |
| --- | --- |
| 请求确实进入driver | 非虚拟desktop、emulate=false；模式匹配成功且不是detached／被driver忽略的非primary请求 |
| 原调用线程持有display_lock | apply在调用driver前取得，写回current settings完成后才释放；即使cache serial已新，重入仍先锁pthread mutex，不能靠缓存快路径避开 |
| 同一线程有macdrv事件队列 | `create_cocoa_window():486–517` 用当前线程数据和queue创建窗口；`macdrv_create_win_data():565` 要求HWND属于当前Windows线程 |
| QUERY投递到该线程 | WineWindow持有创建者queue；另一个GUI线程的query不构成这里的同线程重入 |
| QUERY在block完成前被取出 | OnMainThread只在finished仍为false时处理普通QUERY；若block已经完成，不进入该handler |
| QUERY允许抢先执行 | 两处min/max query（`cocoa_window.m:3018,3326`）均走flags=0；会转换成普通QUERY，而不是NO_PREEMPT_WAIT |

如果引擎由没有macdrv queue的渲染worker调用模式设置，OnMainThread走semaphore分支，不处理本线程QUERY；这排除了这里的同线程自锁路径。引擎线程名或CPU占用不能证明它有没有queue。`DISPLAYS_CHANGED`只是另一种事件；OnMainThread这一层只主动取普通QUERY，不直接取DISPLAYS_CHANGED。

## 上游与本地已有改动

本地Wine子仓库只有 `2cd24ea` 这一个CrossOver 26.3.0导入baseline，没有可追溯的上游提交图或remote。r1没有修改上述sysparams／Cocoa事件／窗口路径；诊断0008只改ntdll，候选0009才修改下文三个Cocoa请求。所以下表是源码控制流对照，不把“看起来已经包含”夸大成Git ancestry验证。

已读取以下上游完整补丁原文；WineHQ邮件页面返回403、Bugzilla返回反爬页面，未把这些不可读页面的正文当证据，改用Wine项目GitHub mirror的完整commit patch：

| 上游提交 | 本地对应与界限 |
| --- | --- |
| [7164987a](https://github.com/wine-mirror/wine/commit/7164987a9cef15c4687219562719ccc3a181d92d.patch)，2024-12-04 | 消除lock_display_devices自身的递归重试；本地使用force分支，没有这条旧递归。它没有处理Cocoa QUERY重入 |
| [81084324](https://github.com/wine-mirror/wine/commit/810843242991bfc4514921b787043a0cce72e2b4.patch)，2024-12-04 | 把display_lock提前到cache检查／更新前；本地已有相应范围，不宜重复回移锁作为现成修复 |
| [4d17c846](https://github.com/wine-mirror/wine/commit/4d17c8464237c9710f728ff5573fbd2be3db8a2c.patch)，2024-12-09 | 进一步覆盖winstation判断；本地同样先锁后判断。仅凭其Bug编号不能认定它修复本次问题 |
| [21623338](https://github.com/wine-mirror/wine/commit/21623338ab8e585728bc1f2abafe3418a0636b02.patch)，2024-09-30 | 引入EmulateModeset，默认false；本地保留该registry入口及driver分支 |
| [33610da6](https://github.com/wine-mirror/wine/commit/33610da6b4f5d9ad052173f005fdb735dc471445.patch)，2016-02-04 | 为IME查询引入WineQueryNoPreemptWait，避免等待主线程时抢先处理导致乱序挂起；本地保留机制，但min/max两处调用没有使用它。这是相关设计先例，不是min/max的已知修复 |

同期 [a1a93ce1](https://github.com/wine-mirror/wine/commit/a1a93ce1933e53183855451c34532a0a99e0d67d.patch) 将query参数改成flags；[2f68e471](https://github.com/wine-mirror/wine/commit/2f68e47167925993947ac07e360e9fa251c50979.patch) 则改变没有event queue时的OnMainThread实现。本地已具备这两项机制。当前分支已把resize结束改成普通异步事件，与 [83f6470c](https://github.com/wine-mirror/wine/commit/83f6470c0e325f8e25062eeb21fa2ffc0dbaa50f.patch) 一致；不能把所有resize阶段都笼统视为同步QUERY。

检索了GitHub mirror中cocoa_event.m的45条文件历史及sysparams.c最近100条文件历史，并查看查询时master的 [OnMainThread](https://raw.githubusercontent.com/wine-mirror/wine/master/dlls/winemac.drv/cocoa_event.m)、[两处min/max query](https://raw.githubusercontent.com/wine-mirror/wine/master/dlls/winemac.drv/cocoa_window.m) 和 [apply_display_settings](https://raw.githubusercontent.com/wine-mirror/wine/master/dlls/win32u/sysparams.c) 完整相关函数：仍保留普通min/max QUERY、等待时处理QUERY、持display_lock调用driver这三个特征。未找到能直接移植的对应修复；这不是全仓库或全部商业分支没有修复的证明，master链接也不是固定提交版本。

## 非全局显示复现与最小实验候选

目前没有确认一条只用现成Win32 API、保证不操作macOS显示且能覆盖该QUERY自锁的复现路径。已排查的捷径：

- 指定mode的 `CDS_TEST`／`CDS_NORESET` 在 `NtUserChangeDisplaySettings():4419–4421` 返回，不覆盖driver。无devname且无devmode的分支却在`:4414`提前进入apply，不能把null mode＋CDS_TEST当作可靠的无副作用测试；user32的W入口直接转发，没有另一层保护。
- EmulateModeset或虚拟desktop会跳过driver，适合作排除对照，不能复现OnMainThread环。
- EnumDisplayMonitors先复制monitor信息，再解锁并调用应用callback（`:4580–4620`）；在callback中调用显示查询没有持有外层display_lock，不能据此重现本候选。
- 普通窗口移动／大小变化并不等于本机zoom／fullscreen的min/max delegate被调用；也不保证同时覆盖模式设置线程的持锁范围。
- Cocoa的setMode在“目标与当前原生mode匹配”时仍能经过OnMainThread而在全局CG设置前返回（`cocoa_app.m:969–972`）。这可以作为后续no-op复现方向，但Windows模式匹配与原生比较条件不同：前者忽略部分pixel-size／IO flags，而且取第一个匹配项；仅请求EnumDisplaySettings得到的尺寸不足以保证落入原生no-op。没有核对最终CG mode前，不在正式游戏旁执行。

[`standalone/0009`](../patches/standalone/0009-macdrv-defer-display-dependent-window-queries.patch) 给 `QUERY_RESIZE_START` 和两处 `QUERY_MIN_MAX_INFO` 加上现有的 `WineQueryNoPreemptWait`。`OnMainThread` 不再抢先处理这些请求；正常 `QS_SENDMESSAGE`／`QS_ALLINPUT` 事件泵仍处理它们。Cocoa等待模式也执行主线程request，因此后续min/max更新和query完成回复可以送达。补丁没有改变mutex、API返回值或协议。

最大化恢复的0.3秒等待现已复现：`setMacDrvState` 从普通同步 `OnMainThread` 内发送resize-start，r2不允许该线程抢先处理，直到Cocoa query超时才继续。min/max请求在类似交叉等待中是否使用旧约束仍是边界；已测的动态约束能够及时生效。普通 `QUERY_RESIZE_SIZE` 还可能调用应用的 `WM_SIZING` 处理器，0009没有覆盖所有应用回调中的显示查询。

[`standalone/0010`](../patches/standalone/0010-macdrv-limit-query-deferral-to-display-mode-waits.patch) 恢复上述三处query的原flags，将 `macdrv_set_display_mode` 改用 `OnMainThreadNoQueries`。它复用原同步实现，但使本次等待的有效queue为nil，完整走已有的semaphore创建、通知、等待和释放路径；不会取出应用query，也不会因未读的query持续唤醒kevent而忙等。新入口在原生主线程上直接执行block，避免排队后等待自身。其他 `OnMainThread` 调用保持原处理方式。

Cocoa私有query等待会处理 `requestSource`，因此仍可执行排队的显示模式block和query完成回复；请求串行队列在block执行前已释放。没有改锁、丢弃query或设置虚假的完成结果。系统显示调用和同步block本身仍无总超时，可能消耗嵌套Cocoa query原有的有限等待，不能把本修复写成所有系统显示操作均有界的保证。

## 已执行的真实复现与候选对照

下表目录均位于 `/var/folders/4r/gwhc7ww50mgd25838_4y9zgw0000gn/T/`，复用同一独立prefix；各GUI产物摘要见后文。每轮结束后原生guard核对baseline完全一致，均未执行恢复。

| 运行环境与操作 | 结果 | 证据目录 |
| --- | --- | --- |
| r1，原生zoom | 300次完成，没有触发自锁 | `gryph-query-reentry-jl3r0w7x` |
| r1，原生fullscreen | iteration 109有BEGIN无END；真实栈确认同线程自锁；120秒监督超时清理 | `gryph-query-reentry-8qpwqga2` |
| r2，原生fullscreen | 300次返回0；1个resize-start和3个min/max经NO_PREEMPT派发；最大模式调用126ms | `gryph-query-reentry-cl57jh6d` |
| r2，先zoom，再在循环中拖左边恢复缩放 | 300次返回0；最大模式调用29ms；日志记录frame由1520×869变为1371×869 | `gryph-query-reentry-b49wnbej` |
| r2，动态约束、native zoom和fullscreen | 新约束800×480至1000×700生效；300次完成；fullscreen期间最长一次调用2328ms | `gryph-query-reentry-1ac6zh0c` |
| r2，WM_SIZING内真实monitor/DPI查询 | 两次拖边查询成功，ENTERSIZE→SIZING→EXITSIZE次序正确；300次完成；查询发生时in_call=0，未覆盖持锁重入 | `gryph-query-reentry-_z4fgtv4` |
| r2，F3 Win32最大化后直接拖边恢复 | style确认WS_MAXIMIZE；恢复在.514开始、.817继续、.823才处理resize-start；约300ms新增等待，消息顺序仍正确，300次完成 | `gryph-query-reentry-2nsy8arv` |
| r3，原始fixture原生fullscreen | 300次完成、退出0、无超时；最长模式调用2360ms位于全屏切换，原生显示baseline不变；未确认快捷键退出全屏 | `gryph-query-reentry-5ww5htxw` |
| r3，F3真实最大化、拖边恢复 | 300次完成、退出0、无超时；两次SetWindowStyle→ShowWindow分别为0ms和3ms，未出现r2约300ms等待；此轮未记录WM_SIZING，不能替代完整拖动消息契约验证 | `gryph-query-reentry-9594r4s0` |

r3 的 `gryph-query-reentry-mgz_u98d` 在等待操作者点击 Start 时达到120秒上限，未完成循环，不计通过。监督器只清理临时prefix，原生显示baseline核对不变。

r1的 `gui-hang.sample.txt:576–589` 保存 `NtUserChangeDisplaySettings → apply_display_settings → macdrv_ChangeDisplaySettings → macdrv_set_display_mode → OnMainThread → macdrv_handle_event → query_resize_start → sync_window_min_max_info → monitor_dpi_from_rect → lock_display_devices → pthread_mutex_wait`。`owner.stdout` 同时识别测试GUI为Windows PID32/TID36，且当时 `display_device_init present=no`。监督器清理后的进程退出0不能覆盖 `timed_out=true`，此轮结论是挂起复现，不是测试通过。

r2原生zoom轮没有设置Win32的 `WS_MAXIMIZE`，不能代替F3真实最大化测试。动态约束轮zoom耗时约340ms，但min/max与resize-start均及时返回，不能将这段动画／布局时间误认成query超时；F3轮的300ms间隔则位于已确认的 `macdrv_SetWindowStyle → setMacDrvState` 同步更新内。

## 真实GUI程序与运行方式

[`tests/display-query-reentry.c`](../tests/display-query-reentry.c) 是native x64 Win32 GUI程序。它在初始GUI线程上捕获primary display的完整 `DEVMODEW`，创建普通可缩放窗口，核对HWND的Windows线程ID等于当前线程，再等待操作者按Start。随后通过窗口timer每100ms尝试一次启动时捕获的模式，总数不超过300，使用 `ChangeDisplaySettingsExW(device, &saved_mode, NULL, 0, NULL)`。这是真实driver路径的实验；没有手动创建、取得或保持显示mutex，也没有注入QUERY或替换API。

窗口标题显示进度，独立 `gui.log` 使用CREATE_NEW打开。日志包含baseline参数、Windows PID／GUI TID、READY、START、每次BEGIN／END及耗时。程序只检查自己的窗口线程；没有读取或修改其他Windows进程。Stop、Esc和关闭在正常消息循环中可结束实验；调用期间若收到关闭请求会推迟到当前调用返回。若GUI线程已自锁，这些操作和WM_TIMER都可能失效，不能把它们当作超时机制。

GUI只重复请求保存的模式，并在成功返回后核对Windows读回的主要字段。它不把读回尺寸一致当作原生CG mode不变，也不在结束时再发一个可能阻塞的Win32恢复请求。原生恢复由Wine之外的 [`tests/display-query-native-guard.m`](../tests/display-query-native-guard.m) 负责：

- capture记录CGMainDisplayID、所有active display的CG mode ID、逻辑／像素尺寸、刷新率、IO flags、origin及mirroring，输出JSON。
- compare只读取这些字段；相同返回0，变化返回2，错误返回1。这只是检查时刻的snapshot，不证明两次检查之间从未临时切换模式，也不覆盖HDR、颜色配置或其他未记录的系统状态。
- restore必须在这个测试prefix的Wine／server全部退出后执行。它先核对main display、active成员和mirroring没有变化，并从当前模式列表寻找与原记录ID及属性完全一致的mode；找不到就报错，不选其他模式。它只对变化的mode／origin提交session配置，不写永久显示偏好，再重新读取核对。拓扑变化或恢复核对失败均显式报错，不能标记恢复成功。

独立prefix只隔离Wine状态，不隔离macOS显示。这个程序允许检验“请求当前模式”是否能覆盖候选，因此仍可能触发真实CG模式操作；运行时应没有游戏。[`tests/run-display-query-reentry.py`](../tests/run-display-query-reentry.py) 先capture，通过launcher显式runtime入口启动GUI，120秒到期后只清理传入的临时prefix，等待server退出，再compare并在确有变化时restore。120秒是触发清理的边界，清理另有有界等待；不是GUI自身能保证从阻塞API返回。它拒绝系统临时目录之外的prefix，核对ready和Vulkan backend；目标runtime由launcher完整验证，必要时正常升级该临时prefix。运行前仍需独立确认prefix空闲；实验锁不能阻止其他不遵守它的启动入口。监督或清理／恢复报错时必须保留baseline并处理错误。

编译命令（仓库根目录）：

```sh
clang -std=gnu11 -O2 -Wall -Wextra -Werror -fobjc-arc \
  -framework Foundation -framework CoreGraphics \
  tests/display-query-native-guard.m \
  -o build/standalone-runtime/probes/display-query-native-guard
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode -mwindows \
  tests/display-query-reentry.c \
  -o build/standalone-runtime/probes/display-query-window-contract-v2.exe \
  -luser32 -lgdi32 -lshell32 -lshcore
```

前四轮使用的原GUI exe SHA256为 `c1f50b18cfeb76d11ee382895eb1d317c325ded1e47e678f4454fa7b42e98c1a`，原生guard为 `7d9fb99d114a739c274e1567a97990aaf128728083a66be2ad163f9e29d4ba0d`。动态约束及monitor查询轮使用 `display-query-window-contract.exe`，摘要 `067086e2065605b741973189c02aba0e472f5109956bc72974732d1267017a71`；F3轮使用v2，摘要 `bfd8c1a06be301f1545f83c433a3945f3c0287a8f4e1b792fb5d18fb7cce8499`。旧产物保留，当前源码对应v2。F2切换尺寸约束；F3真实Win32最大化；F4恢复；`--sizing-monitor-query` 默认关闭，开启时在WM_SIZING中查询真实monitor和raw DPI。

监督器的 `--executable` 选择测试产物，结果记录exe摘要、runtime ID和可选查询开关。`--runtime` 选择完整候选stage；省略时解析并固定启动时的installed current，不会因随后切换current而改变本轮目标。

```sh
python3 tests/run-display-query-reentry.py \
  --prefix /var/folders/4r/gwhc7ww50mgd25838_4y9zgw0000gn/T/gryph-diag1-attach-d3xmcazf/prefix \
  --runtime "$PWD/build/standalone-runtime/stage/finewine-26.3-1.2.5-r2"
```

监督器打印CAPTURE目录和PREFIX／RUNTIME。等 `gui.log` 出现READY，用CUA点Start，再操作该测试窗口的原生green-button zoom／fullscreen；不要以游戏内F11或仅SendMessage最大化代替原生delegate触发。Wine日志开关为 `-all,+timestamp,+pid,+tid,trace+macdrv,trace+display,trace+event,trace+system`，监督器已配置。需保留 `wine.log`、`gui.log`、`native-baseline.json` 和监督结果。人工核对或恢复时使用同一baseline：

```sh
GRYPH_QUERY_GUARD="/Users/yuchenzhang/Documents/Projects/Endfield_FineWine/build/standalone-runtime/probes/display-query-native-guard"
"$GRYPH_QUERY_GUARD" compare "$GRYPH_QUERY_CAPTURE/native-baseline.json"
# 只有确认该测试prefix的全部Wine进程已退出且compare返回2时：
"$GRYPH_QUERY_GUARD" restore "$GRYPH_QUERY_CAPTURE/native-baseline.json"
```

判断标准：BEGIN缺END只是定位线索；超时或窗口不动也可能是其他等待。`trace+display`可证明进入 `macdrv_ChangeDisplaySettings` 并找到匹配mode，`trace+event`显示query类型和Windows TID。但OnMainThread本身没有专门的入口TRACE，不能只靠这些行宣称已经抓到它的重入。正证据应是同一GUI线程的真实嵌套栈：

```text
ChangeDisplaySettingsExW / NtUserChangeDisplaySettings
  apply_display_settings                    [outer display_lock held]
  macdrv_ChangeDisplaySettings
  macdrv_set_display_mode
  OnMainThread
  macdrv_handle_event / macdrv_query_event   [QUERY_RESIZE_START or QUERY_MIN_MAX_INFO]
  query_resize_start / query_min_max_info / sync_window_min_max_info
  get_win_monitor_dpi / monitor_dpi_from_rect
  lock_display_devices / pthread_mutex_lock [same display_lock]
```

若300次完成，只说明这一轮条件下没有触发；若操作者提前关闭或尚未按Start就到期，则这一轮不构成完整复现尝试。即使抓到上述自锁，也仍需另取命名mutex owner才能解释旧挂起，不能据此直接称为旧问题的根因或修复验证。

**命名mutex owner活着但停在系统枚举。** 如果下次owner对应线程确实在NSScreen、CG或IOKit内等待，才检查其进程的mac主线程是否又等待QUERY／显示锁；缺少后一条返回边时只能称为owner阻塞，不能称为锁环。需要owner所在PID的线程关联，另一进程的主线程等待不能自动接到这个环上。

**线程在进程内display_lock持有期间终止。** 普通pthread mutex没有Windows mutant的abandon语义；强制终止确实可能让进程内锁永久保留。`macdrv_ThreadDetach():478` 仅注销事件队列和清理线程数据，`win32u` 的 `thread_detach():7446` 没有通用的display_lock恢复机制。但是没有证据表明游戏实际在该临界区调用过强制终止；也不能把某个未启动、PEB.Ldr为空的线程据此认作旧挂起owner。

## 线程退出清理链与真实对照

server的正常线程终止链为 `thread.c:1609 kill_thread()` → `mutex.c:229 abandon_mutexes()` → `inproc_sync.c:407 abandon_inproc_mutexes()` → `msync.c:796 msync_abandon_mutexes()`。它扫描仍存在的msync mutex对象，匹配Windows owner TID后设置abandoned并唤醒等待者。`macdrv_destroy_event_queue()` 注销Cocoa事件队列，并不是msync owner清理的实现；两者不能混为一条漏释放路径。

`msync_abandon_mutexes()` 的C源码分别赋值tid和count，但r1 wineserver反汇编在 `0x100018640` 使用一条64位 `movq %r14,(%rax)` 写入 `tid=ffffffff,count=0`。共享对象以16字节为单位分配。不能只根据C源码的两行赋值，就把“先发布abandoned、后覆盖新owner计数”的窄窗口指认为当前构建的已证竞态。此处也不把反汇编结果推广为全部源级并发正确性证明。

新增 [`tests/msync-thread-exit.c`](../tests/msync-thread-exit.c) 使用真实Windows线程、独立命名测试mutex及有限等待，对正常return、`ExitThread`、控制线程调用`TerminateThread`三种退出方式分别执行16轮。每轮确认另一个线程确实持锁，等待真实线程结束，再验证 `WAIT_ABANDONED` 接手、释放、正常再次取得和再次释放。r1下48轮全部通过；仅使用既有的隔离测试prefix，不调用显示API、不断言游戏状态，也不附加任何正式进程。

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
  tests/msync-thread-exit.c -o build/standalone-runtime/probes/msync-thread-exit.exe
```

真实运行通过launcher显式r1入口执行，使用的prefix是 `/var/folders/4r/gwhc7ww50mgd25838_4y9zgw0000gn/T/gryph-diag1-attach-d3xmcazf/prefix`；源码中列出的fixture不能改指正式游戏prefix。日志为 `build/standalone-runtime/r1-msync-thread-exit.log`。它排查了简单的线程退出owner残留，未覆盖macdrv事件重入、持pthread锁时强制终止、所有竞争时序或真实挂起。

## 下次挂起所需的最小证据

先取得一轮diag1 query snapshot，并通过同一server的线程inventory定位Windows owner PID／TID。owner为0或ffffffff时，保留原值，不等待稳定；owner存在时，才定向检查它是否在枚举、同步mac主线程、QUERY处理、DLL detach或挂起态。随后只对需要闭合的另一端取线程关联：QUERY自锁需要同一个Windows线程的嵌套调用；跨线程／跨进程环需要各条持有和等待边。线程已消失、snapshot换主或Windows与原生线程关联不足时，明确记录缺口，不据此改变锁语义。
