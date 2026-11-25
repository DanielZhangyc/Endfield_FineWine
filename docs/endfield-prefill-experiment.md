# 终末地命令编码预填充实验

2026-10-24，目标为 1920×1080、全高、120 FPS 和低输入延迟。正式运行环境仍为 `finewine-26.3-1.2.5-r3`；实验通过 Gryph 的 `internal/wine/probe` 和独立 prefix 运行，不切换 `Runtime/current`。

本轮结论：预编码开启组首轮 63.40 FPS，关闭组 55.63 FPS，但开启组交错复测在场景加载时发生 `0xc0000005` 访问冲突。尚无稳定性能收益或低输入延迟的证明，候选未采用，恢复正式 r3 默认路径。120 FPS 目标未达成。

## 当前基线

Apple M5 Pro（18 核 CPU、20 核 GPU）、48 GB，接电。用户确认图形设置后，在工厂固定机位采集。正式会话为 `20261024-012105-3170648516`，游戏 PID 61626；下表为本地时间 01:25:19.884–01:25:49.885 的 Metal 窗口。

| 指标 | 结果 |
| --- | ---: |
| 呈现帧数／帧率 | 1,742／58.06 FPS |
| 上屏间隔 P50／P95 | 16.67／27.44 ms |
| 最大上屏间隔 | 45.22 ms |
| drawable 关联 GPU 执行均值 | 11.11 ms |
| drawable 关联 CPU 区间均值 | 7.89 ms |
| GPU 完成至 completion 均值 | 17.68 ms |
| nextDrawable 等待均值 | 0.014 ms |

35 秒资源窗口包含该帧窗口：进程 CPU 均值 543.00%（100%=一核），physical footprint 约 12.48 GB，进程读取约 2.72 MB。资源窗口与帧窗口不同，不直接换算精确的每帧 CPU 成本。CPU、GPU 和呈现阶段可重叠，不能相加为帧周期；这些指标也不等于输入到画面的端到端延迟。

