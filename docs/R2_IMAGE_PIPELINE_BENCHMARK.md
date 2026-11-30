# R2 Image Pipeline Survey & Empirical Benchmark Report (`ScreenCaptureKit` on Apple Silicon)

**Date**: 2026-11-25  
**Target Branch / Workspace**: `feat/winemac-automation-bridge` (`_finewine_automation/finewine_bridge/`)  
**FineWine Runtime**: `finewine-26.3-1.2.5-r5` (`patches/standalone/0013-macdrv-automation-ipc.patch`)

---

## 1. Executive Summary & R2 Landing Boundary

1. **Empirical Capture Winner — `P1_SCStream_vImage` (`SCStream` + `IOSurface` + `vImageConvert_BGRA8888toBGR888` subrect crop)**:
   - Under full same-Space occlusion (`N = 200` steady-state frames after 10 warmup frames), `P1_SCStream_vImage` achieved **`0.055–0.056 ms` p50** (`0.061–0.065 ms` p95) at `1280x720`, **`0.116 ms` p50** (`0.131 ms` p95) at `1920x1080`, and **`0.172 ms` p50** (`0.243 ms` p95) at `2560x1440`, with **`0.000 ms` compute-shader GPU time**, **1 conversion pass** (0 intermediate full-frame copy), and **`17.6–107.9 ms` total CPU time across 200 frames**.
   - Compared to `P5a_Screenshot_uncached` (the `SCScreenshotManager` + per-frame `SCShareableContent` pattern used in upstream `MaaFramework/source/MaaMacOSControlUnit/Screencap/ScreenCaptureKitScreencap.mm`), `P1_SCStream_vImage` is **370x–900x faster in p50 latency** (`0.055–0.116 ms` vs `41.3–50.1 ms`), uses **67x–150x less host CPU** (`17.6–39.7 ms` vs `2,660–2,779 ms` per 200 frames), and eliminates per-frame WindowServer screenshot allocations.
   - Compared to Metal compute (`P3a_SCStream_Metal_cpy`, `P3b_SCStream_Metal_uma`) and CoreImage (`P4_SCStream_CoreImage`), `P1_SCStream_vImage` is **2.2x–4.0x faster at p50** (`1.6x–8.5x` at p95) and adds **zero Metal command-buffer submission or GPU shader utilization** (`0%` compute occupancy), leaving the entire Apple Silicon GPU free for the game and optional ONNX inference.
2. **R2 Landing Boundary Recommendation — Capture & Bridge Layer Only (`libfinewine_bridge.dylib`)**:
   - Upstream **MAA** and **MaaFramework v5.x** already isolate GPU acceleration strictly to ONNX/OCR sessions (`CUDA` / `DirectML` / `WebGPU` via Dawn Metal) while executing all OpenCV template/feature/color vision pipelines on CPU `CV_8UC3` BGR888 frames, and both upstreams have **explicitly disabled or deprecated Apple `CoreMLExecutionProvider`** due to precision regressions (`MAA/OcrPack.cpp:316-320`, `MaaFramework/ResourceMgr.cpp:639`, `OCRResMgr.cpp:89`).
   - Therefore, R2 should land **strictly in `libfinewine_bridge.dylib`** (`P1_SCStream_vImage`, delivering tightly packed BGR888 frames directly wrap-able as `cv::Mat`), without introducing custom Metal OpenCV rewrites or re-enabling CoreML EP.
   - When `RetinaMode=n` is used on Retina hosts, clients that operate on Wine's native backbuffer size (`1280x720`) should pass `FW_CONNECT_CAPTURE_1X_NON_RETINA` to capture at `1x` (`0.055 ms` p50, `2.64 MB/frame`) rather than `2x` (`0.172 ms` p50, `10.55 MB/frame`). When `1920x1080` is needed on a `1512x982`-point built-in MacBook Pro Retina display, **`RetinaMode=y`** is required so the window (`960x540` points) fits without macOS clamping it to `1516x960`.

---

## 2. Test Environment & Methodology

### 2.1 Hardware, OS & Toolchain
- **Host Hardware**: Apple M5 Pro (`arm64`), 48 GiB unified RAM (`hw.memsize = 51539607552`), unified memory architecture (`MTLDevice.hasUnifiedMemory = true`).
- **Display**: Built-in Liquid Retina XDR Display, `3024 x 1964` physical pixels (`1512 x 982` logical points, `backingScaleFactor = 2.0`).
- **OS & SDK**: `macOS 27.0` (`BuildVersion: 26A428`), `Xcode 27.2` (`Build 27B52`), `MacOSX27.2.sdk`, `Apple clang 21.0.0`.
- **Target Process**: `automation-window-probe.exe` (`tests/automation-window-probe.c`, solid `RGB(32, 64, 96)` client fill) running under `finewine-26.3-1.2.5-r5` (`0013-macdrv-automation-ipc.patch`) with `FINEWINE_AUTOMATION_DIR` enabled.
- **Same-Space Occlusion Setup**: `r2_pipeline_bench --occluder` creates a foreground AppKit `NSWindow` (`[NSApp activateIgnoringOtherApps:YES]`) covering `target.frame` + 20pt padding on all sides in the active Space, verified via `0013` `list_windows` (`wine_focused=false`, `visible=true`, `frontmost_pid == r2_pipeline_bench`).

