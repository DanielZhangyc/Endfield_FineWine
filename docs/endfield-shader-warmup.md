# 终末地 Vulkan 场景切换与预热

2026-10-22，独立运行环境 `finewine-26.3-1.2.5-r3`、游戏显示版本 `CN_WIN_REL_1.6.3_C10781849_E10704668`、PID 21107。用户确认从悬崖进入舰船剧情时明显卡顿。该会话使用正式发布的补丁版 MoltenVK，probe 开启性能统计，每 600 帧打印一次；没有清空缓存、降低画质或修改游戏代码。

## 已捕获的编译停顿

以下为本地时间 UTC+08。MoltenVK 报告使用 `mach_absolute_time()`，以采集时的系统单调时钟与 UTC 差值对齐；区间来自相邻累计报告，不能精确到其中某一帧。

| 区间 | 新增编译 | 区间内新增耗时 | 单次最大墙钟耗时 |
| --- | --- | --- | --- |
| 10:55:19–10:55:30 | 26 个 Metal PSO | 约 193 ms | 169.243 ms，之前最大 1.882 ms |
| 10:55:42–10:55:54 | 2 个 MSL library | 约 81 ms | 79.514 ms，之前最大 10.023 ms |
| 11:00:12–11:00:19 | 2 个 MSL library | 约 128 ms | 89.510 ms |

首个区间内 Metal 的一秒聚合记录包含约 358 ms、475 ms 的显示间隔；后续区间也有超过 100 ms 的间隔。编译是已观察到的卡顿来源之一，但不能把完整显示停顿都归于编译：其余资源加载、线程等待、场景变更以及调度尚未分解。编译统计是调用的墙钟时间，也不是纯 CPU 时间。

后台完整 `.text` 静态分析从 10:56:07.873 开始，10:56:45.456 仍运行，10:57:02.346 前已结束，峰值约一核和 5 GiB RSS；它不与上述前两个区间重叠。较早的轻量 PE/xref 分析覆盖 10:55:33 至最迟 10:55:44.926，可能与第二个区间前端重叠，第二段不能描述为完全无干扰。

累计均值仅保留三位小数，区间总耗时通过 `mean₂ × count₂ − mean₁ × count₁` 估计，不能把小差值当成高精度计时。代码／帧证据位于私有目录 `/tmp/gryph-endfield-encoding-20261022-1036/`：`compile-history.json`、`transition-context.log`、`transition-context-frames.json` 和 `transition-context-metal/`。逐帧与 shader compiler signpost 在采集后已关闭。

## 游戏自身的预热与持久化

只读逆向识别到 Hypergryph 定制 Unity `2021.3.34f5`，分支标记 `Unity_Release_v1d6.2026.09.28.10704668`。本次启动日志确认 `enablePsoWarmup=1`、`enablePsoRecord=0`、`enablePsoCacheWriteLock=1`、`enableComputeShaderPso=1`、`enableSkipSave=0`。

UnityPlayer.dll 的原生调用链读取 `vulkan_pso_cache.bin`，将内容作为 `VkPipelineCacheCreateInfo` 的初始数据调用 `vkCreatePipelineCache`；缓存句柄保存在对象 `+0x18`。保存路径调用 `vkGetPipelineCacheData`，检查头部和大小后写盘。关键静态 VA 为 `0x1803b9d10`、`0x1803b90c0`、`0x1813ec098`。这些是本版本二进制的地址，不作为跨版本挂钩接口。

`vkMergePipelineCaches` 仅观察到解析和清零，没有在完整 `.text` 中找到读取／调用其函数槽的指令。不能排除未恢复的间接调用，但当前确认的持久化流程使用单缓存重建，因此 MoltenVK 的 recipe merge 缺口没有被认定为本次问题。

游戏元数据存在 `ShaderWarmupManager.WarmupShadersLogin`、`WarmupShadersDownloading`、`WarmupShadersScene`、时间限制／后台预热方法，以及 `s_warmupTimeLimitPC` 等预算字段；只证明设计存在，尚未恢复实际场景调用和预算值。不能直接把这些名字当成可修改的命令行参数。

