# MoltenVK 呈现诊断候选

此候选只观察 `patches/moltenvk/0007` 的原有行为，不改变完成 ID 的推进条件、100 ms 等待切片、1 秒兜底、返回值、drawable 生命周期或 present mode。它用于确认终末地是否实际使用等待、哪条路径先推进完成 ID，以及兜底是否命中，不能凭计数认定 FG 的性能根因。

后续实际运行使用 `build/standalone-runtime/stage/finewine-26.3-1.2.5-r3-presentdiag1/`。它继承 r3 的显示模式等待修复；r2 诊断候选仅保留为先前构建和离屏测试证据。

## 源码与构建边界

- MoltenVK 基线为 `v1.4.2`，提交 `db66022459ffb663aa2b50f6b018bc2e124f5edf`，叠加仓库现有 `patches/moltenvk/0001` 至 `0007`。诊断补丁为 [`0001-moltenvk-present-observation.patch`](../patches/diagnostics/0001-moltenvk-present-observation.patch)，在这些补丁之后应用。
- 独立目录为 `build/moltenvk-present-diag/`。`source/`、`spirv-cross/`、`vulkan-headers/` 使用 APFS clone 复制现有源码，再在副本内下载和构建 MoltenVK 锁定的其他依赖。没有用原依赖目录作为可写构建目录。
- 候选库路径为 `build/moltenvk-present-diag/source/Package/Release/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib`；构建记录为 `build/moltenvk-present-diag/dependencies.log` 和 `build.log`。
- `baseline-moltenvk.patch` 与 `baseline-spirv-cross.patch` 保存复制时已有差异。原 `build/moltenvk-src`、`build/spirv-cross-src`、`dist/`、正式运行环境和构建脚本均不需要修改。
- 此候选用本机 Xcode 27 重新编译。它不是官方发布文件，不能把“官方库与候选库”的全部差异归因于诊断代码。先比较同一候选库的诊断关闭和开启状态，再解释游戏数据。

仅在独立副本中构建：

```sh
cd build/moltenvk-present-diag/source
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer \
  xcodebuild build -project MoltenVKPackaging.xcodeproj \
  -scheme 'MoltenVK Package (macOS only)' \
  -destination generic/platform=macOS -configuration Release \
  ARCHS=x86_64 ONLY_ACTIVE_ARCH=NO CODE_SIGNING_ALLOWED=NO \
  -derivedDataPath ../DerivedData
```

这里不执行安装、激活、`Runtime/current` 切换或游戏启动。

## 启用与开销

只有创建 swapchain 时进程环境里的 `FINEWINE_PRESENT_DIAGNOSTICS` **精确等于 `1`** 才启用。未设置、`0` 或其他值均关闭；运行中修改环境不影响已创建的 swapchain。

关闭时不创建定时器，不采集诊断时钟或原子计数，每个诊断入口只检查一次空指针。原有 ID 非零检查、ID mutex 和完成条件仍保留；零 ID 仅经过一个立即返回的辅助函数。

开启后，呈现线程只更新无锁原子计数。编译期要求 64 位原子计数始终无锁。是否真正推进水位，仍在原来的 `_currentPresentIdMutex` 保护下判定，不增加统计锁、不在原呈现锁内写日志。每个 swapchain 的独立 GCD 定时器约每秒向 stderr 写一行 `[finewine-present-diag]`；swapchain 销毁时等待该定时器取消，再输出一行 `final=1` 的余量。诊断输出独立于 `MVK_CONFIG_LOG_LEVEL`。

开启状态会增加原子操作、每秒输出和销毁时的定时器等待，应把它作为有开销的测量工具。没有逐帧日志，也没有开启 Vulkan 全调用 trace。定时器不读取 swapchain 对象，只保留其地址作为标签。

## 计数定义

除 `watermark`、`mode` 和身份/时间字段外，每行都是自上一行以来交换清零的区间计数；`wait_max_ns` 也是区间最大值。日志不是多个原子字段的联合原子快照：边界附近一次事件的 `calls` 和 `advance` 可能分落相邻行，需合并完整窗口解释。