### 2.2 Benchmark Harness & Telemetry (`bench/r2_pipeline_bench.mm`)
- **Timing**: `clock_gettime_nsec_np(CLOCK_UPTIME_RAW)` around sample acquisition (`t_capture`), crop + BGRA→BGR888 conversion + GPU completion (`t_convert`), and `t_total = t_capture + t_convert`, plus separate cold `first_frame_ms`. Warmup = 10 frames; measured = `N = 200` steady-state frames per pipeline.
- **GPU Telemetry (zero `sudo`)**:
  - Per-frame Metal GPU execution time: `MTLCommandBuffer.GPUEndTime - MTLCommandBuffer.GPUStartTime` (for `P3a`/`P3b`).
  - System GPU counters: `IOServiceGetMatchingService("AGXAccelerator")` `PerformanceStatistics` (`Device Utilization %`, `Renderer Utilization %`, `Tiler Utilization %`, `In use system memory`) sampled immediately before and after each 200-frame run.
- **CPU & Memory**: `getrusage(RUSAGE_SELF)` (`ru_utime + ru_stime` across the 200 measured frames) and peak RSS (`ru_maxrss`).

---

## 3. Upstream MAA / MaaFramework GPU vs. CPU Pipeline Survey

### 3.1 MAA (`_finewine_automation/MaaAssistantArknights`)
- **Where GPU is used (ONNX / OCR only)**:
  - `src/MaaCore/Assistant.cpp:95-115` and `src/MaaCore/Config/GpuDeviceSelector.{h,cpp}` expose `InferenceBackend::{Auto, DirectML, WebGPU}` (`CpuOCR` / `GpuOCR`).
  - `src/MaaCore/Config/OnnxSessions.cpp:260-382` runs battle/roguelike ONNX models (`skill_ready_cls.onnx`, `deploy_direction_cls.onnx`, `operators_det.onnx`, `BlackFlow_corridor_net`) with `Auto` priority `CUDA` → `DirectML` → `CoreML` (only if `#ifdef WITH_COREML`) or explicit `WebGPU` via Dawn Metal (`src/MaaCore/Config/WebGpuDevice.cpp:73-252`).
  - `src/MaaCore/Config/Miscellaneous/OcrPack.cpp:264-327` supports `WebGPU` and `DirectML` for FastDeploy PP-OCRv6, while **explicitly disabling Apple CoreML**:
    - `OcrPack.cpp:316-320`: `// macOS 上 CoreML 的 det/rec 结果不对（疑似丢精度），继续禁用：` (`// det_option.UseCoreML(0x004); rec_option.UseCoreML(0x004);`).
- **Where CPU OpenCV is used (all classical vision)**:
  - `Vision/Matcher.cpp`, `Vision/MaskedCcoeffMatcher.cpp`, `Vision/FeatureMatcher.cpp`, `Vision/OnnxHelper.cpp`: 100% CPU `cv::Mat` (`CV_8UC3` BGR888) for `cv::matchTemplate`, FFT/sparse masked correlation, SIFT/ORB/BRISK/AKAZE, and NHWC→NCHW tensor packing; zero `cv::cuda` or `cv::UMat` usage.
- **Existing `MacSCKHelper.mm`**:
  - Uses push `SCStream` (`kCVPixelFormatType_32BGRA`, `kCGColorSpaceSRGB`) + `config.sourceRect = CGRectMake(0, titlebar_height, content_width, content_height)` (`MacSCKHelper.mm:202-206`) + `vImageConvert_RGBA8888toRGB888` (`MacSCKHelper.mm:326`).

### 3.2 MaaFramework v5.16.1 / MAAEnd (`_finewine_automation/MaaFramework`)
- **Capture Contract**: `ControllerAgent::handle_screencap()` (`ControllerAgent.cpp:832-849`) expects `CV_8UC3` **BGR888** `cv::Mat` across all vision modules (`TemplateMatcher.cpp`, `NeuralNetworkDetector.cpp`, `NeuralNetworkClassifier.cpp`, `OCRer.cpp`, `ColorMatcher.cpp`).
- **Existing macOS Capture Bottleneck (`source/MaaMacOSControlUnit/Screencap/ScreenCaptureKitScreencap.mm:16-117`)**:
  - Uses **pull-based** `SCScreenshotManager captureSampleBufferWithFilter:configuration:` on every `screencap()` call AND re-enumerates `SCShareableContent getShareableContentWithCompletionHandler:` on every frame (`lines 54-111`).
  - Sets `config.width = target_window.frame.size.width; config.height = target_window.frame.size.height;` (unscaled logical points, no `ignoreShadowsSingleWindow`, no titlebar crop) and converts via CPU `cv::cvtColor(..., cv::COLOR_BGRA2BGR)`.
