# 终末地资源跟踪诊断

2026-10-24，目标是确认 Metal 编码过程中资源表的重复建表、扩表及节点复用规模，再决定是否调整分配策略。本候选继承正式 r3 的默认提交路径，预编码保持 0；只添加旁路统计，不改变资源绑定、`useResources`、generation 失效规则、同步或画质。

## 实现和范围

补丁为 [`0004-moltenvk-resource-observation.patch`](../patches/diagnostics/0004-moltenvk-resource-observation.patch)。独立源码在 `build/moltenvk-resource-diag/source/`，基线为 MoltenVK v1.4.2 加现有生产补丁，未叠加前一轮预编码实验。其依赖也是独立 APFS clone。候选 stage 为 `build/standalone-runtime/stage/finewine-26.3-1.2.5-r3-resources1/`，未安装或激活。

只有进程环境 `FINEWINE_RESOURCE_DIAGNOSTICS` 精确等于 `1` 才启用。每个 `MVKUseResourceHelper` 在所属 encoder 生命周期内维护普通计数；销毁时合入进程级原子汇总，每 1,024 个 encoder 输出一行，最多 64 行。没有逐资源原子操作、时钟读取或计时器。关闭时不更新诊断计数；首次读取开关仍有 C++ 函数局部 static 的初始化 guard 同步，不能称为完全无同步开销。

| 字段 | 定义 |
| --- | --- |
| `encoders` | 已销毁并合入统计的 encoder 数；不含仍存活的 encoder |
| `uses` | 资源表 `use()` 调用数 |
| `inserts` | 新增 map 节点次数 |
| `reactivations` | 已有节点由旧 generation 重新启用次数 |
| `rehashes` | 一次 emplace 前后 bucket_count 变化次数 |
| `resets` | 原有 reset 调用数 |
| `clears` | generation 回绕或保留节点数超过 4,096 时执行原有 clear 的次数 |
| `peak_bins` | 每个 encoder 的 map 节点峰值分布：0、1–8、9–16、17–32、33–64、65–128、129–256、257–512、513–1024、1025–2048、2049–4096、>4096 |

节点峰值包含跨 pass 保留的旧 generation 节点，不等于单 pass 活跃资源数，也不是整个 encoder 的不同资源总数。各字段独立 relaxed 更新／读取，不是联合快照；并发输出时直方图之和不保证等于同一行 `encoders`。计数可显示扩表规模，不能直接给出扩表耗时或帧率收益。

## 验证

独立 x86_64 Release 构建、补丁正反向检查、stage 组件摘要和签名验证通过。来源 diff、补丁、版本与动态依赖记录保存在 stage 的 `share/licenses/moltenvk-resource-diagnostics/`。构建及验证脚本在 `build/moltenvk-resource-diag/`。

新增 [`vulkan-graphics-readback.c`](../tests/vulkan-graphics-readback.c) 使用实际 graphics pipeline、combined image sampler、descriptor 更新复用和 render target。两张 128×128 纹理交替四种颜色，绘制全屏三角形并回读全部像素；每轮 fence 完成后才更新 descriptor、重置和重新录制命令。没有模拟接口或 `vkDeviceWaitIdle`。GLSL 用 glslang 16.6.0 编译并经 `spirv-val --target-env vulkan1.1` 验证；C 使用 MinGW `-Wall -Wextra -Werror` 编译。

| 实际 Apple M5 Pro 回读 | 结果 |
| --- | --- |
| 资源候选，诊断开启，one-time 1,024 轮 | 通过，16,777,216 个像素；uses/inserts 各 1,024，rehashes=0，全部节点峰值落在 1–8 |
| 资源候选，诊断开启，secondary／simultaneous 各 256 轮 | 两组通过 |
| 资源候选，诊断关闭，one-time 256 轮 | 通过，无资源诊断输出 |
| 前轮预编码候选，prefill=1，one-time／secondary／simultaneous 各 256 轮 | 三组通过；未复现游戏加载时的访问冲突 |

每个 256 轮测试检查 4,194,304 个像素。`simultaneous` 只覆盖该标志的顺序执行，未覆盖实际并发提交。上述检查也没有覆盖未提交 reset、交换链、复杂游戏资源生命周期、游戏帧率或输入延迟。预编码候选仍不采用。

逐轮运行环境、独立 prefix、日志、退出码和统计保存在 `build/moltenvk-resource-diag/validation/summary.json`。Gryph 的 probe 新增 `-mvk-resource-diagnostics`；非 Vulkan 组合在准备 prefix 前报错，实际非法调用没有创建目标目录。`make check`、`make build` 和应用签名验证通过。

## 游戏加载结果