| 字段 | 原始定义 |
| --- | --- |
| `pid` | macOS 进程 PID，不是 Wine Windows PID |
| `sc`、`start_ns` | swapchain 地址和本次诊断对象创建时间；地址可复用，要联合识别 |
| `now_ns`、`interval_ns` | `mvkGetRuntimeNanoseconds()` 同一单调时钟上的输出时刻和距上一行的时长；不是墙上时间 |
| `mode` | 创建时的 present mode，之后在 begin 路径遇到显式 mode 时更新；是最后观察值，混合 mode 区间不应解释为单一 mode |
| `watermark` | 最近一次实际推进后的 `_currentPresentId`，不因读出而清零 |
| `wait_calls` | 进入 `waitForPresent` 的次数，包括零 timeout 轮询；KHR 与 KHR2 共用此入口 |
| `wait_returns` | 此区间已经返回的等待次数；跨区间调用在进入和返回区间分别计数 |
| `wait_ns` | 已返回调用的实际入口至返回耗时总和，含原有 ID mutex 竞争与少量诊断成本；不是该秒 CPU 时间，跨线程或跨秒时可大于区间长度 |
| `wait_max_ns` | 此区间已返回调用的最大实际耗时 |
| `success`、`timeout`、`other` | 已返回调用的 `VK_SUCCESS`、`VK_TIMEOUT` 和其他结果次数 |
| `poll_calls` | 入参 `timeout==0` 的次数 |
| `long_timeout_calls` | 入参 `timeout>1,000,000,000 ns` 的次数，包括无限等待；不代表实际触发兜底 |
| `begin_calls` | swapchain `beginPresentation` 进入提前推进辅助路径的次数，包含无关联 ID 或 `ID==1` 的零目标 |
| `begin_advance` | begin 目标 `presentId-1` 严格大于原水位并实际写入的次数；一个大跨度 ID 仍只计一次 |
| `command_calls` | 命令缓冲 completed handler 仍关联此 swapchain、调用 `notifyPresentComplete` 的次数；不是呈现完成或 GPU 时间统计 |
| `command_advance` | 此路径的 ID 严格提高原水位并写入的次数 |
| `presented_calls` | swapchain 收到 `endPresentation` 的次数；macOS 正常路径来自 drawable presented handler；不是“有效游戏帧”计数 |
| `presented_advance` | 此路径的 ID 严格提高原水位并写入的次数 |
| `presented_zero` | 上述调用携带的原始 `actualPresentTime==0` 次数，在现有逻辑把零替换为当前时钟之前保留；不覆盖已经与 swapchain 脱离的回调 |
| `grace_calls` | 原 0007 的一秒兜底分支实际执行次数 |
| `grace_advance` | 此分支实际提高完成 ID 水位的次数；仍单独记录实际比较结果，不以调用数代替 |
| `final` | `0` 为定时输出，`1` 为销毁时余量；强制结束进程可能没有 final 行 |

每个 `*_advance` 都表示一次水位写入，既不是跨过的 ID 数，也不是成功唤醒的等待线程数。一次水位推进可能满足多个等待；一次等待也可能在进入时已经满足。`begin_advance>0` 证明 begin 抢先推进过水位，但不独自证明游戏线程因此提前运行。