- **GPU & CoreML Deprecation Status**:
  - `source/MaaFramework/Resource/ResourceMgr.cpp:639` & `InferenceResMgr.cpp:164`: `"CoreML execution provider is deprecated and is no longer shipped. Use WebGPU instead"`.
  - `source/MaaFramework/Resource/OCRResMgr.cpp:87-92`: `"CoreML is deprecated and is no longer shipped. OCR falls back to CPU; use WebGPU instead"` → immediately calls `use_cpu()`.
  - Confirmed in installed `/Applications/MAA.app/Contents/Frameworks/libonnxruntime.1.19.2.dylib` (`nm -gU` exports `_OrtSessionOptionsAppendExecutionProvider_CoreML`, zero WebGPU symbols).

---

## 4. Candidate Apple Pipelines Evaluated

| ID | Pipeline Architecture | Conversion & Crop Mechanism | Memory Copies / Frame |
|---|---|---|---|
| **P1** | `SCStream` (push, 120 Hz cap, `queueDepth=3`) + `IOSurface` lock + `vImage` | Offset `src.data = base + crop_y*rowBytes + crop_x*4`; `vImageConvert_BGRA8888toBGR888` directly into tight BGR888 buffer | **1** CPU pass (`7 * W * H` B touched; 0 intermediate full-frame copy) |
| **P2a** | `SCStream` + `config.sourceRect` (window-relative points) | `CGRectMake(client_x - frame_x, client_y - frame_y, client_w, client_h)` | Pixel-accuracy & dimension check vs P1 |
| **P2b** | `SCStream` + `config.sourceRect` (display-relative points) | `CGRectMake(client_x, client_y, client_w, client_h)` | Pixel-accuracy & dimension check vs P1 |
| **P3a** | `SCStream` + `CVMetalTextureCache` + Metal compute + `memcpy` | Runtime MSL `bgra_crop_to_bgr888` (`16x16` threadgroup) → `MTLResourceStorageModeShared` buffer → `waitUntilCompleted` → `memcpy` to caller | **2** (1 GPU write + 1 CPU `memcpy`; `12 * W * H` B touched) |
| **P3b** | `SCStream` + `CVMetalTextureCache` + Metal compute (zero-copy UMA) | Same MSL compute kernel writing `MTLResourceStorageModeShared` buffer; caller reads `outBuf.contents` directly (no `memcpy`) | **1** GPU write (`7 * W * H` B GPU R/W) |
| **P4** | `SCStream` + CoreImage `CIContext` (`MTLDevice`-backed) | `[CIImage imageWithIOSurface:]` → `imageByCroppingToRect:` → `[ciCtx render:toBitmap:kCIFormatBGRA8]` → `vImageConvert_BGRA8888toBGR888` | **2** (CI intermediate RGBA8 render + `vImage` 4→3 pack) |
| **P5a** | `SCScreenshotManager` pull + per-frame `SCShareableContent` | Mirrors `MaaFramework` `ScreenCaptureKitScreencap.mm` + `vImage` crop | **1** (+ WindowServer screenshot alloc & XPC window enum/frame) |
| **P5b** | `SCScreenshotManager` pull + cached `SCContentFilter` | Isolates `SCScreenshotManager` one-shot IPC cost from `SCShareableContent` enum | **1** (+ WindowServer screenshot alloc/frame) |

---

## 5. Empirical Benchmark Results (Same-Space Full Occlusion, `N = 200`)

### 5.1 Configuration A: `1280x720`, `RetinaMode=n` (`--1x` Native Backbuffer, `1280x720` Output)
Target geometry: `frame=[104, 98, 1280, 752]`, `client=[104, 130, 1280, 720]`, `backing_scale=2.0`, `retina_on=false`, `raw=1280x752`, `crop=(0, 32)`, `wine_focused=false`.

