# 显示锁 owner 的诊断 snapshot

`patches/standalone/0008-ntdll-trace-msync-mutex-owner-snapshot.patch` 已纳入补丁序列，针对 CrossOver 26.3 standalone 源码中的 `dlls/ntdll/unix/msync.c`。诊断候选 `finewine-26.3-1.2.5-diag1` 已完成 source、增量 build、独立 stage 和真实跨进程验证，位于 `build/standalone-runtime/stage/finewine-26.3-1.2.5-diag1/`，未 install／activate。正式运行环境未因本项操作切换；该补丁不是显示锁挂起的修复。

补丁仅在 `TRACE_ON(sync)` 为真时，给已有 `msync_query_mutex_obj()` 查询追加一行 snapshot。`MutantBasicInformation` 的赋值、返回值、锁的获取／释放以及服务器协议均保留原样。诊断只有 msync 后端有效；没有日志不代表 mutex 无 owner，仍可能是对象不存在、未使用 msync、TRACE 未启用、查询失败或候选 ntdll 未加载。

## 与已有 probe 对照

[`tests/display-lock-probe.c`](../tests/display-lock-probe.c) 先输出当前 wineserver 下的进程／线程 inventory，再只打开已有的 `display_device_init` 命名 mutex 并查询 BasicInformation。探针不获取、等待或释放该 mutex；它的 `NtClose` 仅关闭查询句柄。API 仍不支持 `MutantOwnerInformation`，所以 stdout 中的 `owner_pid_tid=unavailable_in_wine_basic_query` 仍然准确；owner TID 只来自候选补丁的 TRACE snapshot。

以下命令供对明确选定的会话取证使用，已在下文记录的一次健康正式游戏会话中执行。`GRYPH_DIAG_PREFIX` 必须设为目标会话的绝对路径，探针可执行文件也必须已存在。先独立确认这个 prefix 的 r1 wineserver 仍在运行、初始化已完成，并核对其可执行文件；同名但来自另一 prefix 的进程不能作为依据。不可通过切换活动游戏的 runtime 来临时启用诊断。

游戏无需全程开启 `trace+sync`。`dlls/ntdll/unix/debug.c` 的 `init_options()` 在各自进程内读取 `WINEDEBUG`；新增 snapshot 在发起 Query 的探针进程内执行，从共享 msync 对象读取 owner。2026-10-22 已用静默 r1 持有者与单独开启 TRACE 的 diag1 probe 验证这条路径。

本候选与 r1 stage 的 `bin/wineserver` SHA256 均为 `ceb4841e751354a17161fbccb8abed0a9890e70e9f5e375f77baadfda11e7c83`，服务器协议未修改。以下使用 diag1 的 loader、ntdll／库和现有会话对应的 r1 server 路径，不调用 launcher 的 Prepare、不请求 runtime 迁移，也不等待整个游戏会话退出。命令应在未继承其他 Wine／CrossOver／图形后端覆盖变量的干净终端中执行。

```sh
GRYPH_DIAG_RUNTIME="/Users/yuchenzhang/Documents/Projects/Endfield_FineWine/build/standalone-runtime/stage/finewine-26.3-1.2.5-diag1"
GRYPH_SESSION_RUNTIME="/Users/yuchenzhang/Library/Application Support/Gryph Launcher/Runtime/finewine-26.3-1.2.5-r1"
GRYPH_CAPTURE="$(mktemp -d /tmp/gryph-display-owner.XXXXXX)"
env WINEPREFIX="${GRYPH_DIAG_PREFIX:?set the existing session prefix}" WINEARCH=win64 \
  WINELOADER="$GRYPH_DIAG_RUNTIME/bin/wine" \
  WINESERVER="$GRYPH_SESSION_RUNTIME/bin/wineserver" \
  WINEDLLPATH="$GRYPH_DIAG_RUNTIME/lib/wine" \
  DYLD_FALLBACK_LIBRARY_PATH="$GRYPH_DIAG_RUNTIME/lib:$GRYPH_DIAG_RUNTIME/lib/wine/x86_64-unix:/usr/lib" \
  WINEMSYNC=1 ROSETTA_ADVERTISE_AVX=1 \
  WINEDEBUG=+timestamp,+pid,+tid,trace+sync \
  "$GRYPH_DIAG_RUNTIME/bin/wine" /tmp/gryph-display-lock-probe.exe \
  > "$GRYPH_CAPTURE/stdout.txt" 2> "$GRYPH_CAPTURE/trace.txt"
```

