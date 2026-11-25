# 正常游玩时自动保留卡顿线程记录

`scripts/watch-endfield-hitches.py` 是独立诊断工具。它等待终末地进程，监听实际显示帧间隔，并在长帧后保留已有的滚动线程记录。无需固定视角或重打同一副本。

## 采集范围

- 正常启动游戏；工具不启动、退出或修改游戏，不替换正式 Wine runtime。
- 通过 `metalperftrace listen` 每秒接收实际显示帧统计；默认超过 80 ms 才触发。
- 使用 Time Profiler 附加目标进程，启用等待线程记录，关闭高频采样、上下文切换采样及内核栈。本机导出的等待线程采样设置为 5 ms。
- 提前保留 12 秒滚动窗口，触发后再记录 2 秒。Instruments 可能实际保留超过 12 秒，并重设导出时间轴；不能直接把导出的样本相对时间加到 TOC 的开始日期上。
- 启动暖机和切屏期间抑制触发；前台判断只观察应用 PID，不访问屏幕内容或操作窗口。地图加载、过场和结算仍可能触发，分析时需要结合场景判断。
- 默认每次最多保存 3 份，间隔至少 90 秒；附加最多 30 分钟，等待游戏启动最多 2 小时。每两秒检查自有输出，达到 1 GiB 后停止；正在保存的单份记录可能使实际用量超过这一阈值。

CPU 样本包含线程状态和用户栈，但不等于完整的调度时间线，不能单凭等待栈断言是哪条线程唤醒了它。运行诊断存在开销，测试程序的验证不代表游戏中的开销已经量化。

## 准备和使用

在仓库根目录创建隔离环境并编译前台观察助手：

```sh
python3 -m venv build/hitch-monitor-venv
build/hitch-monitor-venv/bin/python -m pip install -r scripts/hitch-capture-requirements.txt
mkdir -p build/hitch-capture-validation
clang -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework AppKit scripts/hitch-foreground.m -o build/hitch-capture-validation/hitch-foreground
build/hitch-monitor-venv/bin/python scripts/watch-endfield-hitches.py run --output build/endfield-hitches
```

停止使用 `build/hitch-monitor-venv/bin/python scripts/watch-endfield-hitches.py stop --output build/endfield-hitches`，也可以在输出目录创建 `.stop` 文件；这不会向游戏发信号。再次武装前移除该停止标记。`status.json` 记录当前状态，`events.jsonl` 记录触发、跳过原因及错误。每份 `recording-*/` 包含线程 trace、帧指标、触发信息和近期前台状态；保存成功仍需检查实际样本，失败材料会保留。

采集文件只保存在本机。分析原始 `.trace` 时使用 `xcrun xctrace export` 导出 `time-profile` 或 `time-sample`；较重的导出和符号处理应放在游戏结束后。`.atrc` 保存对应时间段的 Metal 帧指标，触发报告保留外部 UTC 与单调时钟，以便对照。

## 真实程序验证

`tests/hitch-capture-probe.mm` 使用 x86_64 / Rosetta、真实 CAMetalLayer 和两个命名线程；在渲染线程执行一次约 200 ms 的 `nanosleep`。测试不修改或模拟游戏日志。

在 `build/hitch-capture-validation/window-clock-probe.log` 中，2026-10-24 10:27:37.771–37.976 UTC 发生真实阻塞。系统帧指标在 10:27:39.610 UTC 报告 224.997 ms 的显示间隔，与程序最终 `presentedTime` 统计一致。65 秒内提交 3212 帧、显示 3211 帧，只有这一帧超过 50 ms。附加的滚动 Time Profiler 录制正常结束，目标程序继续运行并自行退出。

同一 trace 的 `form.template` 是标准 plist 归档，其中运行记录的 `_rawWindowStartTime` 为 `1792837648.703711`。实际等待样本的 `sample-time` 为 `9272898833 ns`，权重为 `205200458 ns`。将窗口起点加上样本时间，再减去该等待权重，得到 UTC `10:27:37.771409375–37.976609833`，与程序日志一致。此处等待样本的时间表示区间结束，不能把权重错误地加到结束时间之后。

这些窗口时钟字段属于当前 Xcode 27 的内部格式，字段缺失时必须标记绝对对齐不可用。测试程序虽然发出了 signpost，但本轮导出没有 signpost 事件行；本轮对齐证据来自窗口元数据及实际等待样本。

完整自动抓取验证保存在 `build/hitch-capture-validation/watcher-e2e/`：监控发现 216.664 ms 显示长帧，自动保存约 15 MB 的线程和帧指标文件，达到一次捕获上限后退出，测试程序仍继续运行。导出得到 10,379 条线程样本，其中渲染线程 1,241 条。实际 200.532584 ms 等待对应 UTC `10:31:14.577275–14.777808`，与探针日志一致，前后线程样本均存在；recorder 与 collector 退出码均为 0。该测试使用真实帧指标，仅为不抢键盘焦点而明确设置了 `--include-background`；正式武装不使用此参数。

`watcher-exit/` 使用另一次真实程序运行，将测试阈值降为 10 ms，验证正常显示帧也会因目标处于后台而被拒绝触发；程序自然退出后 recorder 返回 0，观察助手和帧监听均正常收尾，未保留无触发 trace。`watcher-stop/` 验证停止命令通过标记文件结束等待。以上均未启动终末地。