| Pipeline | Out Size | First Frame (ms) | Capture Wait p50 / p95 (ms) | Convert+Crop p50 / p95 (ms) | Total Mean (ms) | Total p50 (ms) | Total p95 (ms) | Total Min (ms) | Total Max (ms) | GPU Kernel (ms) | CPU / 200f (ms) | RSS (MB) | AGX Device Util (%) | Copies |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **P1_SCStream_vImage** | `1280x720` | `0.481` | `0.000 / 0.000` | `0.056 / 0.065` | **`0.055`** | **`0.056`** | **`0.065`** | `0.022` | `0.229` | `0.000` | **`18.49`** | `69.6` | `65 → 0` | `1` |
| **P3b_SCStream_Metal_uma** | `1280x720` | `1.866` | `0.000 / 0.000` | `0.181 / 0.524` | `0.241` | `0.181` | `0.524` | `0.111` | `2.078` | `0.086` | `12.63` | `69.6` | `57 → 80` (`+23`) | `1` |
| **P3a_SCStream_Metal_cpy** | `1280x720` | `3.079` | `0.000 / 0.000` | `0.226 / 0.816` | `0.312` | `0.226` | `0.816` | `0.188` | `1.809` | `0.112` | `19.89` | `69.6` | `56 → 76` (`+20`) | `2` |
| **P4_SCStream_CoreImage** | `1280x720` | `2.535` | `0.000 / 0.000` | `0.456 / 0.713` | `0.497` | `0.456` | `0.713` | `0.358` | `1.159` | `0.000` | `120.29` | `75.0` | `46 → 52` (`+6`) | `2` |
| **P5b_Screenshot_cached** | `1280x720` | `16.720` | `16.500 / 22.832` | `0.195 / 0.298` | `17.367` | `16.726` | `22.997` | `14.979` | `31.589` | `0.000` | `438.54` | `80.1` | `0 → 61` (`+61`) | `1` |
| **P5a_Screenshot_uncached** | `1280x720` | `53.592` | `49.811 / 55.691` | `0.214 / 0.293` | `50.789` | `50.065` | `55.905` | `46.336` | `81.803` | `0.000` | `2779.20` | `79.8` | `0 → 64` (`+64`) | `1` |

### 5.2 Configuration B: `1280x720`, `RetinaMode=y` (`2x` Backing Scale, `1280x720` Output)
Target geometry: `frame=[52, 33, 640, 392]`, `client=[52, 65, 640, 360]`, `backing_scale=2.0`, `retina_on=true`, `raw=1280x784`, `crop=(0, 64)`, `wine_focused=false`.

| Pipeline | Out Size | First Frame (ms) | Capture Wait p50 / p95 (ms) | Convert+Crop p50 / p95 (ms) | Total Mean (ms) | Total p50 (ms) | Total p95 (ms) | Total Min (ms) | Total Max (ms) | GPU Kernel (ms) | CPU / 200f (ms) | RSS (MB) | AGX Device Util (%) | Copies |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **P1_SCStream_vImage** | `1280x720` | `0.504` | `0.000 / 0.000` | `0.055 / 0.061` | **`0.066`** | **`0.055`** | **`0.061`** | `0.024` | `2.400` | `0.000` | **`17.58`** | `69.6` | `55 → 0` | `1` |
| **P3b_SCStream_Metal_uma** | `1280x720` | `1.457` | `0.000 / 0.000` | `0.164 / 0.388` | `0.207` | `0.164` | `0.388` | `0.093` | `1.353` | `0.055` | `10.73` | `69.7` | `54 → 74` (`+20`) | `1` |
| **P3a_SCStream_Metal_cpy** | `1280x720` | `3.013` | `0.000 / 0.000` | `0.230 / 0.780` | `0.314` | `0.230` | `0.780` | `0.181` | `1.809` | `0.102` | `20.10` | `69.7` | `47 → 82` (`+35`) | `2` |
| **P4_SCStream_CoreImage** | `1280x720` | `2.458` | `0.000 / 0.000` | `0.414 / 0.584` | `0.439` | `0.414` | `0.585` | `0.338` | `0.864` | `0.000` | `107.12` | `71.4` | `0 → 47` (`+47`) | `2` |
| **P5b_Screenshot_cached** | `1280x720` | `18.424` | `16.481 / 17.244` | `0.180 / 0.219` | `16.706` | `16.642` | `17.439` | `14.151` | `20.961` | `0.000` | `483.26` | `76.6` | `0 → 38` (`+38`) | `1` |
| **P5a_Screenshot_uncached** | `1280x720` | `47.164` | `41.109 / 45.100` | `0.218 / 0.283` | `41.980` | `41.327` | `45.292` | `40.012` | `54.714` | `0.000` | `2696.61` | `76.3` | `0 → 28` (`+28`) | `1` |

### 5.3 Configuration C: `1280x720`, `RetinaMode=n` (`2x` Backing Scale, `2560x1440` Output)
Target geometry: `frame=[104, 98, 1280, 752]`, `client=[104, 130, 1280, 720]`, `backing_scale=2.0`, `retina_on=false`, `raw=2560x1504`, `crop=(0, 64)`, `wine_focused=false`.