这条命令只适用于上述已存在且匹配的会话。Wine loader 自身并不是严格只读工具：`ntdll/unix/env.c` 的 `run_wineboot()` 打开已有 `\KernelObjects\__wineboot_event` 时直接等待；对象不存在时会启动 `wineboot.exe --init`。server 在核对后退出仍存在竞争窗口，因此“未调用 Prepare／没有 runtime 迁移”不等于“任何环境下都绝不会写 prefix”。目标会话已退出时停止本轮采集，不以重试来建立新会话。已存在但不响应的 server 也可能让探针自身启动或 IPC 阻塞；此时记录该失败，不将探针无输出解释为 owner 为零。

不要在挂起现场使用 `internal/wine/probe`：它会先 Prepare；runtime ID 不同时会尝试初始化／升级并写 pending 标记，最后还会 Wait 所有 prefix 进程。该入口仅用于下面的新隔离 prefix 测试。

每次取证保留 stdout 和 trace。诊断输出的字段含义：

| 字段 | 含义 |
| --- | --- |
| `snapshot` | 本次查询中的瞬时观察，不是稳定 owner 声明 |
| `obj` | 当前 msync 共享对象索引，不是 Windows HANDLE；不同时间可能复用 |
| `owner_tid` | 十进制 Windows TID，可与 probe 的 `thread pid=... tid=...` 对照 |
| `owner_tid_hex` | 同一 TID 的十六进制值，可与 Wine TRACE 前缀对照 |
| `count` | 单独读取的递归计数，不用于反推出 owner |
| `type` | 当前源码中 `MSYNC_MUTEX` 为 4；其他值不能作为 mutex owner 结果使用 |
| `fields_atomic_together=no` | 各字段只读一次，分别为原子 load，组合不是同一时刻的一致 snapshot |
| `basic_query_same_snapshot=no` | TRACE 在 BasicInformation 读取之后，不保证与 stdout 的 Basic 字段一致 |

`owner_tid=0` 是该次 TID 读取时未持有；`owner_tid_hex=ffffffff` 是 msync 的 abandoned 标记，不是可映射线程。其他 TID 只表示读到的 owner 标识。TRACE 前缀的 PID／TID属于查询探针，不能当作 mutex owner。

probe 在同一进程里只查询这个命名 mutex 一次；按 stdout 的 `self_pid`、查询线程以及邻近的 `NtQueryMutant` TRACE，对应本次 `msync_query_mutex_obj` snapshot。`obj` 本身不包含名字，不能脱离该查询上下文把任意 sync 日志指认为 `display_device_init`。

找到对应 inventory 中的 TID 后，`thread pid=...` 提供的是 Windows PID 候选；它和 owner load 并非原子操作。owner 可能已经释放、换主或退出，TID 也可能在较晚取证中复用。未找到时记录 `owner_mapping=unresolved_snapshot`，不要根据父子关系、CPU 占用、最早线程或 `PEB.Ldr` 猜 owner。

如确有需要，可再做一次独立、有时间边界的 probe snapshot，保留两次结果。owner 不同就记录 `owner_changed_between_snapshots`；相同也只表示两次观察相同。不要循环等待 owner 稳定，不要为查询获取 mutex。Windows PID 不等于 macOS PID，后续原生进程定位必须另行核对对应关系。

## 一致性与验证界限

单个 TID 使用一次原子 load，避免一次日志内反复读取出不同 owner；count 和 type 仍来自随后各自的 load，不能据此宣称联合状态一致。BasicInformation 使用原实现的读取方式，补丁不把它改成另一套读取语义。追加 TRACE 仍有日志开销，因此用于短时、按需取证，不据此测量性能或推断此前挂起的 owner。

本次验证只覆盖 native x64＋msync 的诊断输出和 BasicInformation 行为；尚未在真实游戏挂起时取得 owner snapshot，不证明挂起根因、锁环或修复。查询日志开销也未作性能评估。探针主体不修改目标对象或进程，不能据此保证整个 Wine 客户端启动和 server 最终落盘没有注册表写入。

## 安装与激活边界

2026-10-22 00:33:13（UTC+8），对正式 Endfield 会话 `20261022-003127-1564396078` 执行一次上述直接 loader 查询，预先确认 r1 server 64722 与该 prefix 的 server lock 对应。游戏继续使用 r1，probe 使用 diag1 并单独开启 `trace+sync`，未调用 Prepare 或切换 current。结果为 `display_device_init present=no`；真实官方父进程 PID 220 只有 TID 224，挂起数为 1，`PEB.Ldr=NULL`。这是健康会话的瞬时记录，未取得此前挂起的 owner，也不能证明挂起父进程与原故障有关。stdout／trace 分别为 `/tmp/gryph-display-lock-atomic-healthy.stdout` 和 `/tmp/gryph-display-lock-atomic-healthy.trace`；该游戏随后正常退出。