使用 [EndfieldStudio](https://github.com/EIHRTeam/EndfieldStudio) 的成熟 VFS、资源清单和 Unity 解析器，精确定位并只读提取了 `Assets/Beyond/InitialAssets/Settings/ShaderWarmupSettings.json`。实际文件 136 字节，只包含一条旧 Android Vulkan 驱动的 `jobcompile` 禁用规则，没有 Windows／MoltenVK 规则或 PC 预算。远程配置覆盖和运行时最终值仍未确认。提取文件 SHA-256 为 `02a68906d63da2d0b6a8bf9530b3a4dead69b87fb7c37495496422745f35da75`，完整静态依据在 `/tmp/gryph-unity-shadercache-research/report.md`。

## 运行环境侧的边界

FineWine 已在载入 Vulkan pipeline cache 时后台回放已记录 PSO，再编译其余已缓存 libraries。实际日志读入 9,343 条 MSL 记录，首次场景阶段只发生 2 次 SPIR-V→MSL 转换，说明旧缓存确实在复用。回放直接创建并释放 Metal PSO，不保留供随后 Vulkan pipeline 直接取用的 PSO 对象；该回放路径不计入普通 `pipelineCompile` 计数。

全新变体、尚未完成预热的 library、缺失的 specialization 或 Metal PSO 仍可能同步等待编译。即使底层调用 Metal 的异步编译 API，MoltenVK 随后也会等待结果；不能只加一个“异步”开关就跳过这个依赖。

当前没有放宽 descriptor 等价检查、清除缓存、强改 Unity 远程配置或启用未经验证的启动参数。[Unity 2021.3 文档](https://docs.unity3d.com/2021.3/Documentation/ScriptReference/ShaderVariantCollection.WarmUp.html)也明确指出，Vulkan 下预热时使用的顶点布局或渲染目标状态不同，仍可能留下运行时编译，并增加无用工作和显存占用。

独立 MoltenVK 诊断候选把超过 20 ms 的前台 PSO 与完整 recipe、加载时是否已有该条目、预热开始／完成状态关联。只有区分“缓存未覆盖”“仍在预热”和“回放成功但未复用”后，才选择具体的运行环境修改。当前没有宣称场景切换卡顿已修复。

## PSO 诊断候选与运行记录

补丁 [`0002-moltenvk-pso-cache-coverage.patch`](../patches/diagnostics/0002-moltenvk-pso-cache-coverage.patch) 基于 MoltenVK v1.4.2 和 `patches/moltenvk/0001–0007`，没有加入呈现诊断补丁 `0001`。仅在已有 `MVK_CONFIG_PERFORMANCE_TRACKING=1` 时创建诊断状态，编译行为、回放次序、descriptor 等价检查和缓存格式保持原设计。

记录复用后台工作已有的不可变 recipe 快照，按完整字节匹配；日志中的 FNV key 只帮助关联。前台 PSO 编译超过 20 ms 才输出单条事件，加载和销毁输出有限汇总。`warmup_at_start` 依据回放开始／完成的单调时间重建编译开始时状态，`succeeded` 仅表示回放返回有效 PSO，不保证驱动仍保留它。日志在缓存锁和诊断锁之外输出。计时只包围 PSO 编译调用，之前发生的 MSL library 编译不在该耗时内。

独立源码为 `build/moltenvk-cache-diagnostics-src`，已完成 `git diff --check`、补丁正反向应用检查及 x86_64 Release 构建，命令使用 `nice -n 15`、`xcodebuild -jobs 2`、独立 DerivedData 和 APFS clone 的依赖副本。原构建源码、正式安装和游戏文件没有被替换。

候选 stage 为 `build/standalone-runtime/stage/finewine-26.3-1.2.5-r3-psodiag1`。准备脚本 `build/moltenvk-cache-diagnostics/prepare-stage.py` 克隆 r3，只替换 MoltenVK、更新清单 ID／摘要并补充来源许可证。23 项组件校验、x86_64 架构、系统动态依赖、GStreamer Vulkan 导入符号和 ad-hoc 签名均通过。签后库 SHA-256 为 `40525ba239d02d2b19266ef35a2077a5bb05a268ceb6e80ef7ad89f142dd291c`，未 install／activate。

独立测试容器 `/tmp/gryph-psodiag-smoke-20261022-1127/prefix` 使用真实 `runtime-smoke.exe vulkan`，在 Apple M5 Pro 上完成 128×128 清屏、复制和全像素回读，RGBA 64、128、191、255，容差 1，probe 退出 0。此检查没有创建游戏 PSO，不作为诊断归因或游戏场景验收。

11:29:19，用户正常退出原 r3 会话，probe 返回 0，游戏与 wineserver 消失；正式 prefix 的 `vulkan_pso_cache.bin` 从 613,924,219 增至 614,082,247 字节，mtime 同时更新。缓存已保存本次变更，之前的旧 mtime 不能据此认定持久化失效。

退出后 APFS clone 正式 prefix 到 `/tmp/gryph-endfield-psodiag-20261022-1130/prefix`，候选仅升级此副本。第一次候选 PID 47670 被用户再次关闭，返回 1；用户明确确认手动关闭，不能记为候选崩溃。第二次 PID 50265 已实际加载候选 `ntdll.so`、`winevulkan.so` 和诊断 MoltenVK，读取 10,888 条 PSO recipe，进入舰船实景，并随后由用户手动切换区域。日志分别为同目录 `wine.log`、`wine-2.log`。用户要求本轮后暂停，因此该会话正常退出和最终回放汇总未验收。

为区分资源读入与编译，`tests/capture-process-resources.py` 使用固定 ABI 的 `RUSAGE_INFO_V2` 增加同 PID 的磁盘字节和 page-in 差分，保留已验证的 Mach CPU 时钟换算。SDK C 程序实际检查布局与 V0 共同字段，随后在 PID 21107 上完成三秒采集；它不是完整文件访问追踪，不能把缓存读取、子进程和编译服务 I/O 都归入这几个计数。

## 第二次区域切换：没有对应的编译尖峰

用户在约 11:41:42 明确反馈“这里明显卡了”。Metal 在 11:41:41.929 开始的一秒统计中记录最大显示间隔 146.20 ms，CPU end-to-end 区间峰值 114.03 ms、GPU 执行峰值 12.87 ms、等待 drawable 峰值 0.034 ms。这些峰值属于同一秒内的统计，不能直接相加，也不保证属于同一帧；CPU end-to-end 是墙钟区间，包含等待，不是 CPU 实际忙碌时间。

覆盖该秒的 MoltenVK 报告区间为 11:41:32.623–11:41:51.990，共 600 帧，新增 11 次 PSO 编译，估计合计约 5.33 ms，区间开始前及结束时单次历史最大均为 3.962 ms；MSL 编译和 SPIR-V 转换计数没有增加，也没有超过 20 ms 的 PSO 诊断事件。附近 ±1 秒同 PID 读取约 0.06 MiB。此次具体长帧不支持用 shader／PSO 编译尖峰或大批物理磁盘读取直接解释，下一步应定位 CPU 侧场景加载、资源准备或同步等待。

前面的 11:41:07.664 秒则记录约 354.89 ms 的显示间隔，附近有约 29.16 MiB 磁盘读取；覆盖它的整个 600 帧报告区间新增 488 次 PSO、累计约 97 ms，所有单次仍低于 4 ms。这一段不能排除大量短编译、资源读取和上传共同影响。11:40:22–11:41:52 的完整 90 秒窗口共读取约 475 MB，并有 90 次 page-in。它包含加载、移动和不同视角，不是固定场景的 FPS 基线。

完整逐秒、逐帧、资源和报告区间对照位于测试目录的 `travel-frames.json`、`travel-resources.json`、`compile-history.json`、`travel-correlated.json`。逐帧 signpost 已关闭，未运行持续栈采样；正式 `Runtime/current` 仍为 r3。本轮完成了归因工具和真实证据，尚未交付经过验证的性能修复。任务按用户要求暂停，不再扩展逆向或新测试。

暂停前补充的定点逆向确认包内初始化值：`s_warmupTimeLimitPC=600000`（静态偏移 `0x8c`）、Mobile 为 300000（`0x88`）、`s_warmupCountPerStepBackDispatchLimit=512`（`0x80`）。字段由原生偏移表核对；初始化 VA `0x186ddb570`，登录预算读取 VA `0x18cb9cf70`。时间单位尚未确定，不能写成十分钟，也不能将登录预算当作场景预算。场景协程 `0x184dfd7c0` 检查开关和设备黑名单，按场景加载 PSO 集合，再构造指定范围的预热任务。方法存在动态覆盖分派，当前有效实现、调用者和具体场景集合覆盖尚未恢复，因此未修改这些常量。

收尾时结束了此前由本任务启动的 `caffeinate`（PID 10894），关闭 Metal 逐帧和 shader compiler signpost。原生 Quit 菜单已调用，但随后的进程检查仍见测试游戏 PID 50265 和 wineserver 50223，不能记为退出成功；没有强杀。此会话的 MoltenVK 每 600 帧统计属于启动环境，正常退出后停止，下一次从正式启动器启动不带该诊断。当前测试 prefix 保留在上述私有临时目录，正式 prefix 和 current 未切换。