Apple 的 [`presentedTime`](https://developer.apple.com/documentation/metal/mtldrawable/presentedtime) 文档说明，零可能表示未呈现或关联帧被丢弃。非零值和 presented handler 次数也不能直接作为“有效游戏帧”“FG 插帧数”或外部拍摄到的画面刷新数。原 MoltenVK presentation history 会把零替换为当前时钟，所以此诊断特别保留原始零计数。

## 最小验证与解释

1. 确认实际载入的是独立候选库，记录摘要和环境；先用同一候选关闭/开启诊断，评估诊断开销。
2. 固定机位、分辨率、刷新率、画质和温度，使用已预热缓存，FG 开/关交错采集。以日志里的实际 `interval_ns` 合并至少数十秒窗口，排除 swapchain 重建段。
3. `wait_calls==0` 时，这段窗口不能用该等待路径解释持续帧率；有调用时先检查 timeout 轮询比例和实际等待耗时。
4. `grace_calls==0` 的完整窗口不能由一秒兜底直接解释。单独出现等待采样栈也不能证明兜底执行。
5. `begin_advance` 和 `command_advance` 用于确认哪个入口实际先提高水位；它们与 `presented_advance` 的比例是观察结果，不是因果结论。
6. 关联系统 `skipped drawable` 日志时保留原消息与时间窗口，不能把每条消息直接减成一个有效游戏帧。若要判断节奏，仍需独立呈现时间或外部观测。

规范依据为 [`vkWaitForPresentKHR`](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html)、[`VkPresentIdKHR`](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentIdKHR.html) 和 [`vkWaitForPresent2KHR`](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresent2KHR.html)。ID 单调性不独自证明旧请求已呈现或被替换；时间关系也不是精确的上屏时刻保证。此候选保留原行为以测量其实际使用。

此诊断不读取或修改 Wine 显示 mutex，不证明或修复此前的显示锁挂起，也不能据此宣称 GPU hang。构建与静态检查通过，只证明候选可编译和补丁可应用；实际日志、诊断开销及终末地行为仍需运行验证。

## 本次产物与检查

2026-10-22 使用 Xcode 27.0（27A266a）完成独立依赖构建和 x86_64 Release 构建。产物最低 macOS 版本为 12.0，SDK 为 27.0；动态依赖只有系统库与系统框架，库标识为 `@rpath/libMoltenVK.dylib`。`CODE_SIGNING_ALLOWED=NO`，本产物未签名，由隔离 stage 后续统一签名。

- 候选 dylib SHA-256：`1bd0ec588edd41a79179712c42ad2a45c1c0cac0e10a2bb6daba72ee99c9190d`。
- 诊断补丁 SHA-256：`4a25b803cf35155ced30fa8ccc6ae62d045c2041a82ac4bde7d75aef5c7b1167`。
- 补丁 `git apply --check`、独立源码 `git diff --check` 通过；原 MoltenVK 与 SPIRV-Cross 已有差异的摘要保持不变，原发布库摘要仍为 `24bdfa42d71776c8c6aa5cfce5827d3e51a59cb60af3b81190eea4efeb5df5cf`。
- 反汇编确认关闭路径先检查诊断指针，直接跳转原等待实现，不读取诊断时钟或更新计数；启用路径使用原子机器指令。没有新增统计 mutex。
- 构建警告为原有 `timedOut` 未使用、原 Xcode 脚本沙箱提示，以及打包目标对 x86_64 的弃用提示；没有诊断代码编译错误。

库构建步骤没有安装、激活或启动游戏/GUI。以上摘要针对此处未签名产物；签名后的摘要另见下文。之后已完成 r2 候选离屏测试，尚未取得真实 swapchain 诊断日志。

## 基于 r3 的实际运行候选

已从不可变 `finewine-26.3-1.2.5-r3` 通过 `cp -cRp` 创建独立候选：

```text
build/standalone-runtime/stage/finewine-26.3-1.2.5-r3-presentdiag1/
```

只替换候选的 `lib/libMoltenVK.dylib`，直接复用 r2 诊断候选已经 ad-hoc 签名的同一文件，不重新编译或重新签名改变字节；再使用 Python 标准 JSON 库更新新候选 `runtime.json` 的 `id` 和该文件摘要。其余 22 个组件摘要、Wine 来源、schema、架构和后端字段保持与 r3 相同，没有绕过启动器的 manifest 校验。

| 项目 | SHA-256 |
| --- | --- |
| 诊断库签名前 | `1bd0ec588edd41a79179712c42ad2a45c1c0cac0e10a2bb6daba72ee99c9190d` |
| stage 内诊断库签后 | `a025e18f60aa7bb1bfed01684a5a096ae9869e300b9338157b1eaeca0768deea` |
| r3 原 `runtime.json` | `f42736ccf37f072197b6e30d7b01b07db2e229cdf412ff6e34895e0f26dd7f33` |
| r3 诊断候选 `runtime.json` | `87f9445d4e02291ef8fe996139d320fe1827f78d5a275ddf113f51fa223cc147` |

来源记录位于新 stage 的 `share/licenses/moltenvk-present-diagnostics/`：保存 MoltenVK 许可证、诊断补丁、MoltenVK/SPIRV-Cross 基线差异、源码版本、工具链、签名前后摘要、签名验证输出及动态依赖记录。Wine 原有 `share/licenses/wine/source.json` 和补丁记录原样继承。

准备脚本为 `build/moltenvk-present-diag/prepare-r3-stage.py`，完整记录见同目录 `r3-stage.log`、`r3-stage-result.json`、`r3-before-stage-inventory.json`。脚本拒绝覆盖已存在的目标；现有候选完成后不要重复执行。

已经调用现有 `scripts/build-runtime.py` 的 `verify_runtime`，验证 r3 基线、替换前复制品、替换并更新清单后的新候选及最终 stage；r3 和先前 r2 诊断 stage 在操作结束后再次验证通过。另对 r3 全树 1,593 个条目及旧 r2 诊断 stage 全树的内容摘要、类型、符号链接目标和权限作前后比较，保持相同；候选继承条目只有驱动与 `runtime.json` 改变，新增条目全部位于上述许可证来源目录。原 `dist` 驱动与未签名构建输出均保持原摘要。

候选 `lipo -verify_arch x86_64` 和 `codesign --verify --strict --verbose=2` 通过；动态依赖仍仅为系统库和框架。r3 stage 准备期间 `Runtime/current` 仍指向 `finewine-26.3-1.2.5-r1`。本步骤未安装或激活 r3 诊断候选，也没有启动 Wine、游戏或 GUI；r3 候选的运行和开销对照尚未进行。

## 先前 r2 候选与离屏验证

`build/standalone-runtime/stage/finewine-26.3-1.2.5-r2-presentdiag1/` 是此前从 r2 复制、替换并以 `codesign --force --sign - --timestamp=none` 签名的候选。其 manifest SHA-256 为 `f3d3f6a248053b82494b12ec9e187bcbdbd2b7f92c9eab6916ff145967ced083`；签后驱动与 r3 诊断候选完全相同。原准备脚本、摘要与验证记录保留在 `build/moltenvk-present-diag/prepare-stage.py`、`stage.log`、`stage-result.json`、`r2-before-stage-inventory.json`，旧 stage 不作覆盖。

2026-10-22 已在临时 prefix `/var/folders/4r/gwhc7ww50mgd25838_4y9zgw0000gn/T/gryph-present-diag-smoke.CaKqkF/prefix` 使用 r2 诊断候选执行 `runtime-smoke.exe vulkan`，环境为 `FINEWINE_PRESENT_DIAGNOSTICS=1`。同目录 `vulkan.log` 记录真实 GPU `Apple M5 Pro`、graphics queue 0，以及 128×128 清屏、复制、全像素回读通过：RGBA 为 64、128、191、255，容差为 1；主流程记录退出码 0。

此测试没有创建 swapchain，日志也明确 `swapchain_tested=no presentation_tested=no gameplay_tested=no`。它验证了该诊断库的真实 Vulkan 离屏路径，**没有验证诊断计数、定时器生命周期、上屏呈现、FG、游戏运行或诊断开销**；不能替代后续 r3 候选的实际呈现对照。

## 2026-10-24 游戏诊断与缓存标识

从独立 stage 启动的 PID 74564 已输出真实 swapchain 的每秒呈现统计，实际载入的 ntdll 与 MoltenVK 路径保存在 `build/endfield-combat-60/presentdiag-run1/loaded-modules.txt`。启动脚本与环境记录在同目录；正式 `Runtime/current` 仍指向 r3。登录阶段出现统计行只证明诊断入口已执行，尚不能作为战斗验证或诊断开销结果。

本轮发现候选的 `pipelineCacheUUID` 为 `8BA41C20-1B00-020A-C000-000100000000`，正式 r3 为 `DB660224-1B00-020A-C000-000100000000`。原因是候选源码 HEAD 为保存生产补丁的本地提交 `8ba41c2092499a9b32dca4b3a3e3d309f9488995`，其父提交为上游 `db660224`。本地提交的差异与生产源码已有补丁相同；工作区额外差异为呈现诊断。`Scripts/gen_moltenvk_rev_hdr.sh` 从 HEAD 生成 `mvkRevString`，`MVKPhysicalDevice::getMoltenVKGitRevision()` 将前八位放进缓存 UUID。

`MVKPipelineCache::readData()` 在缓存 UUID 不一致时直接返回，因此正式 r3 的序列化管线缓存不能直接作为本候选的兼容缓存读取。不能假设相同 prefix 就有相同缓存热度，需保留本候选自身的加载与热身记录，检查测量窗口内是否仍在编译。本轮用于定位呈现等待，不用与正式 r3 的 FPS 差额计算优化收益；未删除缓存、修改缓存头或跳过 UUID 校验。

用户热身后已完成 90 秒游戏内诊断，记录为 `build/endfield-combat-60/20261024-run3-presentdiag/`。测量期同一 swapchain 的 89 个完整报告桶内，16,985 次等待返回，最大单次 8.31 ms，grace 为零，mode 始终为 0；一秒聚合连续，采集观测的 90 条报告全部能在完整日志快照找到。证明此候选的游戏内诊断输出可用；诊断开销仍未经过同一候选关闭／开启的对照测量，性能修复也未验证。用户确认的战斗和结算分界、长帧对应关系及限制见 `endfield-combat-60fps.md`。