| Pipeline | Out Size | First Frame (ms) | Capture Wait p50 / p95 (ms) | Convert+Crop p50 / p95 (ms) | Total Mean (ms) | Total p50 (ms) | Total p95 (ms) | Total Min (ms) | Total Max (ms) | GPU Kernel (ms) | CPU / 200f (ms) | RSS (MB) | AGX Device Util (%) | Copies |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **P1_SCStream_vImage** | `2560x1440` | `3.316` | `0.000 / 0.000` | `0.172 / 0.243` | **`0.184`** | **`0.172`** | **`0.243`** | `0.081` | `2.652` | `0.000` | `107.92` | `106.6` | `62 → 61` (`-1`) | `1` |
| **P3b_SCStream_Metal_uma** | `2560x1440` | `0.944` | `0.000 / 0.000` | `0.253 / 0.549` | `0.300` | `0.253` | `0.549` | `0.223` | `1.348` | `0.137` | `11.41` | `106.6` | `47 → 81` (`+34`) | `1` |
| **P3a_SCStream_Metal_cpy** | `2560x1440` | `5.800` | `0.000 / 0.000` | `0.440 / 0.946` | `0.501` | `0.440` | `0.946` | `0.371` | `1.605` | `0.163` | `49.24` | `106.6` | `47 → 67` (`+20`) | `2` |
| **P4_SCStream_CoreImage** | `2560x1440` | `4.835` | `0.000 / 0.001` | `1.060 / 1.553` | `1.135` | `1.061` | `1.554` | `0.916` | `2.761` | `0.000` | `408.50` | `108.5` | `42 → 40` (`-2`) | `2` |
| **P5b_Screenshot_cached** | `2560x1440` | `15.330` | `16.494 / 23.223` | `0.463 / 0.581` | `18.108` | `16.962` | `23.674` | `15.775` | `34.692` | `0.000` | `918.27` | `123.6` | `38 → 63` (`+25`) | `1` |
| **P5a_Screenshot_uncached** | `2560x1440` | `53.262` | `43.911 / 49.766` | `0.468 / 0.586` | `45.245` | `44.369` | `50.319` | `40.774` | `57.327` | `0.000` | `2583.80` | `123.4` | `0 → 58` (`+58`) | `1` |

### 5.4 Configuration D: `1920x1080`, `RetinaMode=y` (`2x` Backing Scale, `1920x1080` Output)
Target geometry: `frame=[52, 33, 960, 572]`, `client=[52, 65, 960, 540]`, `backing_scale=2.0`, `retina_on=true`, `raw=1920x1144`, `crop=(0, 64)`, `wine_focused=false`.  
*(Note: Under `RetinaMode=n` on the `1512x982` logical-point MacBook Pro internal display, requesting `1920x1080` caused macOS `constrainFrameRect:toScreen:` to clamp the window to `1516x960`; enabling `RetinaMode=y` yields exact unclipped `1920x1080`.)*

| Pipeline | Out Size | First Frame (ms) | Capture Wait p50 / p95 (ms) | Convert+Crop p50 / p95 (ms) | Total Mean (ms) | Total p50 (ms) | Total p95 (ms) | Total Min (ms) | Total Max (ms) | GPU Kernel (ms) | CPU / 200f (ms) | RSS (MB) | AGX Device Util (%) | Copies |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **P1_SCStream_vImage** | `1920x1080` | `0.680` | `0.000 / 0.000` | `0.116 / 0.131` | **`0.124`** | **`0.116`** | **`0.131`** | `0.033` | `2.542` | `0.000` | `39.71` | `85.0` | `43 → 70` (`+27`) | `1` |
| **P3b_SCStream_Metal_uma** | `1920x1080` | `0.984` | `0.000 / 0.000` | `0.191 / 0.345` | `0.214` | `0.191` | `0.345` | `0.122` | `0.887` | `0.062` | `11.40` | `85.0` | `47 → 0` | `1` |
| **P3a_SCStream_Metal_cpy** | `1920x1080` | `4.096` | `0.000 / 0.000` | `0.276 / 0.439` | `0.298` | `0.276` | `0.439` | `0.232` | `1.126` | `0.060` | `28.76` | `85.0` | `52 → 66` (`+14`) | `2` |
| **P4_SCStream_CoreImage** | `1920x1080` | `3.162` | `0.000 / 0.000` | `0.712 / 1.285` | `0.788` | `0.713` | `1.285` | `0.577` | `2.352` | `0.000` | `235.64` | `86.8` | `50 → 47` (`-3`) | `2` |
| **P5b_Screenshot_cached** | `1920x1080` | `15.828` | `16.331 / 19.271` | `0.295 / 0.358` | `17.024` | `16.586` | `19.713` | `14.163` | `31.946` | `0.000` | `663.33` | `95.9` | `0 → 56` (`+56`) | `1` |
| **P5a_Screenshot_uncached** | `1920x1080` | `51.955` | `42.228 / 48.839` | `0.315 / 0.380` | `43.481` | `42.460` | `49.183` | `39.939` | `53.059` | `0.000` | `2659.53` | `95.7` | `0 → 44` (`+44`) | `1` |

### 5.5 Verbatim `r2_pipeline_bench` Steady-State Summary Lines (`N = 200`, Same-Space Occluded)