可直接从已验证的 stage 显式运行探针，不需要 install 或 activate。若之后需要保留为已安装版本，在本仓库根目录执行 `python3 scripts/build-runtime.py install --runtime-id finewine-26.3-1.2.5-diag1`；该命令拒绝覆盖同名已安装版本，也不切换 `Runtime/current`。安装后只需把上面 `GRYPH_DIAG_RUNTIME` 改为对应安装目录。

只有后续决定让新游戏会话使用候选时，才在相关会话退出后执行 `python3 scripts/build-runtime.py activate --runtime-id finewine-26.3-1.2.5-diag1`，再走正常启动器准备流程。activate 只切换 current 指针，不自动迁移 prefix，也不是挂起恢复命令。本项没有执行 install／activate。

## 静默 r1 持有者与 diag1 探针的独立组合

[`tests/display-lock-owner-holder.c`](../tests/display-lock-owner-holder.c) 是仅供新隔离 prefix 使用的真实持锁 fixture。它核对自身 `WINEDEBUG=-all`，创建精确的 `\Sessions\<session>\BaseNamedObjects\display_device_init` 并由初始线程持有；另一个 r1 fixture 进程只发送专用 release event。等待有 90 秒边界，正常释放后自然退出，不操作其他 prefix。

[`tests/verify-display-lock-probe-attachment.py`](../tests/verify-display-lock-probe-attachment.py) 通过 r1 的 `internal/wine/probe -runtime` 校验 runtime 并准备全新临时 prefix，然后在持有者存活期间直接启动 diag1 probe。只有这两个独立的查询进程分别使用 `trace+sync` 和 `-all`；diag1 从未对活跃 prefix 调用 Prepare。复现命令：

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
  tests/display-lock-owner-holder.c \
  -o build/standalone-runtime/probes/display-lock-owner-holder.exe -lntdll
python3 tests/verify-display-lock-probe-attachment.py
```

2026-10-22 00:24（UTC+8）的真实结果：r1 fixture 报告 Windows PID 32／TID 36，diag1 probe PID 220／TID 224 的唯一新增 snapshot 为 `obj=69 owner_tid=36 owner_tid_hex=00000024 count=1 type=4`。inventory 包含 `thread pid=32 tid=36`；Basic 为 `current_count=0 owned_by_probe=0 abandoned=0`。TRACE 关闭轮 Basic 相同且没有新增 snapshot；静默 holder 日志也没有新增 snapshot。通过 release event 正常释放，fixture 和该隔离 prefix 的 server 自然退出。

两轮查询各自前后，`gryph-prefix.json`、`.update-timestamp`、`system.reg`、`user.reg`、`userdef.reg` 的 SHA256 和纳秒 mtime 全部一致。marker 始终为 r1、ready 且无 pending；整个测试结束后 marker 和 update timestamp 也仍一致，未触发 runtime 迁移。但 server 退出后 `system.reg`／`user.reg` 内容变化，`userdef.reg` 内容不变而 mtime 变化；本轮没有保存查询前的 hive 内容，不能逐项归因这些最终写入，更不能声称完全没有内存注册表变更。查询窗口的文件不变与退出落盘应分别报告。

原始目录为 `/var/folders/4r/gwhc7ww50mgd25838_4y9zgw0000gn/T/gryph-diag1-attach-d3xmcazf`。关键日志和 checkpoint 另存于 `build/standalone-runtime/diag1-attachment-evidence/`：`holder.log`、`probe-on.stdout`、`probe-on.trace`、`probe-off.stdout`、`probe-off.trace`、`release.log`、`checkpoints.json`、`after-exit.json`。正式游戏 prefix、活动 runtime 和游戏进程均未操作；这项验证提供的是诊断可用性证据。

## 真实跨进程验证

测试源码为 [`tests/msync-owner-snapshot.c`](../tests/msync-owner-snapshot.c)，日志核对器为 [`tests/verify-msync-owner-snapshot.py`](../tests/verify-msync-owner-snapshot.py)。控制进程创建唯一命名测试 mutex，另一个真实 Windows 子进程的初始线程按管道握手获取、递归获取、逐次释放并持锁退出。持有者通过管道报告自己的真实 PID／TID，控制进程同时核对 `CreateProcessW` 返回的进程／线程标识。Basic 查询使用单独的 `MUTANT_QUERY_STATE` 句柄；测试中的获取／释放使用其他句柄，不能混同于只读取证 probe。

十个阶段分别为：未持有、子进程持有、重复只读查询、递归持有两次、释放一次、完全释放、持锁退出前、持有进程退出后、控制进程接手 abandoned mutex、最终完全释放。每阶段检查真实 BasicInformation 的 CurrentCount／OwnedByCaller／AbandonedState；TRACE 开启时还逐条核对 TID、计数、类型和共享对象索引。管道与进程等待均有 10 秒边界，没有 mock，也不等待 owner 稳定。

复现时从 FineWine 仓库根目录编译测试，再为每轮创建新 prefix，通过启动器校验候选 manifest 和组件后执行。例如，重做 TRACE 开启轮：

```sh
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
  tests/msync-owner-snapshot.c \
  -o build/standalone-runtime/probes/msync-owner-snapshot.exe -lntdll
