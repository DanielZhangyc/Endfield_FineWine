# 终末地 Unity Job System 与 Wine 同步开销

2026-10-24。目标是 1080p、TAAU、全高、不插帧稳定 60 FPS，并尽量降低延迟。8-worker 没有形成稳定收益，已停止该参数的战斗复测。新隔离 wineserver 定时器候选通过真实组件正确性检查和开关计时对照，显著缩小了常见等待误差；它默认关闭，未安装到正式运行库，尚无游戏性能修复结论，也未解释战斗中的约 208 ms 间隙。

## 为什么继续调查 CPU 与同步

正式 r3 的结算前战斗段约 58.85 FPS，呈现间隔 P99 为 35.56 ms，超过 50 ms 共 9 次，最长 91.05 ms。同期 drawable 关联 GPU 平均 10.88 ms、P99 14.70 ms，没有 MSL 编译计数增长。

随后呈现诊断候选在第 10–14 秒出现 9 次 58–80 ms 停顿，用户确认一直在战斗；第 69 秒的 381.85 ms 属于结算。该战斗停顿簇没有 MSL/SPIR-V 编译增长，对应 GPU 工作约 10–13 ms，而多数相邻 drawable 工作之间有数十毫秒的间隙。单次 present wait 最大 8.31 ms，无一秒兜底调用。

这支持优先查提交前的任务、同步和调度链，不能证明整个 GPU 空闲，也不能用另一个时间窗的等待栈归因这些长帧。正式版与诊断候选的缓存 UUID、动作和诊断开销不同，不计算二者的提升百分比。完整战斗依据见 [战斗记录](endfield-combat-60fps.md)。

## 引擎与真实配置

游戏为 Hypergryph 定制 Unity `2021.3.34f5`。本地 `boot.config` 已有 `gfx-enable-gfx-jobs=1`、`gfx-enable-native-gfx-jobs=1`；Player 日志仍为 `threaded=1; jobified=0`。该私有日志字段没有公开的完整模式契约，重复写入同样的 Graphics Jobs 配置没有依据。

实际样本有 16 个 `Job.Worker`，另有 2 个后台 worker、4 个 CrossFrame worker。Physics 日志也写 16 workers，但不能仅凭数量相同证明是同一个线程池。M5 Pro 的两个 CPU 性能层分别是 6 个 Super、12 个 Performance；不能解释成 12 个效率核。进程使用四五个核的累计 CPU 时间也不等于 18 个核都已饱和。