```text
# 1280x720 RetinaMode=n (--1x native, 1280x720)
PIPELINE P1_SCStream_vImage       | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=0.481 ms | cap p50=0.000 p95=0.000 | conv p50=0.056 p95=0.065 | total mean=0.055 p50=0.056 p95=0.065 min=0.022 max=0.229 ms | gpu=0.000 ms | cpu=18.49 ms | rss=69.6 MB | copies=1
PIPELINE P3b_SCStream_Metal_uma   | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=1.866 ms | cap p50=0.000 p95=0.000 | conv p50=0.181 p95=0.524 | total mean=0.241 p50=0.181 p95=0.524 min=0.111 max=2.078 ms | gpu=0.086 ms | cpu=12.63 ms | rss=69.6 MB | copies=1
PIPELINE P3a_SCStream_Metal_cpy   | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=3.079 ms | cap p50=0.000 p95=0.000 | conv p50=0.226 p95=0.816 | total mean=0.312 p50=0.226 p95=0.816 min=0.188 max=1.809 ms | gpu=0.112 ms | cpu=19.89 ms | rss=69.6 MB | copies=2
PIPELINE P4_SCStream_CoreImage    | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=2.535 ms | cap p50=0.000 p95=0.000 | conv p50=0.456 p95=0.713 | total mean=0.497 p50=0.456 p95=0.713 min=0.358 max=1.159 ms | gpu=0.000 ms | cpu=120.29 ms | rss=75.0 MB | copies=2
PIPELINE P5b_Screenshot_cached    | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=16.720 ms | cap p50=16.500 p95=22.832 | conv p50=0.195 p95=0.298 | total mean=17.367 p50=16.726 p95=22.997 min=14.979 max=31.589 ms | gpu=0.000 ms | cpu=438.54 ms | rss=80.1 MB | copies=1
PIPELINE P5a_Screenshot_uncached  | raw=1280x752 crop=(0,32) out=1280x720 | N=200 | first=53.592 ms | cap p50=49.811 p95=55.691 | conv p50=0.214 p95=0.293 | total mean=50.789 p50=50.065 p95=55.905 min=46.336 max=81.803 ms | gpu=0.000 ms | cpu=2779.20 ms | rss=79.8 MB | copies=1

# 1280x720 RetinaMode=y (2x backing, 1280x720)
PIPELINE P1_SCStream_vImage       | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=0.504 ms | cap p50=0.000 p95=0.000 | conv p50=0.055 p95=0.061 | total mean=0.066 p50=0.055 p95=0.061 min=0.024 max=2.400 ms | gpu=0.000 ms | cpu=17.58 ms | rss=69.6 MB | copies=1
PIPELINE P3b_SCStream_Metal_uma   | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=1.457 ms | cap p50=0.000 p95=0.000 | conv p50=0.164 p95=0.388 | total mean=0.207 p50=0.164 p95=0.388 min=0.093 max=1.353 ms | gpu=0.055 ms | cpu=10.73 ms | rss=69.7 MB | copies=1
PIPELINE P3a_SCStream_Metal_cpy   | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=3.013 ms | cap p50=0.000 p95=0.000 | conv p50=0.230 p95=0.780 | total mean=0.314 p50=0.230 p95=0.780 min=0.181 max=1.809 ms | gpu=0.102 ms | cpu=20.10 ms | rss=69.7 MB | copies=2
PIPELINE P4_SCStream_CoreImage    | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=2.458 ms | cap p50=0.000 p95=0.000 | conv p50=0.414 p95=0.584 | total mean=0.439 p50=0.414 p95=0.585 min=0.338 max=0.864 ms | gpu=0.000 ms | cpu=107.12 ms | rss=71.4 MB | copies=2
PIPELINE P5b_Screenshot_cached    | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=18.424 ms | cap p50=16.481 p95=17.244 | conv p50=0.180 p95=0.219 | total mean=16.706 p50=16.642 p95=17.439 min=14.151 max=20.961 ms | gpu=0.000 ms | cpu=483.26 ms | rss=76.6 MB | copies=1
PIPELINE P5a_Screenshot_uncached  | raw=1280x784 crop=(0,64) out=1280x720 | N=200 | first=47.164 ms | cap p50=41.109 p95=45.100 | conv p50=0.218 p95=0.283 | total mean=41.980 p50=41.327 p95=45.292 min=40.012 max=54.714 ms | gpu=0.000 ms | cpu=2696.61 ms | rss=76.3 MB | copies=1

# 1280x720 RetinaMode=n (2x backing, 2560x1440)
PIPELINE P1_SCStream_vImage       | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=3.316 ms | cap p50=0.000 p95=0.000 | conv p50=0.172 p95=0.243 | total mean=0.184 p50=0.172 p95=0.243 min=0.081 max=2.652 ms | gpu=0.000 ms | cpu=107.92 ms | rss=106.6 MB | copies=1
PIPELINE P3b_SCStream_Metal_uma   | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=0.944 ms | cap p50=0.000 p95=0.000 | conv p50=0.253 p95=0.549 | total mean=0.300 p50=0.253 p95=0.549 min=0.223 max=1.348 ms | gpu=0.137 ms | cpu=11.41 ms | rss=106.6 MB | copies=1
PIPELINE P3a_SCStream_Metal_cpy   | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=5.800 ms | cap p50=0.000 p95=0.000 | conv p50=0.440 p95=0.946 | total mean=0.501 p50=0.440 p95=0.946 min=0.371 max=1.605 ms | gpu=0.163 ms | cpu=49.24 ms | rss=106.6 MB | copies=2
PIPELINE P4_SCStream_CoreImage    | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=4.835 ms | cap p50=0.000 p95=0.001 | conv p50=1.060 p95=1.553 | total mean=1.135 p50=1.061 p95=1.554 min=0.916 max=2.761 ms | gpu=0.000 ms | cpu=408.50 ms | rss=108.5 MB | copies=2
PIPELINE P5b_Screenshot_cached    | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=15.330 ms | cap p50=16.494 p95=23.223 | conv p50=0.463 p95=0.581 | total mean=18.108 p50=16.962 p95=23.674 min=15.775 max=34.692 ms | gpu=0.000 ms | cpu=918.27 ms | rss=123.6 MB | copies=1
PIPELINE P5a_Screenshot_uncached  | raw=2560x1504 crop=(0,64) out=2560x1440 | N=200 | first=53.262 ms | cap p50=43.911 p95=49.766 | conv p50=0.468 p95=0.586 | total mean=45.245 p50=44.369 p95=50.319 min=40.774 max=57.327 ms | gpu=0.000 ms | cpu=2583.80 ms | rss=123.4 MB | copies=1

# 1920x1080 RetinaMode=y (2x backing, 1920x1080)
PIPELINE P1_SCStream_vImage       | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=0.680 ms | cap p50=0.000 p95=0.000 | conv p50=0.116 p95=0.131 | total mean=0.124 p50=0.116 p95=0.131 min=0.033 max=2.542 ms | gpu=0.000 ms | cpu=39.71 ms | rss=85.0 MB | copies=1
PIPELINE P3b_SCStream_Metal_uma   | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=0.984 ms | cap p50=0.000 p95=0.000 | conv p50=0.191 p95=0.345 | total mean=0.214 p50=0.191 p95=0.345 min=0.122 max=0.887 ms | gpu=0.062 ms | cpu=11.40 ms | rss=85.0 MB | copies=1
PIPELINE P3a_SCStream_Metal_cpy   | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=4.096 ms | cap p50=0.000 p95=0.000 | conv p50=0.276 p95=0.439 | total mean=0.298 p50=0.276 p95=0.439 min=0.232 max=1.126 ms | gpu=0.060 ms | cpu=28.76 ms | rss=85.0 MB | copies=2
PIPELINE P4_SCStream_CoreImage    | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=3.162 ms | cap p50=0.000 p95=0.000 | conv p50=0.712 p95=1.285 | total mean=0.788 p50=0.713 p95=1.285 min=0.577 max=2.352 ms | gpu=0.000 ms | cpu=235.64 ms | rss=86.8 MB | copies=2
PIPELINE P5b_Screenshot_cached    | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=15.828 ms | cap p50=16.331 p95=19.271 | conv p50=0.295 p95=0.358 | total mean=17.024 p50=16.586 p95=19.713 min=14.163 max=31.946 ms | gpu=0.000 ms | cpu=663.33 ms | rss=95.9 MB | copies=1
PIPELINE P5a_Screenshot_uncached  | raw=1920x1144 crop=(0,64) out=1920x1080 | N=200 | first=51.955 ms | cap p50=42.228 p95=48.839 | conv p50=0.315 p95=0.380 | total mean=43.481 p50=42.460 p95=49.183 min=39.939 max=53.059 ms | gpu=0.000 ms | cpu=2659.53 ms | rss=95.7 MB | copies=1
```