GRYPH_OWNER_ROOT="$(mktemp -d /tmp/gryph-diag1-owner-check.XXXXXX)"
GRYPH_OWNER_RUNTIME="$PWD/build/standalone-runtime/stage/finewine-26.3-1.2.5-diag1"
GRYPH_OWNER_EXE="$PWD/build/standalone-runtime/probes/msync-owner-snapshot.exe"
(
  cd ../gryph-launcher
  direnv exec . go run ./internal/wine/probe \
    -prefix "$GRYPH_OWNER_ROOT/prefix" -backend vulkan \
    -runtime "$GRYPH_OWNER_RUNTIME" -wine-debug +timestamp,+pid,+tid,trace+sync \
    "$GRYPH_OWNER_EXE"
) > "$GRYPH_OWNER_ROOT/run.log" 2>&1
python3 tests/verify-msync-owner-snapshot.py "$GRYPH_OWNER_ROOT/run.log" --trace on
```

TRACE 关闭轮使用另一个新 prefix，将 `-wine-debug` 改为 `-wine-debug=-all`，核对器使用 `--trace off`。r1 基线也使用另一个新 prefix，并显式选择 r1 的 stage；不使用正式游戏 prefix。

2026-10-21 的三轮检查均通过启动器 `internal/wine/probe` 的显式 `-runtime` 入口执行，使用三个全新隔离 prefix，并等待这些测试 prefix 的进程自然退出：

| 运行环境／TRACE | 隔离 prefix | 结果 |
| --- | --- | --- |
| diag1／`trace+sync` | `/tmp/gryph-diag1-owner-on.u3MqIF/prefix` | 10 阶段通过，10 条目标 snapshot；真实持有者 Windows PID 224／TID 228，owner TID 全部对应 |
| diag1／`-all` | `/tmp/gryph-diag1-owner-off.yNCaLo/prefix` | 同样的 10 阶段 Basic 检查通过，没有新增 owner snapshot |
| r1 基线／`-all` | `/tmp/gryph-r1-owner-baseline.8d6zxR/prefix` | 同样的 10 阶段 Basic 检查通过，没有新增 owner snapshot |

TRACE 开启轮中，递归阶段为 TID 228／count 2；子进程退出后为 `ffffffff`／count 0，Basic 的 abandoned 为真；控制进程获取后为自身 TID 36／count 1，Basic 的 OwnedByCaller 为真、abandoned 为假。所有结果都是各次 snapshot；不同 prefix 中的 Windows ID 可以相同，不能据此视为同一进程。

日志和构建记录保存在 `build/standalone-runtime/`：

- `diag1-source.log`、`diag1-build.log`、`diag1-stage.log`：source、增量构建与独立 stage。
- `diag1-owner-trace-on.log`、`diag1-owner-trace-off.log`、`diag1-owner-r1-baseline.log`：三轮真实运行原始日志，包含初始化输出。
- `diag1-owner-verification.log`：三个原始日志的字段核对结果。
- `diag1-signature.log`：候选 ntdll 的 x86_64／ad-hoc 签名信息；候选 wine、wineserver、ntdll 的严格签名检查均成功。
- `diag1-api-check.log`、`diag1-exports.diff`：六个 API／协议相关源文件摘要保持原值，候选 ntdll 的 290 个已定义外部符号与 r1 相同。
- `diag1-payload.sha256`：候选 manifest 和 ntdll 的摘要；23 个 manifest 组件中，仅 ntdll 的摘要与 r1 不同，既有补丁摘要全部保留，仅增加 `0008`。

这些运行未 install／activate 候选，也未将测试指向正式游戏 prefix。初始化日志仍保留其原始 OLE、MSI 等输出；通过结论只针对上述真实 mutex 检查，不宣称初始化日志完全无错误。