公开 [remoteBoot 响应](https://game-config.hypergryph.com/api/remote_config/3/prod-engine/default/default/engine_config) 中有 `balanced-frustum-culling-jobs=1`，以及仅限 PS5 的 worker count 8；未见 Windows 的 worker count 覆盖。响应及解码结果保存在 `build/endfield-combat-60/unity-sync-research/remote-engine-config*json`，原始 SHA-256 为 `1d31c976a59afc625e9a98d25e6e0803e2212939f8473caa57773bc7da2d39bf`。这只证明读取时公开服务返回的内容，不证明本次游戏实际请求、匹配和应用了所有项目。

## Unity 2021.3 的调度线索

[Unity 官方介绍](https://unity.com/blog/engine-platform/improving-job-system-performance-2022-2-part-2)说明，旧 Job System 的共享队列与工作线程唤醒会增加主线程成本；2022.2 使用分散的队列及同步对象，而 2021.3 没有完整回移新队列设计。不能因为版本号高于 2021.3.14 就认定所有调度问题已经消失。

[实现者 Sebastian Schöner 的说明](https://blog.s-schoener.com/2025-01-05-waitonaddress-semaphore/)进一步指出，他为 2021.3 实现的方案受隐藏 boot 配置控制：保持一个 worker 活跃，由它承担唤醒其它 worker 的工作。文章没有公开该键名；其中原生 Windows 的耗时测量不能作为 Wine/macOS 的收益预测。

本地二进制的静态核对结果如下。文件为游戏目录下的 `UnityPlayer.dll`，SHA-256 `9aa9397a6c5ee4fa083ea379b81ff14019eeba26a76d15446318d5947fb3d2d0`。

| 参数 | 当前证据 | 判断 |
| --- | --- | --- |
| `job-worker-count` | 存在真实解析代码；2021.3 官方支持 Standalone 启动参数；已核实 16/8 个实际 worker | 两组战斗未形成稳定收益，不采用 8-worker |
| `job-system-wait-spin-time-ns` | 配置注册默认 500000 ns，存在读取、截止时间比较和后续阻塞调用 | 控制指定任务完成等待的有限自旋阈值，不是已找到上述隐藏开关 |
| `job-batching` | 相邻布尔注册默认 1 | 没有依据重复开启或关闭 |
| `no-main-thread-job-stealing` | 相邻布尔注册默认 0 | 改变任务分工，当前没有足够测量依据 |

自旋键字符串文件偏移为 `0x1B11F70`；注册 VA `0x180023DA4`，默认值初始化 `0x180023DBE`。读取路径为 `0x1800AD6CD–0x1800AD725`，截止时间比较位于 `0x1800AD7B4`；随后经 `0x1800AD7E7 → 0x18047A330 → 0x1805AA2C0` 调用 `WaitForSingleObjectEx(INFINITE)`。这些地址仅对应本文件。

进一步检查 PE unwind 与调用者后，消费者入口确定为 `0x1800AD520`，末尾为 `0x1800AD89D`。它接收具体目标标识、检查编号及代际，睡醒后继续核对同一个目标；至少两个直接调用者在返回后清空原句柄。由此可归为公共的 job/group/fence 完成等待路径，而非仅等待任意新任务的 worker 空闲循环。主线程和 worker 等待子任务都可能使用它，尚无运行时证据证明它就在本次卡顿的关键路径。完整地址、71 处直接引用及局部反汇编见 `build/endfield-combat-60/unity-sync-research/spin-caller-review.md`。

[Unity 2021.3 的 JobHandle.Complete 文档](https://docs.unity3d.com/2021.3/Documentation/ScriptReference/Unity.Jobs.JobHandle.Complete.html)说明，调用线程可能参与执行被等待任务及其依赖。这与公共完成等待的分类相容，但不能用文档替代本地符号映射：目前没有把该 native 入口可靠连接到确切托管注册名。调整自旋阈值会改变等任务完成时的 CPU 占用和进入阻塞的时机，不等价于启用“保留一个活跃 worker”的方案；本轮不试调该参数。

### 已确认的任务等待不经过复杂登记

进一步核对 `0x1805AA2C0` 的实参，`WaitForSingleObjectEx` 固定使用单对象、无限期限和 `alertable=FALSE`。公共任务完成等待先原子减少用户态计数，计数不足时才调用它；在当前 Wine 分派中，这条等待不经过 `msync_wait_multiple` 的 server 登记与确认。因此下面讨论的复杂等待注销及 ACK 休眠修复，不能直接视为该任务等待路径的优化。

另在 `0x180C9188A–0x180C919FF` 找到队列为空、有限重试后进入相同单对象等待的循环。它与 `0x180C91CC0` 唤醒方法有同一 context/current-record 的直接数据流；后者遍历记录数组、跳过当前记录，对选中的每条记录最多释放一个 token。每条记录均有句柄字段，但没有运行时对象身份，不能据此断言句柄互不共享；也尚未连接可靠的线程入口，不能称所有 Job.Worker 都使用这条循环。

这限制了早先共享 semaphore 微基准的适用性：多个线程同时等待同一个对象，与这里逐记录唤醒的布局不能直接等同。上游 auto-event/mutex 的 wake-one 提交也没有改变 semaphore 的 wake-all 规则。HG 帧节奏 timer helper 则明确传 `alertable=TRUE`，机制上与复杂等待登记有关，但实战是否选中该分支仍未知。完整字段、实参及地址证据见 `build/endfield-combat-60/unity-sync-research/sync-path-applicability/review.md`。

## 当前 Wine 实现与改动边界

本地正式 r3 对应源码的 `NtReleaseSemaphore` 优先取 in-process 缓存对象。Apple 分支转到 `msync_release_semaphore_obj`，用 CAS 增加共享计数，再调用 `signal_all`：对直接等待地址使用 `__ulock_wake(...ULF_WAKE_ALL)`，存在已登记的复杂等待者时另发 Mach 通知。热缓存下不是每次释放都向传统 wineserver 发送 RPC。

旧 CPU 窗口中确有 248 个 `msync_release_semaphore_obj → sysv_NtReleaseSemaphore` 栈命中，其中 Timer Fired 220、LPET 28。它们不是调用次数或耗时，没有对象身份和释放数量，也不能证明就是 Unity 全局任务信号量。该窗口不与本次战斗卡顿同步。

`WaitOnAddress` 走另外的地址哈希队列和每线程唤醒路径，不能把它与 msync semaphore 混为一谈。完整函数链、源码行号及样本边界见 `build/endfield-combat-60/unity-sync-research/wine-sync-source-review.md`。

进一步审查确认，`msync_wait_multiple` 在等待 server 登记完成时，若发现对象已就绪，会走提前返回分支。该分支只减普通对象的 `multiple_waiters`，没有减 alert 对象的计数，也没有发送 unregister。上层重查并消费真实对象，但没有补做注销。每次命中带 alert 的该分支都会净留一个计数；随后正常等待的 +1/-1 不会偿还它。server 在第二个对象已就绪时使用 `i > 1`，也会暂留第一个对象的登记；正常 client 收尾会清理，只有与提前返回等缺少注销的路径组合时才可能持留。

现有 stage1/0006 已按对象/TID 去重，固定对象、固定线程不能再描述为每轮无限增加节点。仍可能残留历史 TID 或复用对象槽的登记，alert 计数也不受节点去重限制。计数漂移可使后续没有复杂等待者的 APC 置位仍多发一条 Mach 消息，但不是计数为 N 就发送 N 条。旧节点的唤醒只会促使上层重查，不能据此声称丢 token、错误返回或已经解释游戏停顿。该部分为源码交错结论；完整生命周期与负对照设计见 `msync-early-return/review.md`。

独立真实 API 复现只完成了源码/对象克隆、重新配置和探针源码，随后子任务被工具安全检查中止，提示可能涉及网络安全风险。没有加入诊断插桩，没有编译新候选或执行探针，因此没有计数漂移的实跑结果。准备状态保存在 `build/wine-msync-registration-experiment/STATUS.md`；事后重算 30 个生产输入/运行库文件摘要均未变，`current` 仍为正式 r3。

### 已核对的公开修复

[Whisky v4.6.4-beta.1 发布说明](https://github.com/frankea/Whisky/releases/tag/v4.6.4-beta.1)提及等待登记清理和多对象等待优化。已沿构建 workflow 核实到 `dappermint/winecx@7dbc5b5322a6ef3fb04bdc643c64b188fd641149`，再逐项对照本地文件：

| 方向 | 已核对的变化 | 当前判断 |
| --- | --- | --- |
| server 登记清理 | [8df18268](https://github.com/dappermint/winecx/commit/8df18268539a6ff3ef8bd17f4e0e88766342b3e9) 将 `i > 1` 改为 `i > 0` | 与本地遗漏一致，尚未移植或实跑 |
| client 提前返回清理 | [9be392b3](https://github.com/dappermint/winecx/commit/9be392b3b4b845a87b8b7a4d98fbcd8ded682a04) 调用完整 `server_remove_wait` | 可补齐 alert 计数与注销；本地尚无此修复 |
| 等待登记确认时休眠 | [307f90fd](https://github.com/dappermint/winecx/commit/307f90fdb1b356ebb178bf704a0254e45f1db080) 增加共享状态 3，server 确认时唤醒 | 有针对性地减少无界忙等，但须配套修改 client/server；当前 `WINEMSYNC_SPINS` 不是可用旋钮 |
| 无直接等待者时省略唤醒 | [620d8c54](https://github.com/dappermint/winecx/commit/620d8c542fcd0b3bd8777f1d88f727fbed1c3a09) 拆分共享计数字段 | 虽然对象总大小未变，共享 ABI 已变，不能混用新旧组件 |
| auto event/mutex 只唤醒一个线程 | [a7ef7b3b](https://github.com/dappermint/winecx/commit/a7ef7b3b013bc6bff136d5ef9caea45b48dcaa5f) 修改直接等待队列 | WaitAll 首阶段也使用该队列且尚未消费对象，存在同类静态反例；不直接采用 |
| 队列容量与重复 SetEvent | [3a7a712d](https://github.com/dappermint/winecx/commit/3a7a712d6616aacfa6b9060f21542db7258fc407)、[ef72fdb5](https://github.com/dappermint/winecx/commit/ef72fdb55b9274f61ba42d3c4e7a6981179bd455) | 分别依赖队列拥堵、重复置位负载；本地没有相应瓶颈测量，未调参数 |

不能整文件替换为该上游版本：它没有本地已有的 WaitAll 回滚修复和登记去重，直接覆盖会删除这些行为。发布说明的同步基准改善只适用于作者的 8 线程、20k 唤醒测试，没有游戏 FPS 或本机长帧收益证据。源码历史包含八个相关提交，不能将说明中的“四项性能缺陷”当作四个可直接移植的补丁。原始补丁、完整来源链和各项边界见 `upstream-msync-review/review.md`。

不能直接把释放一个 token 时的 wake-all 改为 wake-one。当前非 alertable `WaitAll(S,E)` 也可能直接等在 S 的共享地址上，且不登记 `multiple_waiters`。若 E 尚不可用，wake-one 恰好唤醒它，它会转去等 E 而没有消费 S；单独等 S 的线程仍睡眠，可能出现有 token 却不能前进。原实现的 wake-all 避免了这个反例。

若后续证据支持研究 Wine 的唤醒开销，应先区分真正消费 token 的单对象等待者与 WaitAll 观察者，再设计局部唤醒策略。必须用真实运行库检查混合 Single/WaitAll、WaitAny、APC、rollback、多 token、跨进程及句柄生命周期。现有局部模拟测试不构成这项改动的正确性验收。

进一步源码复核排除了“只把 WaitAll 移到复杂等待协议，再对单 token 使用 wake-one”的最小方案。即使全部客户端均新版，唯一被唤醒者仍可能在 CAS 消费前被终止；SIGQUIT 路径会直接退出线程，未把通知转交给其它等待者，因而可能留下 count=1、其它线程继续睡眠的状态。若混用旧客户端，旧版 WaitAll 仍会在直接地址等待，原来的观察者反例也会重现。迁移到 `msync_wait_multiple` 还会增加等待 server 注册完成的阶段；该阶段未检查有限 deadline，不能未经验证地扩大到更多等待。上述均为源码交错分析，未声称已经实跑复现；本轮没有制作或部署 wake-one 候选。

另一个小候选是去除 `msync_wait_objs` 对无限等待也执行的 `NtQuerySystemTime`。先做了组件测量：用 `clang -O2 -Wall -Wextra -Werror -arch x86_64` 编译真实 `clock_gettime(CLOCK_REALTIME)` 加 Windows tick 换算程序，在本机执行 9 轮、每轮 100 万次。每轮均值为 19.907–20.369 ns，中位数 20.207 ns。它仅测本机 x86-64 组件路径，不包括 Wine 完整等待、唤醒和游戏调用数量；没有把它当作 runtime A/B。即使条件性假设每帧有 1000 次此类查询，量级也仅约 0.020 ms；1000 并非游戏实测次数。当前不把这个纳秒级开销当作显著优化方向，也不为它替换运行库。源码及原始数据为 `clock-query-cost.c`、`clock-query-cost.csv`。

网络检索中的 [wine-msync issue #10](https://github.com/marzent/wine-msync/issues/10) 不能作为 msync 导致 M5 长卡顿的证据。该报告作者在末次评论撤回了此前对 msync、Wine 版本及自制 helper 的三次归因，确认不同条件下都可复现，最终原因未知。本文不采用其标题或中间更正解释本机 208 ms 停顿。

## 本机真实同步微基准

15:27:59–15:28:25 在新的 `/tmp/gryph-unity-sync-20261024/prefix` 中运行真实 x86-64 Win32 程序，使用已安装正式 r3，probe 明确设置 `WINEMSYNC=1`。没有并行执行本任务的构建、逆向、UI 操作或线程采样。两遍分别按正序和逆序执行，每个条件每遍 48 轮，共 768 轮；纯测量程序用时 5.901 秒，含 prefix 准备的命令用时 25.485 秒，退出 0。所有 token、目标完成数及线程正常退出检查通过，源文件、探针、产物和运行库摘要前后一致。

每轮的工作线程只调用真实 `WaitForSingleObject(work)`；主线程释放 1 个或 N 个 token。空任务记录时间、报告完成然后退出。剩余线程在测量完成后接收清理 token，不加入第二个等待对象，因此没有把测量路径改成多对象等待。建线程、5 ms settling 和清理均在计时区外。ready 握手及 settling 不证明线程已经进入内核阻塞。

以下每格为两遍合并后的中位数／P95，单位 **μs**；每个条件有 96 个样本。

| 等待线程数 | 释放 1 个 token 的调用 | 释放 1 个 token 后目标线程恢复观测 | 释放 N 个 token 后主线程观察全部完成 |
| ---: | ---: | ---: | ---: |
| 1 | 7.80 / 20.05 | 20.30 / 34.05 | 64.65 / 97.40 |
| 4 | 12.40 / 30.33 | 23.60 / 37.98 | 91.25 / 133.55 |
| 8 | 19.40 / 43.30 | 22.70 / 49.13 | 134.80 / 203.82 |
| 16 | 35.65 / 58.20 | 18.60 / 32.45 | 217.80 / 323.62 |

释放单个 token 的调用墙钟成本在两遍中都随等待线程数增加而上升，证明本基准共享对象的释放成本随竞争者数量变化；它没有证明游戏使用同样的共享对象布局，也不再作为继续减少 worker 的依据。目标线程恢复时间没有随人数单调增加；它可以在释放调用返回前开始执行，不能把释放耗时全部当成串行损失。全部完成观测还包含回报 semaphore；空任务、新建线程及后台活动与真实 Unity 任务不同。

这项测量没有复现 58–80 ms 战斗停顿，也未取得游戏每帧释放次数、对象身份及关键路径占比。48 轮的单遍分位数只能作描述性统计，不能排除罕见卡顿。不能将 35.65→19.40 μs 直接换算成游戏 FPS 或输入延迟收益。

源码、原始日志、逐轮 CSV、分位数、编译命令和前后摘要保存在 `build/endfield-combat-60/unity-sync-research/`，分别见 `semaphore-cost.c`、`probe.log`、`raw-rounds.csv`、`summary.json`、`README.md` 和 `run-provenance.json`。

## 已完成的 worker 对照

两组使用同一正式 r3、同一 prefix 和画质，分别预热相同副本，再记录自然战斗。没有要求像素级固定视角；加载、结算和切屏依据用户反馈另行标记。原定回切 16 的第三组已取消，当前不要求进一步人工战斗对照。

`-job-worker-count 8` 确实使 Job.Worker 数量变为 8；后台、CrossFrame、Physics 分别记录，不能假设都受该参数控制。[2021.3 官方说明](https://docs.unity3d.com/jp/2021.3/ScriptReference/Unity.Jobs.LowLevel.Unsafe.JobsUtility.JobWorkerMaximumCount.html)支持该命令行入口，但不保证减少线程会提高帧率。

采样仅保留现有轻量帧记录，比较呈现间隔分位数、超过 33.34/50/100 ms 的次数、最长间隔及 GPU 关联指标。没有同时调自旋、同步提交、Graphics Jobs 或 VSync，也不使用不同 UUID 的诊断候选作为 A 组。两组结果不足以建立可重复收益，故停止扩展 worker 参数；不继续试调 12 或要求回切复测。

现有 `endfield-bootstrap` 正常模式仅接收三个路径，游戏参数固定写在源码中；probe 的额外参数不会自动越过这个限制。已在 `build/endfield-combat-60/unity-sync-research/worker-experiment/` 准备两份隔离 helper：源码仅增加编译时 8/16 选择、正常游戏参数和最终命令日志，原 argc、job-test 以及父进程/job 生命周期保持一致。两个产物均以 `-O2 -Wall -Wextra -Werror` 编译通过；源码差异、完整命令和哈希已保存。正式 helper、运行库和游戏 boot.config 未修改。

启动脚本统一选择已安装正式 r3、同一个测试 prefix，关闭额外诊断与 MoltenVK 聚合帧日志。启动前 cache 文件在偏移 48 处含 presentdiag UUID，首次切回 r3 后必须预热，不能把冷缓存阶段计入 A 组。

用户确认可以继续战斗后，已执行 `launch-workers16.sh 16-a`。游戏 PID 4075 的实际 ntdll 与 MoltenVK 均来自已安装正式 r3；预热前 1 秒线程快照确认 Job.Worker 0–15 共 16 个、后台 2 个、CrossFrame 4 个。登录阶段确实提示旧 PSO header 不兼容并重建着色器缓存，随后进入场景加载。该线程快照仅验证参数与线程池，不属于战斗性能数据。

用户确认完成一轮热身后，16-a 于 15:37:35–15:39:05 完成约 90 秒轻量采集，逐帧指标随后自动关闭。全段 Metal session FPS 为 59.35，呈现间隔 P95/P99 为 25.00/33.32 ms，超过 33.34/50/100 ms 分别为 49/9/3 次。三次超过 100 ms 的间隔始于第 1.38/30.46/77.69 秒，分别为 370.06/114.57/257.48 ms。用户随后回忆“不清楚，应该只有最后属于结算，前面都在战斗”，因此保留前两次为战斗，暂以第 77 秒为结算前近似边界。前 77 秒呈现 4557 帧，约 59.18 FPS，P95/P99 为 25.00/33.32 ms，超过 50/100 ms 共 8/2 次，最长 370.06 ms。该分界来自粗略回忆，不是逐帧确认；全段仍保留。用户“打完了”的消息处理时间已晚于采样窗口，不能据此确定窗口内的结算时刻。

该窗口 drawable 关联 GPU 平均 11.08 ms、P95/P99 为 19.17/30.85 ms，但高值不能直接当作当前帧的渲染耗时。最大 On-GPU 记录为 223.95 ms、关联 24 个 command buffer，其 GPU 包围区间达 1118.98 ms，起点比该 drawable 的 CPU 开始早约 1103 ms，而对应上屏间隔仅 14.32 ms。三个秒桶的关联 GPU 均值为 26.05/27.79/24.14 ms，同桶仍呈现 61/61/62 帧；解析器是按上屏时间归桶，不是按同期 GPU 执行区间归桶。58 条超过 30 ms 的记录均关联至少 4 个 command buffer，且相邻 drawable 的关联 GPU 区间明显重叠。原始数据没有逐 command buffer 标识，未证明重复计账或归集原因，不能据此认定逐帧 GPU 超预算。系统 GPU 利用率均值约 77%、峰值 99%，也不支持“GPU 始终有余量”。

进程累计 CPU 为约 4.12 核，读取约 284 MiB，swap 增量为 0。采样内无新增 Player 日志和匹配的错误事件；本组关闭了 MoltenVK 聚合统计，因此没有“着色器编译计数未增长”的证据。原始数据、分析、阶段注释与图保存在 `worker-experiment/16-a/capture/`。用户确认正常退出，且游戏/helper/probe 进程均已消失后，启动了 8-worker 组。PID 20818 的预热前线程快照确认 Job.Worker 0–7 共 8 个、后台仍为 2 个、CrossFrame 仍为 4 个，实际 ntdll 与 MoltenVK 均来自正式 r3。

8-a 在一轮热身后于 15:47:32–15:49:02 完成约 90 秒采集。全段 session FPS 为 58.80，超过 50/100 ms 共 5/1 次，最长 208.33 ms。用户明确确认第 47 秒和第 67 秒附近的连续掉帧都仍在战斗；“打完了”的主机记录在约第 73.38 秒，属于结束后的报告时间，不能作为精确结算边界。每组保留完整数据，并额外比较相同的前 70 秒，包含上述战斗停顿及 16-a 开头的 370 ms 停顿：

| 前 70 秒指标 | 16-worker A | 8-worker A |
| --- | ---: | ---: |
| 呈现帧数 / 秒 | 59.17 | 58.49 |
| 呈现间隔 P95 / P99（ms） | 25.00 / 33.46 | 24.80 / 33.33 |
| 超过 50 / 100 ms | 8 / 2 | 5 / 1 |
| 低于 58 FPS 的整秒桶数 | 6 | 14 |
| 低于 50 FPS 的整秒桶数 | 1 | 3 |

8-worker 的孤立大间隔较少，但持续降帧更多，没有达到稳 60。两场动作不同，未完成回切复测，因此不能把差异全部归于 worker 数量。当前证据足以决定不采用 8-worker，不足以宣称 8-worker 必然更慢或 16-worker 已最优。为避免继续要求用户重复战斗，本轮省略 16-b。两组均正常退出，正式 helper、运行库、boot.config 与默认 worker 策略未修改；`Runtime/current` 仍为正式 r3。

8-a 的 208.33 ms 战斗停顿两侧，关联 drawable 的 GPU 工作分别约 9.98/10.17 ms，两段关联 GPU 区间相隔约 202.06 ms，CPU 区间相隔约 206.56 ms。这表明缺失的时间不在这两段已关联的渲染工作内；它不证明整个 GPU 空闲，也不能区分主线程任务、作业依赖、调度或其它未关联工作。另一个 66.67 ms 间隔的后续 drawable CPU 区间达 48.49 ms，不能把所有停顿简化成同一种等待。

第 62–67 秒附近有磁盘读取突发，而第 47–49 秒的连续掉帧附近读取很少。CPU/I/O 只按约一秒采样，无法把某个读取请求与长帧严格对应；没有证据统一归因为磁盘。两组 swap 增量均为 0，采样内无新增 Player 事件或匹配的错误，着色器统计均未开启。可重现的离线比较及逐事件关联保存在 `worker-experiment/compare-captures.py` 和 `comparison.json`；不将减少的累计 CPU 或读取量换算成性能收益。

不直接扩大战斗 System Trace：3 秒工具验证已经产生约 179 万行，调用栈导出曾失败，扰动未排除。先用低扰动对照确认方向，再决定是否需要同窗口的更细线程诊断。

## 保存追踪的离线检查

对 8-a 原始 `.atrc` 去掉 PID 条件重新运行 `metalperftrace overview --json --json-include-timeline --include-state-transitions`，结果仍只有 PID 20818、5307 个 drawable，States 为空。这不能证明系统没有其它 GPU 工作，只表明该 overview 没有提供它们。

同一原始文件已通过 `xcrun xctrace import` 成功离线导入，再用 `xctrace export --toc` 与各表的 XPath 导出 XML。没有启动游戏或新建采集。检查结果如下：

| 导出内容 | 记录数 | 能提供的证据 |
| --- | ---: | --- |
| `metal-perf-overview-layer-per-frame-metric` | 58366 | 已关联 drawable 的逐帧指标 |
| `os-signpost` | 11151 | 均属 `com.apple.FramePacing` 子系统，归于 Wine 进程，无调用栈 |
| `time-profile` | 0 | 没有同期 CPU 样本 |
| `metal-perf-overview-gpu-state-metric` | 0 | 没有该表的 GPU 状态记录 |
| `metal-perf-overview-extended-system-metric` | 0 | 没有该表的系统状态记录 |
| `ktrace trace -R` 的输出 | 0 个非空行 | 未读出 kernel trace 事件 |

Instruments 随表导出的指标说明将 CPU 起点定义为首次创建 command buffer 或取得 drawable，两者取先发生者；GPU 指标也仅覆盖与 drawable 关联的 command buffer。因此前述约 206.56 ms 的 CPU 区间间隙并不是已经测得的 Unity 主线程等待，更不能从这份导出反推出具体 Job 或 Wine 信号量。208 ms 停顿两侧的 `nextDrawable` 等待各约 0.018 ms，也没有把这段缺口解释为 drawable 池等待。

该离线检查没有找到可补齐缺口的逐 command buffer 身份、线程运行/等待事件或调用栈。下一项有意义的证据应来自正常游玩时同一长帧窗口的线程运行与阻塞信息；当前不据旧窗口的样本改动运行库，也不再要求用户重复战斗。原始追踪、导入包、XML、去过滤的 JSON、引用解析检查脚本与 `coverage.json` 均保存在 `worker-experiment/8-a/capture/offline-trace/`。

补充检查发现，8-a 第 80–90 秒出现 199 对约 25→8.333 ms 的呈现间隔，前 70 秒仅有 11 对；16-a 两窗口分别只有 4 对和 1 对。规律性交替主要集中在用户报告已打完后的尾段，不能据此解释战斗中的 208 ms 停顿。8-a 尾段配对帧的关联 GPU 工作中位数为 3.137 ms，Wait-for-Glass 为 18.190 ms；这不是输入延迟，也不能单凭它认定合成器错过了可用的显示时刻。

`FramePacing` 是 Apple 子系统名称；实际事件名主要为 `OnGlassDrawableInterval`，包含每帧 Begin/End。格式记录 CAMetalLayer 关联指标，没有 HG 定时器调用或实战限帧分支的证据。120 Hz 比较网格在前 70 秒仅匹配 16-a 的 11.08%、8-a 的 34.49% 间隔，不能用固定刷新周期解释整个战斗窗口。方法、来源边界及原始对照见 `build/endfield-combat-60/unity-sync-research/worker-experiment/cadence-review.md`。

另对 13:15:42.853–13:15:54.172 的旧 CPU 追踪核对了 Wine dispatcher 之前的精确 native 返回地址。60397 行中，6888 行包含 `msync_wait_objs → msync_wait_multiple` 调用点，其中 LPET 6869 行、Timer Fired 19 行。Sync Present Thread 占 1260 行，另有 LuaMultithreadingGC、MemoryPackWorker、浏览器及未命名线程。部分栈同时匹配单对象 API 返回点，与 alertable single 进入复杂等待相容；不能据此识别 timer 句柄。

这些行是采样栈命中，不是调用次数、耗时或 ACK 忙等证据。旧窗口场景未确认，与上述战斗长帧不同期；保存了映像路径和装载基址，但没有采集时 UUID，地址归属仍以映像匹配为条件。只统计 dispatcher 之前可核对的地址，也不能用其它路径零命中证明它们未被使用。该追踪只补充“游戏进程中存在复杂等待”的证据，不改变已见任务等待走直接单对象路径的结论。复现脚本、反汇编和原始输入摘要见 `build/endfield-combat-60/unity-sync-research/existing-trace-sync-coverage/`。

### 分配器竞争目前只是待证解释

[Sebastian Schöner 的 VFX 调查](https://blog.s-schoener.com/2025-01-21-unity-vfx-graph-multithread/)在另一个定制 Unity 2022.3 项目中发现，更多 worker 会放大原生持久分配器的锁竞争。这说明等待 job 可能是下游资源争用的结果，不能只凭等待栈认定调度器本身低效；也不能把那个项目的原因套到终末地。

已检查保存的完整战斗会话 Player 日志和当前测试 prefix 的 Player.log，两者均未包含所查的 allocator、容量溢出、峰值用量或 VFXBatch 诊断标记。没有日志不等于没有竞争，只表示当前无法据此判断堆容量或锁耗时。[Unity 2021.3 官方文档](https://docs.unity3d.com/2021.3/Documentation/Manual/memory-allocator-customization.html)虽提供 `memorysetup` 参数，当前没有调整依据，不增大临时分配区或主堆。精确输入摘要和检索结果保存在 `allocator-log-coverage.json`，由同目录 `collect-allocator-evidence.py` 生成。

## HG 帧率控制与宿主定时器

[Unity 2021.3 文档](https://docs.unity3d.com/2021.3/Documentation/ScriptReference/Application-targetFrameRate.html)指出，桌面端的软件限帧可能产生细小抖动。不过，不能只凭文档把当前卡顿归因于普通 Sleep。本地 HG 定制代码存在更具体的 PlayerLoop 帧时间控制路径：

- `enable-hg-framepacing` 与 `enable-dlss-framepacing-fpscaps` 都有默认 true 的注册及实际读取代码；HG flag 确实改变 `vkQueuePresentKHR` 前的控制流，且多处还控制等待耗时统计。未证明本次的最终有效值，不能把关闭该键视为单纯取消限帧。
- `0x1801A00E7` 或 `0x1801A00F3 → 0x180E5CE80 → 0x1800546F0` 可进入 TLS 缓存的 `CreateWaitableTimerExW(flags=2)` 路径。`0x1800547E0` 设置相对到期时间 `5000 − trunc(seconds × 10⁷)`，提前约 0.5 ms，用 `WaitForSingleObjectEx(INFINITE, TRUE)` 等待，再由调用者读 QPC 并以 `pause` 自旋补到目标。完整入口连到了 PlayerLoop 层的 HG 帧时间对象，尚未证明此次战斗每帧选中它，也不能直接命名为渲染线程等待。
- Unity 本身已静态可见地调用 `timeBeginPeriod(1)`。正式 Wine 的同名实现仅检查参数后返回成功，`NtSetTimerResolution` 也没有调整宿主计时器。再由 launcher 请求一次 1 ms 或 0.5 ms 没有已确认的新作用。

调用点、函数指针解析、常数与 DLL 摘要保存在 `frame-pacing-static/review.md` 及相邻反汇编。该证据不依赖 Unity 2020.2 deltaTime 博客最初未包含 Windows Vulkan 的支持列表。

补充的 `frame-pacing-reachability/reachability.md` 将 `0x180C99550` 回调连到 HG 状态检查、mode=1 和实例 `+0x118 != 0` 分支，再进入上述实现；配对的 mode=0 回调已找到默认 PlayerLoop 的登记引用。两种模式尚无可靠线程命名。`Application::get_targetFrameRate` 和 setter 在并列名称/函数数组中对应 index 339/340：setter 写实例 `+0x20`，处理后的有效值在 `+0x10`，其倒数参与 deadline。尚未完整连接两数组的注册循环，也没有本次实战目标值或线程 ID。

展开 cold block 后，timer 调用条件比局部窗口更宽：令 `B = HG && DLSS_caps`，配置稳定时，跳过本次 timer 调用的条件为 `!B && instance[+0x89]`。因此不能说必须同时打开 HG 和 DLSS caps 才使用定时器。`+0x89` 来自另一对象的状态字节，尚未可靠命名；不猜为 VSync、焦点或录制状态。即使到达调用点，也只有未来 deadline 的余量超过约 0.5 ms 才设置 timer，较短余量只执行尾部自旋。静态连接提高了候选与引擎限帧机制的相关性，仍不等于实战执行证据。

正式 Wine `kernelbase/sync.c:871–882` 在创建 waitable timer 时只使用 manual-reset 位，未传递 HIGH_RESOLUTION 标记。`NtSetTimer` 每次向 wineserver 发送请求；相对截止时间使用 server 的缓存单调时钟。到期后，alertable 等待还涉及内部 msync 事件、Mach 通知及服务线程唤醒。正常 kqueue 主循环给 `kevent` 传 `timespec`，源码中为 poll 计算的毫秒向上取整不用于这条路径。不能仅凭 HIGH_RESOLUTION 被忽略便断言精度不足，故进行了真实组件测量。

### 正式 r3 的独立 Win32 测量

2026-10-24 16:27:24–16:27:57，在新 prefix `/tmp/gryph-frame-timer-20261024/prefix` 使用未修改的正式 r3。程序复用真实 timer，比较普通/高精度标记、提前 0.5 ms 后自旋，以及 nonalertable 机制对照；四种请求时长，每种模式 96 次，分两遍正反顺序，各块预热 8 次，计时块内不输出日志。总计 1536 条记录，所有 API 返回与数量检查通过，进程退出 0；源码、产物、probe 和运行库摘要前后一致，日志确认 msync 启动。

模仿上述 HG 提前唤醒加自旋策略的结果如下。迟到从 Set 调用前的 QPC 起点计算，包含设定、等待和自旋，不只是 Wait 函数本身。

| 目标时长 | timer 返回已晚于目标 | 完整等待迟到中位数 / P95 |
| --- | ---: | ---: |
| 1 ms | 0 / 96 | 0.000 / 0.0001 ms |
| 3 ms | 0 / 96 | 0.000 / 0.000 ms |
| 8.3333 ms | 83 / 96 | 0.573 / 0.646 ms |
| 16.6667 ms | 79 / 96 | 0.416 / 0.476 ms |

两遍分别保留，8.3333 ms 的迟到次数为 42/48、41/48，16.6667 ms 为 40/48、39/48。普通与高精度 exact 模式接近，符合源码没有区分标记的事实。nonalertable 对照没有稳定消除迟到，且存在一次 10.37 ms 离群；因此不把 alertable 改为 nonalertable，也不删除 APC 语义。该空载组件测量没有游戏或渲染负载，不能换算 FPS、端到端输入延迟，不能解释 208 ms 战斗停顿。

### 原生 kqueue 机制对照

进一步用本机 x86-64 原生程序比较 `kevent` 超时、普通 `EVFILT_TIMER` 与 `NOTE_CRITICAL | NOTE_LEEWAY` 且 leeway=0 的 timer。每项仍为两遍正反顺序、96 次，共 1152 条；最终程序退出 0。以下为同一原生程序内部的迟到统计，不与 Wine 跨进程结果直接相减。

| 请求时长 | kevent 超时中位数 / P95 | 严格 timer 中位数 / P95 |
| --- | ---: | ---: |
| 1 ms | 0.258 / 0.272 ms | 0.024 / 0.052 ms |
| 3 ms | 0.763 / 0.785 ms | 0.025 / 0.162 ms |
| 8.3333 ms | 2.009 / 2.030 ms | 0.030 / 0.054 ms |
| 16.6667 ms | 2.014 / 2.042 ms | 0.029 / 0.069 ms |

严格 timer 仍有最大约 0.75–1.54 ms 的离群，不能保证硬截止时间。结果支持研究宿主定时器的合并/延后唤醒，而非只改游戏 worker 数。Apple 的本地 `kevent(2)` 文档说明 NOTE_CRITICAL 用于更严格遵循合并容差；[XNU 的实现](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/kern/kern_event.c)也提供对应 timer 路径。当前公开源码不等于本机 macOS 27 的完整内核版本。

原生程序最初两次因错误地要求相对 EV_ONESHOT 的 expiration count 必须等于 1 而停止，未产生可分析数据。核对 XNU `filt_timerprocess` 后改为检查正数并保存计数：它先计算经过的周期数，再按 EV_ONESHOT 决定是否重设，迟到可报告大于 1。没有删去离群或把失败样本当成功。全部原始数据、验证、摘要和编译命令见 `timer-cost-run/`；源程序为 `timer-cost.c` 与 `kqueue-timer-cost.c`。

### 隔离 wineserver 候选

已在独立源码和对象目录完成 `finewine-26.3-1.2.5-r3-kqueue-timer2`，仅替换隔离 stage 内的 wineserver，更新 manifest 并验证完整文件摘要及严格签名。正式 r3、`Runtime/current`、游戏参数和配置均未改动。候选默认关闭，只有 `FINEWINE_KQUEUE_PRECISE_TIMEOUT=1` 才启用；补丁保存在 [0007-wineserver-precise-kqueue-experiment.patch](../patches/diagnostics/0007-wineserver-precise-kqueue-experiment.patch)，不在正式构建自动应用目录中。

启用后，server 的 kqueue 从首次 FD 登记起全部使用 `kevent64`，避免与 legacy `kevent` 混用同一队列。等待下一次截止时间使用一个 `EVFILT_TIMER`，组合相对纳秒、`NOTE_CRITICAL`、零 leeway 与 `NOTE_MACH_CONTINUOUS_TIME`。后者匹配 Wine server 的 continuous 时钟。文件事件原语义和 Windows timer/APC/msync 状态机保持原实现；零/无限等待会删除旧 timer，到期事件先从 FD 批次中过滤。删除逐 filter 处理，允许已删除项的 ENOENT；其它错误明确返回。没有关闭 alertable、修改线程优先级或增加新的忙等。

独立 macOS 程序直接包含候选 helper，13 项真实 OS 检查通过，包括 READ/WRITE/EOF、启用禁用、FD 复用、128 FD 满批、timer/FD 同批、原截止时间下的持续 FD 就绪、重设、有限/零/无限切换、真实 SIGUSR1 中断和错误处理。Wine 开关两组均通过普通/高精度 timer 的一次、周期、取消、重设、manual/auto reset、APC setter 线程归属，以及真实命名管道、事件与 timer 混合 WaitAny/WaitAll。完整 Wine 程序退出 0，日志分别确认开关状态和 msync。没有模拟系统调用或注入伪造结果；没有测试系统睡眠、资源耗尽或长时间游戏。

### 候选开关的独立计时结果

16:46:56–16:49:00，按关闭 A、开启 A、开启 B、关闭 B 的顺序运行同一已签名候选和未修改的 `timer-cost.exe`。每次又包含正反两遍 case 顺序，共 6144 条，单一时长/模式/开关状态 192 条。每次运行都核对 probe、Windows 程序、候选源码、运行库和 `current`，摘要未变；没有并行游戏、构建或线程采样，保留正常系统后台活动。

下表仍为 HG 式“提前 0.5 ms 等待，再自旋到目标”的组件测量。迟到取完整等待结束点；每格为中位数 / P95，单位 ms。

| 目标时长 | 候选关闭 | 候选开启 | timer 返回已晚于目标，关闭 → 开启 |
| --- | ---: | ---: | ---: |
| 1 ms | 0.0000 / 0.0002 | 0.0000 / 0.0001 | 0/192 → 2/192 |
| 3 ms | 0.0000 / 0.0068 | 0.0000 / 0.0051 | 4/192 → 5/192 |
| 8.3333 ms | 0.5844 / 0.6758 | 0.0000 / 0.0052 | 168/192 → 3/192 |
| 16.6667 ms | 0.4279 / 0.5216 | 0.0000 / 0.0002 | 138/192 → 1/192 |

8.3333 ms 条件的完整等待 P99 从 0.8047 降至 0.3963 ms，但最大值从 0.9578 增至 1.5044 ms；1/3 ms 条件的稀少离群也没有改善。因此结论是常见等待误差显著缩小，不能宣称消除所有长尾。highres exact 条件（不提前、不自旋）的 8.3333 ms 迟到中位数 / P95 从 1.0789/1.1831 降至 0.1280/0.3426 ms，说明收益并非仅由最终自旋隐藏等待误差。

HG 式 8.3333/16.6667 ms 等待中的自旋中位数从 0 增至 0.365/0.400 ms：候选及时唤醒后，程序已有的自旋段开始正常补足目标时间。这是 CPU 使用方面的取舍，不能把等待误差减少直接称为输入延迟降低。候选也会精确处理约 16 ms 的 server 共享数据维护期限，影响范围不限于 HIGH_RESOLUTION timer。

另用真实 Windows `Sleep(20000)` 保持独立会话，按可执行文件真实路径定位 wineserver，在 READY 后采约 12 秒的内核累计计数。关闭/开启的 CPU 时间分别为 12.09/14.84 ms，约占一个核心的 0.101%/0.124%；interrupt wakeups 约为 59.4/61.3 次每秒，pagein 均为 0。仅各一个短样本，未测能耗、整机唤醒或游戏中的 CPU 开销；不据此承诺功耗不增加。

CPU 计数单位经过单独核实：[XNU 的赋值链](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/kern/task.c#L6387)使用 Mach 时间，本机 timebase 为 125/3。真实约 100 ms CPU 循环中，Mach 换算得到 99.995 ms，独立 `CLOCK_PROCESS_CPUTIME_ID` 得到 100.006 ms。初始摘要误按纳秒计算的派生字段已据此纠正，原始快照和增量保留。第一次空闲采集未正确定位 PID，没有产生对比数据；最终两组通过 `proc_pidpath` 精确匹配，均正常退出。数据见 `bench/idle-comparison.json`。

该结果已经覆盖真实 Win32 → wineserver → msync 唤醒链，但没有渲染负载，也未证明游戏当时实际进入这个 pacing 分支。它不解释 208 ms 战斗间隙，不构成 1080p TAAU 全高稳 60 的验收。当前不自动安装、激活或要求用户再打副本。

完整证据位于 `build/wine-kqueue-timer-experiment/`：`validation/kqueue-precise-review.md`、`windows-validation/`、`runs/timer2/stage-verification.json`、`bench/runs/` 与 `bench/comparison.json`。旧 timer1 stage 保留为重编前快照，没有参与上述 Wine 测量。

独立范围审查确认，全 server 精确唤醒是当前的机制对照，并非实现局部 waitable timer 精度的必要条件。若后续缩小范围，应独立维护最早精确期限，让其它 server timeout 和共享数据维护继续合并；不能只看全局最早任务是否精确，否则更早的普通 timeout 被宿主延后时仍可能跨过后续精确期限。真正仅处理 HIGH_RESOLUTION 还需打通目前已丢弃的创建标志及对象属性，不能用客户端 HANDLE 表猜测。当前没有据此再扩大候选，也没有改变 timer2 的实现；设计边界与既有 server 时钟快照、批次处理延迟见 `build/wine-kqueue-timer-experiment/review/scope.md`。

## 目前不采用的常见建议

- 强制 `-force-gfx-jobs native`：2021.3 [官方文档](https://docs.unity3d.com/cn/2021.3/ScriptReference/Rendering.RenderingThreadingMode.NativeGraphicsJobs.html)将试验入口限定于部分平台的 Development 构建；当前没有终末地 Release 支持证据。
- 设置 `maxQueuedFrames=1`：2021.3 [官方文档](https://docs.unity3d.com/2021.3/Documentation/ScriptReference/QualitySettings-maxQueuedFrames.html)明确仅实现于 D3D11/D3D12，其它图形 API 忽略。不能套用新版本的 Vulkan 支持。
- 把 `gc-max-time-slice=3` 当所有 GC/资源清理的上限：完整 Player 日志虽有 200–311 ms 的资产卸载记录，但它们已经出现在采样前日志，不是本轮战斗新增。管理堆的增量 GC 切片不能约束所有原生资产扫描。
- 任意增加异步上传预算：2021.3 [资源加载说明](https://docs.unity3d.com/2021.3/Documentation/Manual/LoadingTextureandMeshData.html)要求先确认资源是否符合异步路径及实际 marker。当前未证明上传耗时，也没有已确认的玩家命令行入口。
- 继续修改 present 完成语义：本轮没有单次长等待或 grace 触发证据，不跳过依赖，不提前报告完成。

以上是可验证的优化方向与当前证据边界，尚未满足稳定 60 FPS 或端到端输入延迟验收。