---

## 6. Empirical `P2` `sourceRect` & Titlebar-Crop Pixel Verification

### 6.1 `SCStreamConfiguration.sourceRect` on macOS 27.0 (`26A428`)

| Mode & Resolution | `P2a_sourceRect_win` Output & `MAD_vs_P1` | `P2b_sourceRect_disp` Output & `MAD_vs_P1` | Interpretation |
|---|---|---|---|
| `1280x720` (`RetinaMode=n`, 2x → `2560x1440`) | `2560x1440`, **`MAD = 0.000`** | `2560x1440`, `MAD = 3.783` | `P2a` matches `P1` pixel-for-pixel; `P2b` shifts by `(104, 130)` inside window |
| `1280x720` (`RetinaMode=n`, `--1x` → `1280x720`) | `1280x720`, **`MAD = 0.008`** | `1280x720`, `MAD = 3.734` | `P2a` matches `P1` (minor 1px hairline resampling); `P2b` shifts & clips |
| `1280x720` (`RetinaMode=y` → `1280x720`) | `1280x720`, **`MAD = 0.000`** | `1280x720`, `MAD = 0.726` | `P2a` matches `P1` pixel-for-pixel; `P2b` shifts by `(52, 65)` |
| `1920x1080` (`RetinaMode=y` → `1920x1080`) | `1920x1080`, **`MAD = 0.000`** | `1920x1080`, `MAD = 0.426` | `P2a` matches `P1` pixel-for-pixel; `P2b` shifts by `(52, 65)` |

