# 终末地资源表初始容量实验

2026-10-24。目标是在保持画质、提交、同步及资源失效规则不变的情况下，减少资源跟踪表的扩容开销。正式运行库仍为 r3，候选不安装、不激活。

## 依据和改动

资源诊断在真实工厂场景的三个完整区间中记录到：每个命令编码器均经历 8 次 rehash，最终保留节点峰值均落在 1,025–2,048，约 69 次 generation reset。详情见[资源诊断记录](moltenvk-resource-diagnostics.md)。启动阶段主要为 33–64 节点，不能代表工厂负载。

[`0005-moltenvk-resource-capacity-experiment.patch`](../patches/diagnostics/0005-moltenvk-resource-capacity-experiment.patch) 相对资源诊断候选仅改两行：`ResourceMap used{8}` 改为 `used{2048}`，对应诊断配置日志更新为 2048。generation、清理阈值、资源绑定、提交及预编码均不改变。小资源表也会提前分配更多桶，这是本实验的内存取舍；节点分配本身没有消除。

独立源码及构建在 `build/moltenvk-resource-capacity/`；inactive stage 为 `finewine-26.3-1.2.5-r3-capacity2048`。Release x86_64 构建、签名、runtime verify、补丁正反向检查通过；265 个 tracked 源文件中只有上述两行有差异，4 个依赖构建文件哈希一致。stage 公共文件只有库和 manifest 不同。签名后库 SHA256 为 `d2b7e5b29f458ce3b4acc4cf0d84df847395ddcb5642f3fa084d1330fc1201ba`。

## 真实 GPU 检查

复用 `vulkan-graphics-readback.exe`，新建私有 prefix，prefill 固定 0。诊断开启的 one-time 1,024 轮、secondary 256 轮、simultaneous 256 轮，以及诊断关闭的 one-time 256 轮均全部像素回读通过、退出 0。开启时配置日志确认 2048；1,024 轮统计 uses=inserts=1,024、rehashes=0；关闭时没有资源诊断输出。完整结果在 `build/moltenvk-resource-capacity/validation/summary.json`。

这些检查覆盖真实纹理采样绘制、descriptor 更新和命令复用，不覆盖游戏加载偶发失败或性能。原资源候选曾有一次加载崩溃，TRACE 复测又成功进入工厂；容量变化没有修复或解释该问题。

## 帧时间对照

对照使用同一个测试 prefix，预编码保持 0；两组均开启有限资源统计及每 600 帧的 MoltenVK 聚合统计，关闭 seh TRACE。只在构建和 GPU 回读检查结束后采样。`build/moltenvk-resource-capacity/capture-window.py` 保存 35 秒进程资源采样和末段约 30 秒 Metal 逐帧记录；两者时间窗分别保留，CPU／GPU／呈现区间不相加，也不作为输入到画面的端到端延迟。

原容量 8 对照（PID 27599）在关闭 TRACE 后再次于加载时退出，尚未开始性能采样。02:42:30 附近 Wine 线程 `07ec` 报告 `invalid frame 00000001F98ABC6C (00007FF000FD2000-00007FF0019D0000)`，随后 child exit `0xc0000005`。日志与 Player.log 保存于 `build/moltenvk-resource-capacity/gameplay/buckets8-a-failed/`。容量 2048 候选尚未运行游戏，不能把此次原容量失败归因于容量改动。

最小诊断版本的容量 8 组已在 10:09（UTC+8）取得完整窗口：30 秒内 2,095 帧，69.83 FPS，呈现间隔 P50/P95/P99 为 14.20/22.86/30.03 ms。drawable CPU 区间平均 7.00 ms、GPU 区间平均 10.49 ms；这些区间不能代替输入延迟。窗口期间保持工厂工业模式机位，右侧近处为白色圆柱，截图及原始记录在 `build/moltenvk-resource-capacity/gameplay/buckets8-a/`。与早前不同机位的数据不直接比较。

`metalperftrace overview` 即使传入 PID predicate，仍返回其他进程的空 Layers 记录。采样脚本现按 PID 精确选择进程，再要求只有一个 layer；本次从已经采完的原始 trace 重新汇总，没有重采或删帧。

容量 2048 对照使用 `finewine-26.3-1.2.5-r3-capacity2048-sehdiag1`，与容量 8 组保持同一个 PE ntdll，公共文件仅 MoltenVK 和 manifest 不同；组合 stage 的哈希、签名及 runtime 校验通过，见 `build/moltenvk-resource-capacity/combined-stage-verification.json`。尚无容量候选的帧率收益或稳定性结论，120 FPS 目标仍未达成。

该容量 2048 组合（PID 53070）已成功进入工厂，工厂完整统计区间的 rehashes 增量为 0。10:16:53–10:17:23（UTC+8）的窗口为 45.10 FPS，P95 39.22 ms，drawable CPU/GPU 平均 9.87/10.45 ms。但另一项 `S2A.ShBake` 在 10:16:35 启动并覆盖整个窗口，采样结束时仍占用约 147% CPU，不能据此认定容量改动造成收益或回退。原始记录保留于 `gameplay/buckets2048/`。

用户接受小幅视角误差，后续不再以微小俯仰差异要求反复调整。暂停后恢复工作时，确认上述后台构建和游戏进程均已结束；游戏日志为 child exit 1、parent reaped，未见非法展开帧，不单凭该退出码判定崩溃。现在用相同 stage 重新启动，干净窗口保存为 `buckets2048-clean`；采样脚本增加前后进程快照以记录并发负载。

## 最小失败诊断

[`0006-ntdll-invalid-frame-context.patch`](../patches/diagnostics/0006-ntdll-invalid-frame-context.patch) 只在 `call_seh_handlers` 原有非法展开帧分支追加诊断，输出原始异常代码／地址、有界前两个异常参数、原始 RIP/RSP/RBP、展开位置和展开后的寄存器。原日志、判断、异常标志及退出流程均不改变，正常路径没有新增日志或计数。

独立源码／构建为 `build/wine-seh-diagnostics/`，stage 为 `finewine-26.3-1.2.5-r3-sehdiag1`。仅重编 PE ntdll；相对资源诊断 stage 只替换 `lib/wine/x86_64-windows/ntdll.dll` 和 manifest，导出名及 ordinal 一致，构建与 runtime verify 通过。MoltenVK 保持资源候选原库，初始容量仍为 8，不包含容量 2048 实验。

PID 36333 通过 probe 启动，实际 ntdll.dll、ntdll.so 和 MoltenVK 路径经 lsof 核对均为该 stage。使用错误日志、PID／时间戳与模块加载日志，没有 seh TRACE。解锁后已通过截图确认进入工厂，取得上述帧时间窗口；完整日志未见非法展开帧。代理打开返回登录页确认后，用户完成退出，并明确表示是主动退出；记录 child exit 1、parent reaped，不能把该退出码视作崩溃。完整 Wine、Player.log 及 vmmap 已归档到 `gameplay/buckets8-a/`。本次加载成功不构成偶发失败已修复的证据。正式安装与 `Runtime/current` 保持 r3。