资源候选使用正式 prefix 的独立克隆 `/tmp/gryph-resource-game-20261024/prefix`，预编码保持 0。游戏 PID 7155 在加载场景时退出，Wine 线程 `0834` 报告 `invalid frame 0000000260A66C6C (00007FF001002000-00007FF001A00000)` 和异常帧超出栈范围，helper 随后记录 child exit `3221225477 (0xc0000005)`。这说明开启预编码不是出现此类加载失败的必要条件；仍不足以确定资源统计、MoltenVK 或 Wine 是根因。

退出前累计 3,072 个 encoder：uses=1,566,259、inserts=164,597、reactivations=160,245、rehashes=9,041、resets=87,895、clears=0。节点峰值分布中 3,012 个落在 33–64，1 个落在 65–128。数据仅覆盖启动、标题和加载，未取得工厂稳态窗口，不据此修改预分配大小或宣称性能收益。

本次 Wine 与 Player 日志已归档到 `build/moltenvk-resource-diag/gameplay-20261024/resources1/`。候选未通过游戏稳定性验证，保持未安装、未激活；真实绘制回读通过不能代替游戏场景验证。

正式 r3 的独立克隆对照（PID 10499，`/tmp/gryph-r3-exception-20261024/prefix`）启用 `trace+seh,trace+loaddll` 后已观察到成功进入工厂。截至 02:18:20，日志没有同类非法展开帧或未处理异常终止；其中出现的访问冲突包括已由 SEH 处理并返回的正常路径，不能逐条视为崩溃。`handle_multibyte_nop` 的高频 TRACE 来自已有 Wine 兼容处理；日志没有该分支的 RIP，无法据此归属具体模块或量化性能成本。这轮有大量 TRACE 输出，不用作性能基线。

已逐文件核对资源候选：与正式 r3 stage 公共路径中仅 MoltenVK 和 runtime manifest 内容不同，新增文件只有来源记录；资源源码相对现有生产源码只有诊断涉及的两个文件不同。正式 r3 的库直接继承 dist 1.2.4 成品，而新候选重新构建。

同工具链、同依赖的无诊断重编译基线已完成，stage 为 `finewine-26.3-1.2.5-r3-rebuild0`。263 个 tracked 源文件与生产源码逐文件相同，4 个依赖构建文件与资源候选哈希一致。重新构建、签名后的 MoltenVK 与 dist／正式安装 r3 经 `cmp` 核对逐字节相同，SHA256 均为 `24bdfa42d71776c8c6aa5cfce5827d3e51a59cb60af3b81190eea4efeb5df5cf`。这排除了本次无改动重编译引入隐藏二进制差异的解释，不证明候选改动必然是崩溃根因。构建、完整 stage 与签名核验记录在 `build/moltenvk-rebuild-control/`；未安装、未激活。因库完全相同，不将它作为新的性能变量重复运行游戏。

正式 r3 TRACE 的日志和 Player.log 已保存到 `build/moltenvk-resource-diag/gameplay-20261024/r3-trace/`，`*-complete.log` 为用户确认正常退出后的完整记录，`*-running-snapshot.log` 为 02:25:30 的运行中快照。完整日志记录 child exit 1，没有 `invalid frame` 或 `unable to dispatch`；退出码 1 本身不能区分游戏主动退出与异常。游戏进程及 probe 均已结束，之后才启动资源候选的异常复测。

资源候选复测 PID 20687 使用同一测试 prefix、prefill=0、资源诊断开启，并仅为 Endfield.exe 开启 seh／loaddll TRACE 及 PID／时间前缀。本次成功进入工厂，没有复现非法展开帧。随后通过游戏菜单返回登录页并确认退出游戏，helper 记录 child exit 0、parent reaped，游戏进程已消失。完整日志保存在 `build/moltenvk-resource-diag/gameplay-20261024/resources1-trace/`。这证明本次加载和退出成功，不能排除时序相关或偶发失败。

进入工厂后的三个完整区间如下，每段均有 1,024 个 encoder，全部节点峰值落在 1,025–2,048，clears 增量均为 0：

| encoder 区间 | uses 增量 | inserts 增量 | reactivations 增量 | rehashes 增量 | resets 增量 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 7,168→8,192 | 54,721,034 | 1,596,532 | 795,717 | 8,192 | 70,661 |
| 8,192→9,216 | 54,150,031 | 1,582,526 | 782,605 | 8,192 | 70,656 |
| 9,216→10,240 | 54,518,477 | 1,606,048 | 789,942 | 8,192 | 70,656 |

每个 encoder 恰有 8 次扩容。这是准备[初始容量实验](moltenvk-resource-capacity-experiment.md)的依据；TRACE 开销和机位差异使本轮不能作为帧时间对照，也不能把 8 次扩容直接换算成耗时。