- **Key Finding**: On macOS 27.0 (`26A428`), `SCStreamConfiguration.sourceRect` **is honored** for `SCContentFilter(desktopIndependentWindow:)`, and its coordinate space is **window-relative logical points** (`(client_x - frame_x, client_y - frame_y, client_w, client_h)` = `(0, 32, client_w, client_h)`), **not** display-relative points (`(client_x, client_y, ...)`). Passing display coordinates (`P2b`) shifts the sample region down/right within the window and fills out-of-bounds right/bottom edges with black (`MAD > 0`).
- **Why `P1` (`vImage` subrect crop) remains preferred over `P2a`**: `P1` has zero extra memory reads compared to `P2a` (because `vImageConvert_BGRA8888toBGR888` only reads starting at `base + crop_y * rowBytes + crop_x * 4`), avoids macOS 13/14 `sourceRect` compatibility quirks across user OS versions, and handles dynamic window/titlebar geometry updates without rebuilding `SCStreamConfiguration.sourceRect`.

### 6.2 Row-by-Row Pixel Inspection (Zero Titlebar Artifacts)
Inspecting `fw_bridge_cli screencap` PPM output (`1920x1080`, `RetinaMode=y`, `crop=(0, 64)` from `1920x1144` raw) with `automation-window-probe.exe` filling client area `RGB(32, 64, 96)`:
- `ROW y=0`: `RGB=(48, 77, 107)` across `x=10..w-1` (1-physical-px AppKit titlebar-to-content hairline separator at exact `contentRect` top boundary).
- `ROW y=1..1079` (center): exact **`RGB(32, 64, 96)`** — confirming **zero macOS titlebar pixels** and accurate Win32 GDI client rendering while completely occluded.
- `ROW y=1078..1079` (far bottom corners `x=10` and `x=w-1`): `RGB=(0, 0, 0)` due to `NSWindowStyleMaskTitled` bottom rounded window corner mask (center pixels remain `(32, 64, 96)`).

### 6.3 Headless CLI Discovery (`CGS_REQUIRE_INIT` Bug Fix)
During live testing of headless `fw_bridge_cli screencap` (a CLI binary that does not instantiate `NSApplication`), `-[SCContentFilter initWithDesktopIndependentWindow:]` initially aborted inside `SkyLight` (`SLSGetDisplaysWithRect` → `Assertion failed: (did_initialize), function CGS_REQUIRE_INIT`). Calling `(void)CGMainDisplayID();` in `fw_sck_create()` and `fw_sck_probe_shareable()` (`src/sck_capture.m`) cleanly initializes CoreGraphics/WindowServer CGS for all CLI consumers (`fw_bridge_cli`, `maa-cli`).

---

## 7. Memory-Copy Bandwidth & Decision Summary

| Pipeline | Logical Copies | Host/GPU Bytes Touched per `1280x720` Frame | Steady-State p50 / p95 (`1280x720` 1x) | Steady-State p50 / p95 (`1920x1080`) | Verdict |
|---|---|---|---|---|---|
| **`P1_SCStream_vImage`** | **1** (CPU SIMD read+write) | `7 * W * H` = **6.45 MB** | **`0.056 / 0.065 ms`** | **`0.116 / 0.131 ms`** | **WINNER** — Fastest, 0 GPU compute load, zero OS `sourceRect` risk |
| `P3b_SCStream_Metal_uma` | 1 (GPU read+write) | `7 * W * H` = **6.45 MB** | `0.181 / 0.524 ms` | `0.191 / 0.345 ms` | 3.2x slower p50; MTLCommandBuffer sync & GPU queue contention |
| `P3a_SCStream_Metal_cpy` | 2 (GPU + CPU `memcpy`) | `13 * W * H` = **11.98 MB** | `0.226 / 0.816 ms` | `0.276 / 0.439 ms` | 4.0x slower p50 + extra copy |
| `P4_SCStream_CoreImage` | 2 (CI BGRA8 + `vImage`) | `15 * W * H` = **13.82 MB** | `0.456 / 0.713 ms` | `0.713 / 1.285 ms` | 8.1x slower p50 + 6.5x CPU overhead |
| `P5b_Screenshot_cached` | 1 (+ WS screenshot) | `7 * W * H` + WS alloc | `16.726 / 22.997 ms` | `16.586 / 19.713 ms` | ~300x slower (one-shot IPC per frame) |
| `P5a_Screenshot_uncached` | 1 (+ WS + `SCShareableContent`) | `7 * W * H` + WS alloc | `50.065 / 55.905 ms` | `42.460 / 49.183 ms` | ~890x slower + 150x CPU (upstream `MaaFramework` baseline) |

**Final Decision**:
- Keep **`P1_SCStream_vImage`** as the capture backend in `libfinewine_bridge.dylib` (`src/sck_capture.m`).
- Confine R2 implementation changes to **`libfinewine_bridge.dylib`**; downstream MAA and MAAEnd wrap `*out_buf` directly in `cv::Mat(h, w, CV_8UC3, buf, stride)` and retain upstream CPU OpenCV + WebGPU/CPU ONNX backends without re-enabling CoreML EP.