输出 swapchain 为 3024×1964。Unity 的 [FullScreenWindow](https://docs.unity3d.com/2021.3/Documentation/ScriptReference/FullScreenMode.FullScreenWindow.html) 可按指定内部尺寸渲染，再放大到原生全屏窗口，因此不能仅凭 swapchain 尺寸判断 1080p 设置失效或内部 3D 渲染量。内部 render target 尺寸本轮尚未捕获。

原始证据在 `/tmp/gryph-endfield-1080-20261024/factory-baseline-{frames,resources}.json` 和 `factory-baseline-metal/`。01:28 的独立 `sample`／`vmmap` 仅用于线程和模块取证，不包含在上述性能窗口；Wine/Rosetta 的深栈有重复展开，不能据此统计精确函数占比。

## 候选与正确性修复

补丁为 [`0003-moltenvk-prefill-experiment.patch`](../patches/diagnostics/0003-moltenvk-prefill-experiment.patch)，基于 MoltenVK v1.4.2 和已有生产补丁。`checkDeferredEncoding()` 只有在真实 `_prefilledMTLCmdBuffer` 存在时才编码、释放已记录命令。此前即使 secondary 或启用 UpdateAfterBind 的设备没有创建该对象，配置为 1 仍会进入这个分支，导致一次性命令丢失。

候选默认仍为 0。配置 1 试验把 Metal 编码从 `vkQueueSubmit()` 移到 `vkEndCommandBuffer()`，是否减轻终末地绘制线程的串行负担需要实际对照。它不能跳过 GPU 工作，也不修改呈现完成条件、同步对象或画质。原实现中未提交的预填充缓冲区在 reset 时仍可能提交，因此不能仅凭回读检查就默认启用。

仅 `FINEWINE_PREFILL_DIAGNOSTICS=1` 开启有限统计：实际 UpdateAfterBind 特性、设备资格、记录开始数、secondary／simultaneous 标记、创建／编码／提交数、未入队清理提交数。每设备最多 16 条过程汇总及创建／销毁记录；关闭时在原子操作前返回。计数不是联合原子快照，进度日志的诊断开销仍应与无诊断性能分开。

独立源码／构建目录为 `build/moltenvk-prefill-experiment/`，inactive stage 为 `build/standalone-runtime/stage/finewine-26.3-1.2.5-r3-prefill1`。Release x86_64 构建、补丁正反向应用、23 项运行环境校验和库签名检查通过。来源 diff、补丁和摘要保存在 stage 的 `share/licenses/moltenvk-prefill-experiment/`；正式源构建和安装未替换。

## 真实 GPU 验证

[`vulkan-prefill-readback.c`](../tests/vulkan-prefill-readback.c) 在独立临时 prefix 中使用 Apple M5 Pro，创建 128×128 RGBA8 图像，执行清屏、复制、同步及全部像素回读，期望 RGBA 为 64、128、191、255，容差 1。没有模拟 Vulkan 接口。

| 配置与场景 | 结果 |
| --- | --- |
| 候选，0／1 × one-time、secondary、simultaneous、实际启用 UAB | 8 轮全部通过 |
| 候选，默认／1，诊断关闭 | 2 轮通过，无诊断日志 |
| 正式 r3，1 × secondary、实际启用 UAB | 2 轮均真实回读失败，byte 0 为 0，期望 64，退出码 1 |

正常提交的 `reset_unsubmitted` 全为 0。正负对照确认资格保护修复有效；测试不覆盖渲染、实际并发重复提交、未提交 reset 的视觉副作用、swapchain、游戏性能或输入延迟。

详细结果保存在 `build/moltenvk-prefill-experiment/validation/summary.json` 和 `negative-summary.json`，包括真实运行环境、prefix、日志和退出码。

## 游戏实景与性能判断

测试 prefix 为 `/tmp/gryph-endfield-1080-20261024/prefix`，由游戏退出后的正式 prefix 克隆；只有副本升级至候选 ID。实际加载的 `ntdll.so`、`winevulkan.so` 和 `libMoltenVK.dylib` 均用 `lsof` 核对为候选 stage，启动参数保持 `-launcher_lang=zh-cn -force-vulkan -launcher_sub_channel=1`。两组使用同一候选库及 prefix，均开启有限 prefill 诊断。

开启预编码的首轮（PID 74157，本地 01:38:03.821–01:38:33.820）呈现 1,902 帧，63.40 FPS，上屏间隔 P50／P95／P99 为 15.80／26.48／31.64 ms，最大 58.32 ms。drawable 关联 GPU 执行均值 12.89 ms，CPU 区间均值 15.27 ms，GPU 完成至 completion 均值 15.06 ms，nextDrawable 等待均值 0.049 ms；呈现帧关联 Metal CB 共 5,751 个。35 秒资源窗口 CPU 均值 555.20%，physical footprint 约 12.54 GB，系统 GPU 利用率采样均值 88.58%。这些区间不是互斥阶段，不能相加，CPU 区间也不是独立编码计时。

这轮重启后的视角不同于最早的 58.06 FPS 正式基线，不能用二者计算优化收益。日志确认 `style=1 eligible=1`，7 项 UpdateAfterBind 和 partially-bound 均为 0；最后一条过程计数为 `begin=12288 created=encoded=submitted=12287 reset_unsubmitted=0`。计数包含启动和加载，且没有销毁汇总，不能据此证明退出期间没有未提交 reset。用户报告从游戏内正常退出，helper 实际记录 child exit 1、parent reaped，相关进程已消失；不记作 exit 0 验收。

关闭预编码的同库对照（PID 82972，本地 01:48:08.070–01:48:38.069）在用户确认恢复上一轮机位后采集，呈现 1,669 帧，55.63 FPS，上屏间隔 P50／P95／P99 为 16.67／30.65／33.33 ms，最大 48.06 ms；记录 4 个 skipped drawables，此计数不等同于引擎丢帧率。drawable 关联 GPU 执行均值 10.94 ms，CPU 区间均值 8.70 ms，GPU 完成至 completion 均值 16.52 ms，nextDrawable 等待均值 0.016 ms；呈现帧关联 Metal CB 为 3,338 个，即每呈现帧 2 个，开启组为约 3.02 个。

关闭组资源窗口为 01:47:59.629–01:48:34.631，与帧窗口部分重叠：CPU 均值 558.95%，physical footprint 约 12.49 GB，系统 GPU 利用率采样均值 73.36%。日志确认 `style=0 eligible=0` 且预填充创建／编码／提交计数全为 0。用户随后从游戏内退出；helper 记录 child exit 1、parent reaped，相关进程消失。退出前日志另有一次 `virtual_setup_exception nested exception on signal stack`，没有可归因的完整调用栈，不将这次退出作为稳定性通过。

第三轮重新开启预编码（PID 86544，同一候选和测试 prefix）在进入场景时退出，没有取得稳态性能窗口。Wine 记录 `call_seh_handlers invalid frame`、`Exception frame is not in stack limits`，helper 记录 child exit `3221225477 (0xc0000005)`，probe 退出 1；游戏 CrashSight 日志在本地 01:52:23 记录异常。最后一条 prefill 计数是 `begin=4096 created=encoded=submitted=4095 reset_unsubmitted=0`，不能排除后续路径问题。Player.log 只保留加载阶段信息，没有可用的访问冲突调用栈；目前不能将崩溃确定归因于预编码或资格修复。

因此首轮较高 FPS 和较短 P95 仅为观察值，不能发布为已验证优化。当前候选未通过游戏稳定性验证，预编码保持默认关闭。真实 GPU 回读仍证明资格判断修复有效，但不足以覆盖本次游戏加载崩溃。正式 `Runtime/current` 和正式 prefix marker 全程维持 r3；01:53:21 通过正式 `launch.Start` 路径重新启动，日志为 `~/Library/Logs/Gryph Launcher/endfield/20261024-015321-562211173/`。恢复会话 PID 89811 的实际 `ntdll.so` 和 `libMoltenVK.dylib` 均来自正式 r3；界面已确认重新进入工厂，恢复会话保持运行。这只证明本次进入场景成功，不是长时间稳定性验证。

原始 Metal trace、帧与资源 JSON、候选 Wine 日志及第三轮 Player.log 已保存在 `build/moltenvk-prefill-experiment/gameplay-20261024/`，不依赖临时 prefix 保留。

后续核对：恢复的正式 r3 会话在 02:01:37 记录 child exit 1，用户确认这次是主动退出。新增的真实纹理采样绘制回读在候选 prefill=1 的 one-time／secondary／simultaneous 三组各 256 轮通过，没有复现游戏崩溃；覆盖及证据见[资源诊断记录](moltenvk-resource-diagnostics.md)。这些结果仍不能证明预编码候选可用于正式游戏。

源码中 `checkDeferredEncoding()` 同步执行 `encoder.encode()`，没有新增 worker 或任务调度；默认路径在 `submit()` 做这份工作。若命令录制结束和提交仍位于同一绘制线程，它只是移动串行成本。每个预填充 Vulkan CB 独占 Metal CB，`MVKQueueCommandBufferSubmission::setActiveMTLCommandBuffer()` 切换时还可能提交旧 CB。因此应比较完整帧时间、关联 CB 数和实际线程分工，不以提交阶段统计下降单独判断收益。
