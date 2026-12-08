# skity 软件渲染 SIMD 加速层（SW ACCEL）——架构与 Highway Kernel 原理

本文档是 `src/render/sw/accel/` 加速层的完整设计说明，覆盖三部分内容：

1. **整体架构**：加速层在软件渲染管线中的位置、入口契约、门控与回退机制；
2. **Highway 多目标机制**：一份 kernel 源码如何被编译成多个 SIMD 目标并在运行时分派；
3. **Kernel 原理**：每族内核的数据布局、整数/浮点构造，以及与标量路径的位精确性证明思路。

演进历史、性能实测与决策过程记录在 `docs/CPU_RENDERER_RESEARCH.md`（M1b–M4 各节），本文只描述**当前终态**。文中的 `文件:行号` 以 `sw-raster-refactor` 分支 HEAD（`f515db5c`）为准。

---

## 目录

- [1. 总览](#1-总览)
- [2. 代码布局与构建](#2-代码布局与构建)
- [3. 整体架构](#3-整体架构)
- [4. Highway 多目标机制原理](#4-highway-多目标机制原理)
- [5. Kernel 原理](#5-kernel-原理)
- [6. 数值一致性契约](#6-数值一致性契约)
- [7. 验证与测试体系](#7-验证与测试体系)
- [8. 性能设计要点](#8-性能设计要点)
- [9. 如何新增一个 Kernel](#9-如何新增一个-kernel)
- [10. 附录](#10-附录)

---

## 1. 总览

### 1.1 ACCEL 是什么

ACCEL（`skity::sw_accel`，构建产物为静态库 `skity_sw_accel`）是软件渲染器（CPU
renderer）的 **SIMD 内核边车库（side-car kernel library）**：基于
[Highway](https://github.com/google/highway)（vendored 在 `third_party/highway`），
把软件管线中 **每像素热点** ——span 混色、shader 取色、字形 mask 合成、图像
filter 整图 pass——替换为向量化内核。

它对渲染器是**纯加速、零语义**的：

- 不引入新的渲染行为；每个内核都必须复现对应的标量路径（绝大多数**位精确**，
  少数经批准的有界容差，见[第 6 节](#6-数值一致性契约)）；
- 标量路径（`SWRenderTarget::BlendPixel` 链）保留在同一二进制内，既是回退路径
  也是**规范性语义锚点**；
- 任何一处不支持 / 保险丝熔断，渲染器就退回标量路径，输出不变。

### 1.2 四个接入深度

加速不在单一位置，而是按管线深度分四层接入：

| 深度 | 位置 | 加速内容 |
| --- | --- | --- |
| ① 光栅前端 | `sw_raster.cc` / `sw_coverage_row_buffer.cc` | u16 覆盖率行的累加 / 折叠 / 钳位（`AddCoverageRun` 等） |
| ② span 像素链 | `sw_span_brush.cc` / `sw_canvas.cc` | solid 填充、渐变 / 图像取色 + ColorFilter + 混色（本层为主体） |
| ③ 字形 mask 合成 | `sw_canvas.cc` `BlendGlyphMaskWindow` | A8 glyph mask × 常量色 / 渐变 / 图像（`BlendMaskRect` 等） |
| ④ 整图 pass | `sw_stack_blur.cc` / `sw_mipmap_chain.cc` / `src/effect/image_filter.cc` | StackBlur、Erode/Dilate、DropShadow tint、mipmap 降采样；注意④的服务对象包括 `src/render/sw` 之外的 effect 层 |

### 1.3 设计原则

1. **回退优先（fallback-first）**：入口函数对不支持的输入返回 `false` 且不触碰
   像素，由调用方走 legacy 标量路径。两条路径的输出必须一致（位精确或有界容差）。
2. **双层门控**：调用方查 `SWContext::AccelEnabled()`（进程级运行时开关，供
   A/B 对比），入口内查 `Available()`（Validate 保险丝，见
   [3.2](#32-双层门控运行时开关--validate-保险丝)）。kernel 本身不读上下文。
3. **POD 参数 + 整表提交**：每次绘制先解析出 POD 参数结构
   （`GradientParams` / `ImageParams` / `SolidBlitter`），然后**一次调用处理整个
   span 列表 / 矩形 / 行**，避免逐 span 的虚函数与重复资格判定。
4. **宽度泛型**：kernel 源码不含任何固定向量宽度，同一份代码在 128/256/512 位
   目标上实例化（见[第 4 节](#4-highway-多目标机制原理)）。
5. **可验证性**：启动时 Validate 保险丝对**实际分派到的 SIMD 目标**做已知答案
   自检；单测为每族 kernel 配独立标量参考镜像（见[第 7 节](#7-验证与测试体系)）。

---

## 2. 代码布局与构建

### 2.1 文件与职责

| 文件 | 行数 | 职责 |
| --- | --- | --- |
| `src/render/sw/accel/sw_accel.hpp` | 549 | 公共契约：全部入口函数、参数 POD、语义注释（每个入口的注释即接口规范） |
| `src/render/sw/accel/sw_accel.cpp` | 3820 | 多目标入口 TU：`HWY_EXPORT` 清单、`Select*` 分派、Validate 保险丝、span 编排（fused / staged / blit）、渐变 LUT 构建与缓存、标量 twin |
| `src/render/sw/accel/sw_accel_kernels.cc` | 4066 | **kernel 本体**。被 `foreach_target.h` 按 SIMD 目标重包含多次，绝不直接编译 |
| `src/render/sw/accel/sw_accel_switch.cc` | 28 | 运行时开关 `SetEnabled/IsEnabled`，**编译进 skity 目标**而非静态库（见下） |

### 2.2 CMake 布局（`CMakeLists.txt:187-268`，`cmake/Options.cmake:15-20`）

- 选项 `SKITY_SW_ACCEL`：`cmake_dependent_option`，依赖 `SKITY_SW_RENDERER`，
  默认 ON。OFF 时纯标量构建，所有调用点代码在 `#ifdef SKITY_SW_ACCEL` 内。
  这是**体积敏感打包的裁剪开关**；`third_party/highway` 缺失时自动强置 OFF。
- `skity_sw_accel` 是**静态库**，仅编 4 个源文件：Highway runtime 三件套
  （`hwy/targets.cc`、`hwy/per_target.cc`、`hwy/abort.cc`，负责 CPU 探测与分派
  表）+ `sw_accel.cpp`（多目标 TU）。Highway 的可选工具对象（timer/stats/
  profiler 等）不编。
- 非 MSVC 加 `-fvisibility=hidden`，把 `hwy` 命名空间留在库内；同时定义
  `SKITY_HIDE_CXX_API=1`，中和 `SKITY_API`（避免测试可执行文件导出符号、避免
  链入 `libskity.dll` 时把内部调用标记成 dllimport）。
- `skity` 目标 `PRIVATE` 链接 `skity_sw_accel`，并向消费者 `PUBLIC` 定义
  `SKITY_SW_ACCEL=1`。
- **运行时开关的归属**：`sw_accel_switch.cc` 加入 **skity 目标**。原因：测试 /
  bench 可执行文件静态链入 archive，若开关定义在 archive 里，它们会持有一份
  影子状态——A/B 两臂切换的是渲染器（libskity 内）永远不读的那份
  （`sw_accel_switch.cc:5-14` 注释）。放在 skity 里保证**每进程只有一个镜像**。
  从动态库导出的也只有这一对开关（`SW_ACCEL_API` = `SKITY_API`），供
  `example/common/sw/window_sw.cc:200-201` 的按键切换等开发工具使用。

### 2.3 目标裁剪（平台特定的两个坑）

- **MSVC（非 clang-cl）禁用 AVX2 目标**：`HWY_DISABLED_TARGETS=512`
  （`HWY_AVX2 = 1<<9`）。MSVC 没有逐函数 target 切换，多目标 TU 必须按基线
  ISA 编译，此时 MSVC 以 128 位建模向量状态——AVX2 内核里的每个 256 位值都要
  以两个 16B 半截停栈再合成 32B 重载，无法 store-forward，每次重建停顿
  ~15-20 周期（SrcOver 引擎每 8 像素迭代做三次）。实测 Core Ultra 7 255H 上
  AVX2 副本 0.5 Gpx/s，同一源码的 SSE4 副本 3.6 Gpx/s，因此分派回落 SSE4。
- **Clang < 19 定义 `HWY_HAVE_EVEX512=0`**：Clang ≥18 会请求 `evex512` 目标
  特性，但 19 之前不认识它，会把整个 target attribute 丢弃，进而破坏 AVX3
  块里的 inline-asm `v` 约束。
- clang-cl 不受 MSVC 规则影响（它用逐函数 target attribute，各目标副本按各自
  ISA 编译，AVX2 副本实测 145μs/pass vs SSE4 的 202μs，正常吃到收益）。

---

## 3. 整体架构

### 3.1 分层图

```
 Canvas 用户层（C++ / C API）
      │
      ▼
 SWCanvas  src/render/sw/sw_canvas.cc                绘制分发 / band 并行 / 字形计划
   ├── SWRaster + CoverageRowBuffer                   覆盖率前端（sw_raster.cc / sw_coverage_row_buffer.cc）
   ├── SWSpanBrush 族  sw_span_brush.cc               span 取色 → ColorFilter → 混色链
   ├── SWRenderTarget  sw_render_target.cc            标量语义锚点（刻意不加速）
   ├── SWStackBlur / SWMipmapChain                    整图 pass
   └── effect 层  src/effect/image_filter.cc          DropShadow tint / Erode / Dilate
      │   调用方：资格判定 + SWContext::AccelEnabled()（进程级运行时开关）
      ▼
 skity::sw_accel 入口层  src/render/sw/accel/sw_accel.cpp
      │   Available() 保险丝 → Select* 分派 → fused / staged / blit 编排 → 标量 twin
      │   HWY_DYNAMIC_DISPATCH（运行时 CPU 探测选目标）
      ▼
 Highway 多目标 kernel  src/render/sw/accel/sw_accel_kernels.cc
      │   同一份源码按 SSE4 / AVX2 / AVX3 / NEON … 各编译一份
      ▼
 Highway runtime  third_party/highway（targets.cc / per_target.cc / abort.cc）
```

关键性质：**依赖单向**。加速层只 include skity 头（`color_priv.hpp`、
`blend_mode_priv.hpp` 等），不反向依赖渲染器；渲染器把加速层当纯函数库用。

### 3.2 双层门控：运行时开关 + Validate 保险丝

- **第一层（调用方）**：`SWContext::Get()->AccelEnabled()`。`SWContext`
  （`include/skity/render/sw_context.hpp`）是进程级单例，原子 bool，默认开。
  每次绘制读取，切换在下一draw生效，无需重建 canvas。`sw_accel::SetEnabled/
  IsEnabled` 是它的薄代理。
- **第二层（archive 内）**：`Available()`（sw_accel.cpp:2317）。首次调用经
  `std::call_once` 执行 `ValidateOnce()`（sw_accel.cpp:958）：对**实际分派到的
  SIMD 目标**跑全部内核族的已知答案自检（见 [7.1](#71-validate-保险丝)）。任何
  一族失配 → `g_available` 永久为 false → 本进程所有入口返回 false / 走内置
  标量路径，渲染器整体退回 legacy。

**熔断的可观测性**：失配不是静默的——每个失败点经 `TripValidate(stage)` 记录
失败阶段，`LOGE` 一次性输出"阶段名 + 分派的 SIMD 目标（`hwy::TargetName`）+
已回退标量"，debug 构建再经 `DEBUG_CHECK` 直接 abort（把回归暴露成崩溃而非
帧率下降；release 保持回退）。宿主可随时查询：`UnavailableReason()`（nullptr
即健康）与 `DispatchedSimdTargetName()`（如 "AVX2"/"NEON"）。日志随
`SKITY_LOG` 编译开关整体生效/失效。

**保险丝的逃生舱（`SetValidateSkipped`）**：面向固定已验证硬件、或 knowingly
接受偏差换取保住加速路径的部署——跳过启动自检，内核直接运行。语义要点：
熔断检测的**不是**小容差问题（各族容差已烧进检查里），而是实现真故障
（lane 回卷、尾错位级别的花屏）；跳过 = 放弃这层检测与标量兜底。跳过本身
可感知：一次性 `LOGW` + `UnavailableReason()` 留下 `"validation skipped by
request"` 标记。开关状态存于 `SWContext::ValidateSkipped`（默认关），
`sw_accel::SetValidateSkipped/ValidateSkipped` 为导出代理；**必须在首次加速
绘制前设置**——检查每进程只跑一次，之后切换无效。

这个设计同时满足：热路径门控只花一次原子读；SIMD 实现错误在首次使用前就被
熔断，不会产生错误像素；A/B 性能与正确性对比可在同一二进制内切换。

### 3.3 入口点族谱

`sw_accel.hpp` 定义的公共入口按族组织（注释即规范）：

| 族 | 入口 | 消费方 |
| --- | --- | --- |
| solid | `FillSolidSpans` / `FillSolidRect`；预解析 `SolidBlitter` + `InitSolidBlitter` / `BlitSolidSpan` / `BlitSolidMaskRow` | sw_canvas.cc（填充直连 / 行直连路径 / 矩形与 DrawPaint） |
| 覆盖率前端 | `MulAlphaRow` / `AddCoverageRun` / `AddCoverageAlphas` / `ClampCoverageRow` | CoverageRowBuffer、raster clip、glyph clip 合成 |
| 渐变 | `GradientParams`（POD）→ `BuildGradientLUT` / `AcquireGradientLUT`（线程本地缓存）→ `FillGradientSpans` | `AcceleratedGradientColorBrush`、字形计划 |
| 图像 | `ImageParams`（POD，含 trilinear 第二层与色彩空间变换）→ `FillImageSpans` | `PixmapBrush`、字形计划 |
| ColorFilter | `ColorFilterParams` / `ApplyColorFilterRow` / `ApplyMatrixColorFilterRow` / `ApplyGammaColorFilterRow` | brush 的 filter 段、字形计划 |
| 字形 mask | `BlendMaskRect`（常量色）/ `FillGradientMask` / `FillImageMask`（shader 填充） | sw_canvas.cc `BlendGlyphMaskWindow` |
| 整图 pass | `StackBlurHorizontal/Vertical`、`TintShadowRows`、`MorphHorizontalRows/MorphVerticalRows`、`MipmapBoxLevel` | sw_stack_blur.cc、image_filter.cc、sw_mipmap_chain.cc |

`SupportsSolidMode` / `SupportsGradientMode` / `SupportsImageMode` 广告能力，
当前三者对**全部 BlendMode**（kClear…kLuminosity，含 kDst no-op）返回 true：
coeff 模式走整数 SIMD、可分离 advanced 模式走 f32 SIMD、跨通道 HSL 模式在内核
表背后保持标量循环。

### 3.4 回退语义的三种形态

1. **延迟回退（大多数入口）**：`FillSolidSpans` / `FillGradientSpans` /
   `FillImageSpans` / `BlendMaskRect` / StackBlur / Tint / Morph / MipBox 等
   返回 `false`（不触碰像素），调用方用 legacy 标量路径。
2. **内置标量 twin（不可延迟的入口）**：`FillGradientMask` / `FillImageMask`
   服务的字形任务是**延迟任务**，无法回头再走 legacy brush，所以加速不可用时
   由 archive 内的位精确标量孪生（`BlendGradientMaskReference` /
   `BlendImageMaskReference`）就地执行，返回值仍为 true。
3. **内置标量分支（行级小操作）**：`MulAlphaRow` / `AddCoverageRun` /
   `AddCoverageAlphas` / `ClampCoverageRow` 直接带标量循环回退，调用方无感。

### 3.5 内存字序与颜色约定

- 加速层只服务 **premul、ColorType::kRGBA 或 kBGRA** 的目标表面。
- 约定词：`PMColor` = `0xAARRGGBB`。**kBGRA 内存字与它相同**；kRGBA 内存字为
  `0xAABBGGRR`（字节序 R,G,B,A），需要 R/B 交换。
- 边界转换只在入口做一次：`PMColorToMemWord` / `MemWordToPMColor`
  （sw_accel.cpp:340-347）。
- **所有逐通道公式对通道对称**（alpha 固定在字节 3），因此向量引擎天然不区分
   两种字序——只有常量的字节序、LUT 条目序、以及 HSL 标量内核需要区分（后者
   提供无交换的 `*BGRA` 变体，见 [5.4](#54-hsl-模式标量内核)）。图像路径纹理与
   目标字序不一致时在 fetch 侧做 `SwapRBWords`。

### 3.6 coverage 语义（write-side，全链统一）

`cbe1b7be` 之后，span cover 与 glyph mask 字节统一按**写入侧（write-side）
语义**处理，等价于标量链的：

```
blended = PorterDuffBlend(src, dst, mode)      // 先以满 coverage 混色
out     = ApplyCoverage(blended, dst, cover)    // 再向 dst 插值
```

paint 的 global alpha 则在**颜色级**先折入 src（`MulDiv255Round`），与 cover
无关。三种 cover 载体对应三组内核：

- 常量 cover = 255：直接跑模式内核；
- 常量 cover < 255：kSrcOver 用融合的 `SolidRunSrcOverCoverKernel`；其它模式
  先分级混色再 `ApplyCoverRunKernel` 插值；
- 逐像素 A8 mask：kSrc/kSrcOver 用融合 `MaskRun*` 内核；其它模式分级混色后
  `ApplyMaskRunKernel` 插值。

### 3.7 执行形态：fused / staged / 1:1 blit

`FillGradientSpans` / `FillImageSpans` 内部按模式选择三种形态（sw_accel.cpp:
2781 / 2889）：

1. **fused（kSrc / kSrcOver，无 ColorFilter）**：取色与混色在**一趟**内完成，
   直接读写 dst，零中转。这是最高频路径（普通 UI 绘制绝大多数是 SrcOver）。
2. **staged（其余 26 个模式，或带 ColorFilter）**：先用 kSrc 取色内核把每段
   span（512px 一块，`kStagedChunk`，`alignas(64)` 栈缓冲）fetch 成稠密
   premul 颜色行（满 coverage、paint alpha 已折），再交给 `BlendStagedChunk`：
   - kSrc → `memcpy` / `apply_cover`；
   - kSrcOver → `VariableRunSrcOverKernel`（+cover 变体）；
   - HSL → 逐像素标量 `PorterDuffBlend`；
   - 其它 → `VariableRun*` 逐像素-src 引擎；
   - 部分 cover → 先在 dst 副本上混色，再 `apply_cover` 插值回 dst。

   行缓冲交接的意义：每块一次 blend 调用，而不是每像素一次虚分发。
3. **1:1 blit（`CanBlit1To1`，sw_accel.cpp:2116）**：轴对齐、精确 1:1（nearest
   要求缩放/平移精确；bilinear 额外要求 2 的幂尺寸使分数权重恰为 0，位精确）、
   无色彩空间变换、无 mip——直接按行取纹理数据，跳过全部采样数学。纹理已
   premul、无 paint alpha、无 filter、无字序差时连 staging 都省掉
   （`direct_texel_src`），纹理行直接作为 blend 的 src。

### 3.8 渐变 LUT 设计与缓存

**LUT（512 项）**是渐变加速的核心（Skia/blend2D CPU 渐变同款设计）：

- `BuildGradientLUT`（sw_accel.cpp:2653）把 legacy 停靠点链（tile 处理 → stop
  扫描 → lerp → `Color4fToColor` 截断量化 → 取整 premul）烘焙成 512 项
  premul 内存字表：`lut[i]` = 标量链在 `t = i/511` 处的结果；**最后一项存
  t→1 的左极限**（`1 - 2/4096`，在链自身的 nearly-zero 吸附带之外）——kRepeat
  在 t=1 处不连续（回卷到 colors[0]），跨接缝插值会把跳变抹进整个最后单元格。
- kernel 侧（[5.6](#56-渐变内核)）：`u = t·511`，`i0` 钳位，`frac8` 取整权重，
  相邻两项做带符号增量 lerp——与标量链的偏差**每通道 ≤ 2**（在 GPU 交叉容差
  内，这是唯一"非位精确"的主要路径，见[第 6 节](#6-数值一致性契约)）。
- **paint alpha 永不烘进 LUT**，kernel 在颜色级用 `RoundMul` 折——因此缓存
  键只含停靠点表 + tile 模式 + 字序。
- `AcquireGradientLUT`（sw_accel.cpp:2742）：**线程本地** 8 槽轮换缓存
  （FNV-1a 哈希快速拒绝 + 全表 memcmp 确认）。动画渐变（同停靠点、矩阵在动）
  跨帧复用同一槽。返回指针**只在当前线程、当前绘制内有效**（槽会被驱逐覆写），
  band 并行的字形任务必须每 worker 各取一次或把 2KB 表拷进任务里——
  `GlyphShaderPlan`（sw_canvas.cc:52-65）正是持有自己的 LUT 副本。

### 3.9 预解析与短路径

- `SolidBlitter`（sw_accel.hpp:89-113）：行直连路径每绘制一次
  `InitSolidBlitter`，把模式内核 / cover 内核 / mask 内核 / `needs_dst_copy`
  全部解析成函数指针，行级回调零重复分派。
- 短路径标量兜底：`BlitSolidSpan` 对 `len < 4` 的 AA 边缘小 span 直接标量混合
  （避免 staging 拷贝 + 间接跳转）；`FillSolidRect` 对 ≤16px 的行、kSrc 或不透明
  kSrcOver 直接字写入。这些不是回退语义的改变，只是小负载下的开销取舍。

---

## 4. Highway 多目标机制原理

### 4.1 `foreach_target.h` 重包含机制

`sw_accel.cpp` 是**多目标入口 TU**，文件头（sw_accel.cpp:5-13）：

```cpp
#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "src/render/sw/accel/sw_accel_kernels.cc"
#include "src/render/sw/accel/sw_accel.hpp"
...
#include <hwy/foreach_target.h>          // ← 每个 SIMD 目标重包含一次 kernel 文件
...
#include "src/render/sw/accel/sw_accel_kernels.cc"   // ← 直接包含：基线副本 + 分派表
```

工作方式：

1. `foreach_target.h` 对每个**启用的目标** T（由编译器能力、`HWY_DISABLED_TARGETS`
   等决定，如 x86 上的 SSE4/AVX2/AVX3、ARM 上的 NEON）：
   - 定义 `HWY_TARGET = T`；
   - 把 `HWY_TARGET_INCLUDE` 指向的文件**重新包含一次**；
   - 每次包含中，kernel 文件开头的 `namespace HWY_NAMESPACE` 展开为**唯一**
     命名空间（如 `skity::sw_accel::N_AVX2`），`HWY_BEFORE_NAMESPACE()` /
     `HWY_AFTER_NAMESPACE()` 在其前后压入/弹出该目标的编译器属性（GCC/Clang
     的 `#pragma GCC target` / `__attribute__((target(...)))`，MSVC/NEON 展开
     为空）——于是**同一份 kernel 源码被编译成多份，各自用各自的指令集**。
2. 循环结束后 `HWY_TARGET` 回落到**基线**（TU 的编译基线，如 SSE2/NEON）。
   sw_accel.cpp 随后**再直接 include 一次** kernel 文件：这份基线副本所在命名
   空间里，每个 kernel 名是普通符号，`HWY_EXPORT(Name)` 为其生成分派包装，
   `HWY_DYNAMIC_DISPATCH(Name)` 返回运行时选定目标的函数指针。

### 4.2 `HWY_EXPORT` / `HWY_DYNAMIC_DISPATCH` 运行时分派

- sw_accel.cpp:30-125 集中声明了 **92 个** `HWY_EXPORT(...)`：solid 34（16
  coeff/专用 + 10 advanced + 4 HSL + 4 HSL 的 BGRA 免交换变体，含 SrcOver 的
  cover 内核）、渐变 12（6 类型 × Src/SrcOver）、staged 逐像素-src 引擎与
  cover/mask/blit 行级共件 26、图像 4，以及 16 个 mask 与行级内核（blur/
  coverage/tint/morph/mip/ColorFilter/transform probe）。
- `HWY_DYNAMIC_DISPATCH(Name)` 的解析：Highway runtime（`targets.cc`）在进程
  首次使用时以 CPUID 探测 `SupportedTargets()`，从分派表中选出当前 CPU 支持
  的最优目标并原子缓存；此后 `HWY_DYNAMIC_DISPATCH` 只是按目标索引取函数
  指针（常量时间）。
- sw_accel.cpp 的 `SelectRunKernel` / `SelectGradientKernel` /
  `SelectVariableKernel` / `SelectImageKernel` / `SelectMaskKernel`
  （sw_accel.cpp:135-336）把 `(BlendMode, 字序, 渐变类型)` 映射为**类型化
  函数指针**（`RunKernelFn` 等 typedef）。一次解析、多次使用；返回 nullptr 即
  不支持 → 入口返回 false。
- **MSVC 条件表达式陷阱**：`HWY_DYNAMIC_DISPATCH` 返回的是 Highway 的 Caller
  包装类型，它与 `nullptr` 组成的三目表达式在 MSVC 下无相互转换 → 必须先
  `static_cast` 到普通函数指针再进条件（sw_accel.cpp:2348 注释）。

### 4.3 宽度泛型编程规范

kernel 文件头（sw_accel_kernels.cc:5-12）确立的规范，全文遵守：

1. **`ScalableTag<T>` 一律用编译目标的天然宽度**：SSE2/NEON 128 位、AVX2
   256 位、AVX3 512 位。代码里 `Lanes(d8)` 是运行时值，没有任何 `16`/`32`
   的宽度假设。
2. **半宽配对**：u8 全宽 `d8` 拆 `LowerHalf/UpperHalf`（`Half<decltype(d8)>`），
   `PromoteTo` 到 `Rebind<uint16_t, decltype(d8h)>`（Rebind 保 lane 数，故 u16
   半宽的 lane 数 = u8 半宽的字节数），算完 `TruncateTo` + `Combine` 回全宽
   store。f32/i32/u32 逐像素 lane 用 `Half<Half<Rebind<float, decltype(d8)>>>`
   ——两次 Half 即 1/4 lane 数，恰好"每像素 4 字节换 1 个 f32 lane"。
3. **shuffle 控制一律由 `Iota` 算术构造**（如 `BroadcastLaneByte` 的
   `(i & ~3) + lane`），不用固定 16 字节 shuffle 表——任意宽度下都正确，前提
   是像素永不跨 128 位 lane（4 字节对齐自然保证）。
4. **栈 scratch 按 `HWY_MAX_BYTES`**（编译期本 TU 支持的最大宽度）开
   `alignas(HWY_MAX_BYTES)` 缓冲（`FillSrcBytes` 展开常量色、mask 表、LUT 索引
   数组等）。
5. **窄化 pass（narrowing passes）**：≥256 位的目标上，行级内核先跑全宽，再
   `if constexpr (HWY_MAX_BYTES >= 32/64)` 用 Half/Quarter 宽度接着跑——使标量
   尾最多剩一个 128 位向量。字形行通常只有 8–15 像素宽，没有窄化 pass 就会整
   行落入标量尾（`bf9550dc`）。`MaskRunKernelT` / `ApplyMaskRunKernel` /
   `VariableRunSrcOverMaskKernel` 均如此。
6. **lambda 属性**：目标属性区域内的 lambda 在 clang 下**不继承** per-target
   attribute，需要 `SKITY_LAMBDA_ATTR`（= clang 时 `HWY_ATTR`，否则空；GCC 的
   `#pragma GCC target` 区域本就覆盖 lambda，且老 GCC 会把属性错放在 lambda
   上；MSVC/NEON 的 `HWY_ATTR` 本来就是空）（sw_accel_kernels.cc:27-36）。

### 4.4 本仓库的 Highway 集成面

- 只用 `hwy/highway.h` + `hwy/contrib/math/math-inl.h`（`hn::Pow` /
  `hn::Atan2`）。运行时仅链 `targets.cc / per_target.cc / abort.cc`。
- 目标集合：默认（编译器支持的）全部减去 [2.3](#23-目标裁剪平台特定的两个坑)
  的平台裁剪。
- 测试 TU 的对齐：`test/ut/CMakeLists.txt:455-464` 把 `sw_accel_test.cc` 与
  `sw_mipmap_test.cc` 编成 `-ffp-contract=off`——标量参考镜像的浮点舍入必须
  与生产 TU 一致（AppleClang 默认会契约成 FMA），否则位精确断言会假失败。

---

## 5. Kernel 原理

本节按"先公共元件、后各族内核"的顺序讲解。所有内核共享一个不变式：
**输入是 premul 域**（加速层只跑 premul 表面），因此每个逐通道结果都装得进
一个字节，u16 lane 永不回卷，与标量 32 位算术完全一致——这是整数引擎位精确
的根基。

### 5.0 通道 lane 布局的三种策略

| 策略 | lane 语义 | 使用者 |
| --- | --- | --- |
| **交错 u8**（interleaved） | 每 lane 一个通道字节；一组 = `Lanes(d8)/4` 像素；Promote 到 u16 半宽做算术 | coeff / byte 引擎、cover & mask 插值、PrepareBlit、coverage ops |
| **1/4 宽 f32 子块** | 每 lane 一个通道字节（u8→u32→f32）；alpha 预广播到像素的每条 lane | 可分离 advanced 混合（`AdvancedRunKernelT` / `VariableAdvancedRunT`） |
| **每像素 u32 / f32** | 每 lane 一个像素（u32 字或 f32 标量） | WeightedSum 族、TintShadow、R/B 交换、渐变 t 求值与字输出、图像 uv、Matrix/Gamma CF |

### 5.1 整数基础元件（含正确性论证）

这些小函数是全部整数内核的地基，每一个都带证明式注释：

- **`RoundMul`**（sw_accel_kernels.cc:70-75）= `MulDiv255Round` 的向量形：
  `((p + 128) + ((p + 128) >> 8)) >> 8`。`p ≤ 255·255 = 65025`，
  `p + 128 + ((p+128)>>8) ≤ 65407` 装得进 u16。
- **`JointDiv255`**（:84-93）：联合取整除法
  `(x·w1 + y·w2 + 127) / 255`。两个乘积**分别** RoundMul 会各自向下取整，
  可能比标量的联合和低 1，所以必须一次除。乘积和可达 130050 > u16，因此要
  u32 lane；`floor(p/255)` 用 `p = 256h + l` 分解：
  `floor(p/255) = h + floor((h+l)/255)`，而 `(t + 1 + (t>>8)) >> 8` 在
  `t ≤ 65280` 内精确。
- **`WeightedSum32`**（:100-106）：`(s·w_src + d·w_dst + 127)` 过
  `JointDiv255`。每 lane 一个通道值 + 一个权重，字节安全（可达乘积和
  ≤ 255·255）。kSrcATop / kDstATop / kXor 与 trilinear mip 混词共用。
- **`JointLerp`**（:132-139）：`ApplyCoverage` 的联合取整在 **u16** 里的实现。
  权重互补（w 与 255−w），联合和可精确分解为
  `b ± MulDiv255Round(|a − b|, w)`——差值乘积装 u16，而两个乘积之和会溢出。
  这是所有 cover / mask 插值的内核。
- **`ScaleKind` 分类**（:209-233）：每个 Porter-Duff coeff 模式都是
  `RoundMul(s, src_scale) + RoundMul(d, dst_scale)`，其中
  `scale ∈ {255, sa, 255−sa, da, 255−da, 0}`。标量 `PorterDuffBlend` 的
  0/255 捷径是它的精确特例（`RoundMul(c,255)==c`、`RoundMul(c,0)==0`），
  所以向量化无需分支就覆盖了标量的所有 shortcut。
- **`BroadcastLaneByte`**（:163-168）：把每像素第 `lane_byte` 字节复制到该
  像素四条 lane——per-pixel 缩放（alpha、LUT 分数）在 Promote 之后的构造
  手段。索引算术 `(i & ~3) + lane_byte` 保证任意宽度正确。
- **`FillSrcBytes`**（:148-156）：常量色展开成一组相同像素，供向量循环加载。

### 5.2 Porter-Duff coeff 引擎

`SolidRunCoeffKernel<MODE, SRC, DST>`（:238-293）是 6 个"两项系数"模式的
统一引擎（kSrcOver / kDstOver / kSrcIn / kDstIn / kSrcOut / kDstOut）：
`TermScale<ScaleKind>` 给两项各自生成常量（来自常量 src alpha）或逐
像素（dst alpha 经 `BroadcastLaneByte`）的 255 基权重，`term_add` 完成
`RoundMul + RoundMul`。Plus / Modulate / Screen 三个系数形状不是两项和，
各有专用字节引擎；ATop/Xor/DstATop 走 u32 WeightedSum。尾循环直接调标量
`PorterDuffBlend`（在内存字上直接混合，lane 对两种字序都对齐）。

三个专用形状不进 ScaleKind 表：

- **kPlus**（:465）：`min(s + d, 255)` 饱和加；
- **kModulate**（:499）：`RoundMul(s, d)` 取整积；
- **kScreen**（:532）：`s + d − RoundMul(s, d)`。

`VariableCoeffRunT`（:1294-1347）是 staged 路径的逐像素-src 泛化：
`VarTermScale` 里 `kInvSrcA / kSrcA` 从"运行常量"变为"来自 staged 行的每像素
alpha"。`VariableWeightedSumT`（:1466-1513）对应三个 WeightedSum 模式——两个
权重都来自像素自身，用 u32 引擎保联合取整。

### 5.3 可分离 advanced 引擎（f32）

`AdvancedComponent<MODE>`（:575-670）把 10 个可分离 advanced 模式（Overlay /
Darken / Lighten / ColorDodge / ColorBurn / HardLight / SoftLight / Difference /
Exclusion / Multiply）的公式**逐表达式**镜像自标量 `AdvancedBlend`（背后是
WGSL 函数），在 f32 lane 上执行：

- **守卫即 lane 级 select**：两分支都算，未选中分支可能产生 Inf/NaN，由
  select 丢弃——与标量的 select 语义一致，无需分支。
- HardLight = Overlay 换操作数；SoftLight 三分支 + `dst.a == 0 → src` 特例。
- 复合 alpha = `sa + (1−sa)·da`（SoftLight 透明 dst 特例取 saf），与 RGB 同
  一公式计算后经 `alpha_lanes` 掩码（`(i & 3) == 3`）拼回字节流。
- **量化**与标量完全一致：`clamp[0,1] → ·255 → +0.5 → 截断转换`。

引擎外壳 `AdvancedRunKernelT` / `VariableAdvancedRunT`（:679-741 / :1398-1458）
按 1/4 宽子块处理：u8 加载 → alpha 广播 → `ConvertTo` f32 除以 255 → 公式 →
量化 → 拼回。solid 与 staged 两版只差 sf/saf 从常量还是从 staged 行加载。

**容差来源**（M2-4 记录的发现）：Release 下标量参考会把 `a*b + c*d` 契约成
fmadd（-O0 也会），而 Highway 内核显式 Mul+Add 不契约——差异只是最终舍入，
故 fuse 放宽 ±1；SoftLight 额外叠加 Highway NEON `Sqrt` 的 rsqrte+NR 近似
（~1 ulp），放宽 ±2。

### 5.4 HSL 模式（标量内核）

kHue / kSaturation / kColor / kLuminosity 要跨通道混合（luminance /
saturation 涉及 rgb 三通道），交错 lane 布局无法廉价表达，因此 `HSLRunKernelT`
（:748-758）就是逐像素标量 `PorterDuffBlend` 循环，挂在同一内核表后面——
对外仍是"该模式有内核"。`SWAP` 模板参选择字序：kRGBA 字在混合前后做
`PMColorSwapRB`，kBGRA 字本身就是 PMColor 布局、免交换（`*BGRA` 变体的全部
意义）。

### 5.5 write-side coverage 内核族

- `SolidRunSrcOverCoverKernel`（:306-347）：常量色 SrcOver + 常量 cover。
  `B = s + RoundMul(d, 255−sa)`，再 `JointLerp(B, d, cover)`。
- `ApplyCoverRunKernel`（:1645-1674）：已混合行与 dst 的常量 cover 插值——
  让所有非 SrcOver 模式无需各自的 cover 内核族就能服务部分覆盖 span。
- `VariableRunSrcOverCoverKernel`（:1524-1562）/ `VariableSrcOverStore`
  （:867-907）：逐像素-src 版本。`VariableSrcOverStore` 是 fused 内核的写出
  共件：满覆盖走普通 store（插值是恒等，span 内部不付多余的取整），部分覆盖
  才插值；**部分组的 dst 加载经零垫栈缓冲**，避免越过缓冲区尾读，垃圾 lane
  由掩码 store（`BlendedStore` + `FirstN`）丢弃。

### 5.6 渐变内核

`GradientRunKernelT<kGradType, kBlendSrcOver>`（:927-1173），六种类型
（linear / radial / sweep / conical general / conical radial-degenerate /
conical strip-degenerate）一个模板覆盖：

1. **t 求值（f32 lane，逐像素）**：`fx = x + 0.5`（Iota 构造），MapPoint 的
   左结合浮点顺序逐项保留（`fx·m00 + fy·m01 + m02`）。radial 用 `Sqrt`，
   sweep 用 `hn::Atan2`（表达式顺序 = 标量 `SweepGradientColorBrush`），
   conical 的分类（r1 近 1 / 大于 1 / 双根取小取大 / ends 交换）在
   `BuildGradientDrawParams`（sw_span_brush.cc:734-804，镜像标量
   `OnPreBrush`）就解析成 uniform 分支。判别式 / xt 为负的 lane 进
   `pre_transparent_mask`（整词置 0，等价标量在 LerpColor 前的透明分支）。
2. **吸附与 tile**：`FloatNearlyZero` 吸附（≤、else-if 顺序一致）→ kDecal
   在 [0,1) 外透明（**先于** remap 检查，同标量 GetColor 顺序）→
   `RemapFloatTile`（clamp / repeat=减 floor / mirror 的两步式）。
3. **LUT 寻址 + 插值（u16 交错 lane）**：`u = t·511`；`i0` 钳位截断转换；
   `frac8 = trunc(frac·256 + 0.5)`（取整权重，lerp 误差 < 1）；LUT gather
   经**存储的索引数组**（基线目标没有 SIMD gather，标量循环载词）；
   相邻项做**带符号增量 lerp**：`delta` 为 u16 lane 里的二补数，
   `(int16)(delta·frac8 + 128) >> 8` 算术移位取整——低 bit 回绕对负 delta
   也精确；paint alpha 在此用 `RoundMul` 折（绝不进 LUT）。
4. **写出**：kSrc 掩码 store；kSrcOver 过 `VariableSrcOverStore`（含 cover
   插值）。尾部垃圾 lane（索引已钳进 LUT）无害，由掩码 store / decal select
   丢弃。

staged 路径（其余 26 模式）复用同一内核的 kSrc 版本当 fetcher（见
[3.7](#37-执行形态fused--staged--11-blit)）。

### 5.7 图像采样内核

`ImageRunKernelT<kLinear, kBlendSrcOver>`（:2034-2355），位精确复刻
`PixmapBrush` → `BitmapSampler::GetColor` 链：

1. **uv 链（f32 lane）**：必须与**编译后的标量采样器逐项同舍入**。生产 TU
   `sw_span_brush.cc` 以 `-ffp-contract=off` 编译，标量采样器在任何平台都
   **不被契约**，因此这里也不许用 `MulAdd`——Highway 的 MulAdd 在有 FMA 的
   目标（含 NEON）上是真 FMA，其 1–2 ulp 的 uv 漂移会让边界像素的双线性 tap
   挪位（x86 曾由 `bacdddad` 修复，NEON 上遗留的 MulAdd 后来同样修掉）。
2. **kDecal 早退**在原始 uv 上（remap 之前，同标量顺序）成 `decal_mask`。
3. **nearest**：`ConvertTo` 截断 + min/max 钳到最后 texel；字节偏移
   `iy·row_bytes + ix·4` 在 u32 lane 算，存储后标量 gather
   （`LoadTexelWord`，memcpy 保严格别名干净且编译为单条非对齐加载）。
4. **bilinear**（`SampleUnitLinear` 逐表达式）：tap 取
   `floor(coord − 0.5)` 与 `+1`；kRepeat 的 tap 回卷在可达域
   `[-1, dim]` 内化简为条件加；其余模式钳位；**四项组合保持独立语句**——
   压缩成 fma 会改变 mix 的最后一位舍入（编译器即使 -O0 也会契约）；
   量化 `clamp·255` 截断转换。
5. **trilinear**（`texels_mip2`）：两层在同一 remapped uv 上各跑一遍上述
   fetch（各自量化），然后 `MipBlendWords`——`PMColorWeightedSum` 的联合取整
   整数混合（两个独立 RoundMul 会低 1）。
6. **色彩空间变换**（`ColorTransformParams` 生效时）：bilinear 组合把采样
   浮点**按通道平面暂存**（`chan[c][j]`），`ColorTransformBlock`
   （:1934-2021）一次做完：premul 纹理先除 alpha（`a > 0` 守卫）→ decode
   曲线 → gamut 矩阵（独立 Mul/Add，不契约）→ encode 曲线 → unpremul RGB
   钳 [0,1] 乘回**原 alpha** → **单次量化**——镜像 `GetColor` 的转换块。
   曲线经 `hn::Pow`（contrib/math），与标量 libm `powf` 尾位不同 → RGB ±1
   字节容差、alpha 精确（已批准的接管契约）。
7. **尾部折叠与写出**：unpremul 纹理折 `ColorToPMColor`（RoundMul 保 alpha
   lane 不动）→ paint alpha 折 → 字序差 `SwapRBWords`（u32 lane 的 R/B 交换，
   :1678-1686）→ decal 置 0 → kSrc 掩码 store / kSrcOver
   `VariableSrcOverStore`。

1:1 blit 的行准备 `PrepareBlitRowKernel`（:1693-1754）是本族的轻量兄弟：
premul 折 + alpha 折 + 可选 R/B 交换，位精确于 `CalculateColor + BrushH`。

### 5.8 字形 mask 内核

难点：A8 mask 每**像素** 1 字节，而 dst 每像素 4 字节——需要把 mask 字节
**广播**到像素的四条 byte lane：

- **lane 局部 `TableLookupBytes`**（`MaskBlendChunks`，:2402-2463）：索引
  `(i >> 2) & 3`（lane 内像素号）；表向量按 **128-bit lane 布局**——lane L
  在自己的字节 0..3 携带像素 4L..4L+3 的 mask（pshufb / NEON tbl 都是 128 位
  lane 内操作，`a157f237` 修掉了 256 位下表字节未初始化的读）。
- `MaskRunKernelT`（kSrc / kSrcOver 融合版）：paint alpha 折入颜色
  （`RoundMul(c,255)==c` 使恒等步免费），满覆盖混合后 mask 字节过
  `JointLerp` 插值——与标量 `BlendGlyphMaskRect` 同链。
- **窄化 pass**：`bf9550dc`——512 位目标上字形行（8–15px）会整行落标量尾，
  全宽 → 半宽 → 1/4 宽逐级重跑后，标量尾最多剩一个 128 位向量。
- `VariableRunSrcOverMaskKernel`（:1612-1640）：shader 填充字形的融合版，
  一趟完成 blend + mask 插值；`ApplyMaskRunKernel` 是其它模式的"先混合、后
  mask 插值"分件。

### 5.9 StackBlur 内核

算法是滑动栈递推（Kawahara stack blur），与标量 `SWStackBlur` 位精确。
范围论证（radius ≤ 254，div ≤ 509）：

- `in_sum / out_sum ≤ 255·255 = 65025` → u16；
- `sum ≤ 255·255² = 16581375`、`sum·mul_sum ≤ 4294576125` → u32。

向量化策略：

- **水平 pass**（`StackBlurHorizontal4Rows`，:2610-2787）：一次交织 **4 行**，
  每行的 4 通道占一个 u32×4（`CappedTag<uint8_t, 4>`）——串行和递推的依赖链
  用 4 条独立链隐藏延迟，铺满多个 SIMD 执行口；余数行单行 4 通道 SIMD。
- **垂直 pass**（:2933-3176）：按 `Lanes(d8)/4` 列并行，沿行连续 load/store；
  尾列单列 u32×4。
- 乘移位表 `kStackBlurMul / kStackBlurShr` 与标量共享。
- 保险丝验证用的是**独立 O(r) 三角权直接求和**参考（不经过递推），能抓住
  任何 off-by-one 或环形缓冲 bug。

### 5.10 形态学内核（Erode / Dilate）

逐字节通道的钳位窗口 min/max。**min/max 幂等、交换、结合** ⇒ 任何窗口分解
都位精确；恒等元 padding（dilate 用 0、erode 用 255）复现标量的钳位窗口而无
需边缘分支。

- **水平**（`MorphHorizontalImpl`，:3341-3462）：把行当扁平 4·width 字节数组，
  像素 i 的窗口即 4 对齐字节区间 `[4i, 4i+8r+4)`。小窗口直接暴力扫 tap；大
  窗口用**二进制 tap 分解**：`levels[t][s]` = 从字节 s 起连续 2^t 个像素的
  op，由每级一次错位 load 的倍增 pass 构建（纯向量 load，零 shuffle）；2r+1
  个 tap 恰好分解为 popcount 个 2 的幂像素段，输出 pass 组合那么多 load——
  每像素 **O(log r)** 而非 O(r)，对任意 radius 精确。
- **垂直**（`MorphVerticalStrip`，:3471-3530）：每 lane 一条字节列；对
  padding 后的行序列做向下前缀扫与向上后缀扫（按窗口大小分块），输出行 y =
  `op(suffix[y], prefix[y+w−1])`——相邻两块性质，与水平 pass 同源；部分条带
  经恒等垫栈缓冲，不越 `width·4`。

### 5.11 Mipmap 2×2 box 内核

`MipBoxLevelKernel`（:3650-3715）：dst 像素 = 4 tap 的 `(sum + 2) >> 2`，
奇数边第二 tap 钳到最后 texel（行/列选取 `min(+1, last)`）。

向量化技巧：字节 Promote 到 u16 lane 后，`MipPairSum = v + ShiftLeftLanes<4>(v)`
把 x0 tap 对齐到 x1 tap 上（每 8-lane 组的 4..7 恰是该 dst 像素的四通道和，
低 lane 部分和有界、不再引用）；加两行 + bias 2、`>>2`，再用一次
`TableLookupLanes` 压缩 lookup（结果 lane 4p+c 取 lane 8p+4+c）收拢，
`DemoteTo` 存出。一条全宽 load 喂 `Lanes(d16)/4` 个 dst 像素。退化的一 texel
宽链与非向量目标走标量镜像。

### 5.12 ColorFilter 行内核（Matrix / SRGBGamma）

- **矩阵滤镜**（`MatrixColorFilterRowKernel`，:3783-3901）：unpremul 走
  **共享倒数表**（`GetUnPreMultiplyScaleTable()`，指针同一性——与标量读同表）；
  值索引表读在这些目标上没有向量形 ⇒ alpha 向量经栈往返 gather，**每 4 个
  向量共享一次**（store-to-load 延迟摊薄）；int16 系数点积 + **截断 /255**
  + offset + 钳位 + 重 premul。
  **截断 /255 的魔数**（`ColorFilterTruncDiv255`，:3765-3777）：有符号、
  `|x| ≤ 255·32767·4`。符号分裂后按 `x = 65536h + l`、
  `x/255 = 257h + (h+l)/255`（65536 = 255·257 + 1）分解，其中
  `(t·32897) >> 23` 在 `t ≤ 66044` 域内**穷举验证**精确（首个失败点 66299）。
  保险丝把整个可达 t 域扫一遍。
- **gamma 滤镜**（`GammaColorFilterRowKernel`，:3907-3968）：每向量 3×256 项
  表 gather，alpha 直通，重 premul。
- 两者的**标量尾跑真实 `OnFilterColor` 本体**（swizzle 含内），两种形态每次
  调用互相印证。
- brush 侧的 `ApplyColorFilterStages`（sw_span_brush.cc:622-691）把它们组成
  "stage walk"：kBlend 走 `ApplyColorFilterRow`（复用 Solid 内核表）、Matrix /
  SRGBGamma 走上行内核、Compose 展平后逐级内层先跑——位精确于
  `ColorFilter::FilterColor`。

### 5.13 覆盖率前端与 TintShadow

- `MulAlphaRow / AddCoverageRun / AddCoverageAlphas / ClampCoverageRow`
  （:3178-3275）：光栅前端 u16 覆盖率行的批量操作，全宽 + 半宽两段 pass，
  标量尾兜底；`CoverageRowBuffer` 在 `use_simd && count >= 16` 时走 SIMD 臂。
- `TintShadowRowKernel`（:3282-3304）：DropShadow 的 tint pass——模糊位图的
  alpha 字节当 coverage，新词 = 常量阴影 RGB | 折算 alpha，折算 alpha 为 0 时
  整词写 0（标量链的 `ColorSetA / Color_TRANSPARENT` 对），位精确。

---

## 6. 数值一致性契约

| 路径 | 与标量的一致性 | 差异来源 |
| --- | --- | --- |
| solid coeff 模式（含 cover / mask 写入侧） | **位精确** | 整数构造结构性等价（premul 域字节安全 + ScaleKind 覆盖标量 shortcut） |
| WeightedSum 模式（ATop/Xor）+ mip 层间混合 | **位精确** | `JointDiv255` 精确实现联合取整 |
| 图像 nearest / bilinear / trilinear / 1:1 blit | **位精确** | uv 链不契约（对齐 `-ffp-contract=off` 的标量 TU）、四项组合独立语句 |
| StackBlur / Morph / MipBox / TintShadow / coverage ops | **位精确** | 纯整数；min/max 幂等；分解保持结合律 |
| Matrix / Gamma ColorFilter 行 | **位精确** | 共享表 + 魔数域内穷举验证 |
| 字形 mask（全部模式） | **位精确** | 同上整数构造 |
| 可分离 advanced 混合（Overlay…Multiply） | **±1 / 通道** | 标量参考被编译器契约成 fma，内核显式 Mul+Add 不契约，差异为最终舍入 |
| kSoftLight | **±2 / 通道** | 上述 + Highway NEON `Sqrt`（rsqrte+NR，~1 ulp）——因此 SoftLight **不进**位精确保险丝，由单测以容差覆盖 |
| HSL 四模式 | **位精确** | 就是标量循环 |
| 渐变（LUT 取色） | **≤ ±2 / 通道**（保险丝按 ±4 检查，sweep 单测 ±4） | 512 格 LUT + 线性插值 vs 逐像素停靠点求值；Atan2 ulp 可能挪 LUT 索引 |
| 图像色彩空间变换 | RGB **±1 字节**、alpha 精确 | `hn::Pow` vs libm `powf` 尾位（已批准的接管契约） |

这些容差均在 GPU 交叉容差（±1~2/255）之内——GPU WGSL 侧自身也有舍入，CPU
两条臂的差不构成新的可见差异。

---

## 7. 验证与测试体系

### 7.1 Validate 保险丝

`ValidateOnce()`（sw_accel.cpp:958-1148）在首次使用时经 `std::call_once`
执行，对**当前分派目标**逐族自检，任何失败则整进程禁用加速；失败点经
`TripValidate` 记录阶段并 `LOGE`（阶段 + 分派目标 + 回退事实），debug 构建
`DEBUG_CHECK` 直接 abort——熔断可观测、可查询（`UnavailableReason()` /
`DispatchedSimdTargetName()`），见 [3.2](#32-双层门控运行时开关--validate-保险丝)：

| 验证器 | 覆盖 |
| --- | --- |
| 主表 | 28 模式 × 2 字序 × premul 边界色；SrcOver cover 0..255 扫描；ApplyCover；variable 引擎（含 PrepareBlitRow）。kSoftLight **刻意缺席**（NEON Sqrt ulp，位精确保险丝会假熔断） |
| `ValidateGradients` | 6 类型 × 4 tile × conical 三分类 / 退化两型，t 扫过 [0,1] 外（±4） |
| `ValidateImages` | premul/unpremul × nearest/bilinear × 16 tile 组合 × 4 字序组合 + trilinear 权重扫描，行扫出纹理界（负 uv、回绕缝、右下边缘） |
| `ValidateMasks` / `ValidateShaderMasks` | mask 边缘值 0/1/64/128/254/255，位精确 |
| `ValidateGradientModes` | staged 逐像素-src 引擎，src 逐像素变化扫过 0/255 shortcut 边界 |
| `ValidateStackBlur` | 独立 O(r) 三角权参考（不经递推） |
| `ValidateCoverageOps` / `ValidateShadowTint` | 全向量 + 半向量 + 标量尾（128/256/512 位目标都覆盖） |
| `ValidateMorphology` | 双向 × erode/dilate × 半径含 17/40（越过 128/256 位向量长）+ 半径 ≥ 范围钳位 |
| `ValidateMipBox` | 奇偶边、1 宽/1 高退化链、padding 行距、三层链（吃自己输出） |
| `ValidateColorFilterProgram` | /255 魔数**全可达域穷举** + 三组矩阵（含极值）× 2 字序 + 非单调 gamma 表 |
| `ValidateColorTransform` | sRGB→P3 / →linear / linear→sRGB / →AdobeRGB × premul × 字序，±1 RGB / alpha 精确 |

### 7.2 单元测试（`test/ut/render/sw_accel_test.cc`，3767 行，41 个用例）

方法学：**每族内核配一个写在测试里的独立标量参考镜像**（如 `ReferenceBlend`
用真实 `PorterDuffBlend + ApplyCoverage`），种子化随机 span / 颜色驱动；
容差契约按族显式声明（同[第 6 节](#6-数值一致性契约)）。覆盖类别：

- solid：全模式 / BGRA / 越界钳位 / 运行时开关语义；
- 渐变：fetch 对参考、sweep / conical、staged 模式（含 >512px 分块）、LUT
  缓存键、画布级 A/B、部分覆盖全模式、BGRA；
- 图像：采样链等价、画布 A/B、mipmap nearest / box / trilinear、1:1 blit +
  全模式、BGRA 组合；
- 文字：mask 链、solid / 渐变 / 图像 / ColorFilter 文本画布 A/B、shader mask
  与 span 路径等价、mask 全模式；
- ColorFilter：画布 A/B、Matrix/Gamma 行、色彩空间变换近等；
- 整图：StackBlur、DropShadow tint、morphology 行 + 画布；
- 前端：coverage ops、SolidBlitter、行直连 / 矩形快路径。

另有 `sw_mipmap_test.cc` / `sw_coverage_test.cc` / `sw_band_parallel_test.cc`
从画布层穿过同一路径；golden 套件（`kSoftwareGoldenFilter` ~34 case）以软件
后端出图比对基线。

### 7.3 A/B 基建

- `sw_accel::SetEnabled/IsEnabled`：`example/common/sw/window_sw.cc` 按键
  运行时切换；`test/bench/micro/sw_benchmarks.cc` 的 `AccelToggle` RAII 驱动
  微基准两臂。
- 画布级单测（`*AccelMatchesLegacy` 系列）直接同场景跑两臂逐像素比对。

---

## 8. 性能设计要点

按影响排序的机制汇总（实测数字见 `docs/CPU_RENDERER_RESEARCH.md` 对应节）：

1. **整表提交 + fused 单趟**：一次调用吃整个 span 列表；kSrc/kSrcOver 取色
   混色一趟过 dst，零 staging 往返——这是 SrcOver 主路径 -89% 量级收益的
   来源。
2. **1:1 blit 免采样**：轴对齐整数拷贝路径完全绕开采样数学；
   `direct_texel_src` 连 staging 都省。
3. **预解析分派**：`SolidBlitter` / 入口内的 `Select*` 一次解析函数指针，
   行级回调零重复查表；`FillSolidRect` 短行（≤16px）直接字写。
4. **并行门槛上移**：SIMD 快到唤醒线程池不划算——solid 并行准入面积提到
   393216px（≈627×627）、shader 类 65536px（sw_canvas.cc:654-657）。
5. **StackBlur 4 行交织**隐藏串行递推依赖；垂直 pass 列并行。
6. **窄化 pass** 保短字形行向量化。
7. **LUT + 线程本地缓存**：渐变停靠点链（逐像素 stop 扫描）摊销成 512 项表
   + 硬件友好 lerp；动画渐变跨帧复用缓存槽。
8. **gather 摊销**：矩阵 CF 每 4 向量共享一次表往返。
9. **标量短路径**：<4px span、≤16px 行——小负载下间接跳转比向量化更贵。

---

## 9. 如何新增一个 Kernel

以"给某图像 filter 加一个行级 pass"为例：

1. **kernel 本体**：在 `sw_accel_kernels.cc` 对应分节写宽度泛型实现
   （遵守 [4.3](#43-宽度泛型编程规范) 的全部规范；参考最接近的现有族）。若
   含浮点，先决定与标量的契约（位精确 or 容差，并写明论证）。
2. **导出**：`sw_accel.cpp` 加 `HWY_EXPORT(Name)`；若走 `Select*` 表则补表项。
3. **入口**：`sw_accel.hpp` 声明（注释即规范：前置条件、回退语义、位精确
   契约），`sw_accel.cpp` 实现——首行 `if (!Available()) return false;`，
   参数校验后 `HWY_DYNAMIC_DISPATCH` 调用。
4. **保险丝**：在 `ValidateOnce` 增加该族的已知答案检查（新 validator +
   汇入 :1140 的调用链），fixture 要覆盖全向量 + 半向量 + 标量尾与边界值。
5. **单测**：`sw_accel_test.cc` 加独立标量参考镜像 + 随机驱动 + 显式容差；
   画布级再加一个 `*AccelMatchesLegacy` A/B。
6. **调用方**：调用点 `#ifdef SKITY_SW_ACCEL` 内判定资格 + 查
   `SWContext::AccelEnabled()`，false 回 legacy。
7. 验证：`python3 tools/test-runner.py --suite=unit --filter="SWAccel"`，需要
   时补 golden。

---

## 10. 附录

### 10.1 主要符号索引

| 符号 | 位置 | 说明 |
| --- | --- | --- |
| `Validate` / `Available` | sw_accel.cpp:2311/2317 | 保险丝（call_once + g_available） |
| `SelectRunKernel` 等 | sw_accel.cpp:135-336 | 模式/字序/类型 → 内核指针 |
| `kStagedChunk` | sw_accel.cpp:2111 | staged 行块 512px |
| `kMaxExactBlitCoord` | sw_accel.cpp:2112 | 1:1 blit 坐标域 16384 |
| `CanBlit1To1` | sw_accel.cpp:2116 | 1:1 blit 资格 |
| `BlendStagedChunk` / `BlendStagedMaskChunk` | sw_accel.cpp:2213/2273 | staged 混色编排（含 HSL 标量臂） |
| `BuildGradientLUT` / `AcquireGradientLUT` | sw_accel.cpp:2653/2742 | LUT 构建 / 线程本地 8 槽缓存 |
| `RoundMul` / `JointDiv255` / `WeightedSum32` / `JointLerp` | sw_accel_kernels.cc:70/84/100/132 | 整数地基 |
| `AdvancedComponent` | sw_accel_kernels.cc:575 | 可分离 advanced 公式 |
| `GradientRunKernelT` / `ImageRunKernelT` | sw_accel_kernels.cc:927/2034 | 渐变 / 图像主内核 |
| `VariableSrcOverStore` | sw_accel_kernels.cc:867 | fused 写出共件（零垫 + 掩码 store） |
| `StackBlurHorizontal4Rows` | sw_accel_kernels.cc:2610 | 4 行交织 blur |
| `MorphHorizontalImpl` / `MorphVerticalStrip` | sw_accel_kernels.cc:3341/3471 | 形态学（倍增 / 前后缀扫） |
| `ColorFilterTruncDiv255` | sw_accel_kernels.cc:3765 | 截断 /255 魔数 |
| `SWContext` | include/skity/render/sw_context.hpp | 进程级运行时配置单例 |

### 10.2 术语表

- **PMColor**：`0xAARRGGBB` 预乘颜色词；kBGRA 内存字与其同构，kRGBA 需 R/B 交换。
- **write-side coverage**：先满覆盖混色、再向 dst 插值的覆盖率语义（对齐
  GPU 的写入侧语义）。
- **fused / staged**：取色混色单趟完成 / 先 fetch 稠密行再混合两段式。
- **保险丝（fuse）**：`ValidateOnce` 的启动自检；熔断即进程级禁用加速。
- **窄化 pass（narrowing pass）**：宽向量目标上按 Half/Quarter 宽度逐级重跑，
  缩小标量尾。

### 10.3 加速层提交脉络（sw-raster-refactor 分支）

起源与主干（新→旧）：`f515db5c` trilinear fetch → `25ffccfe` mip box level →
`5fb97740` 色彩空间变换 → `b9c6d12f` Matrix/Gamma CF 行 → `07b62ae6`
Erode/Dilate → `c79084aa` DropShadow tint → `aac57ef7` ColorFilter/Shader
字形文本 → `18f4db95` kBGRA 表面与纹理 → `39e067d9` 光栅前端 / 行直连 /
clip SIMD → `76e95309` 起源（Highway SIMD + 并行 StackBlur）→ `46647a2e`
部分覆盖模式 / 1:1 blit / ColorFilter → `e3cdf857` sweep/conical LUT →
`2aff7ae4` staged 28 模式。

平台与工程修复：`834e2565`（clang-cl AVX2 分派）、`00fb6c2f`（evex512）、
`c5a751d3`（MSVC 构建）、`bacdddad`（x86 uv 链不契约）、`a157f237`（256 位
mask 表未初始化读）、`bf9550dc`（短字形行窄化 pass）。

### 10.4 已知的非覆盖项

- 采样只到 bilinear：**cubic 采样谢绝加速**，走标量采样器（sw_span_brush.cc
  `BuildImageDrawParams` 资格判定）。
- 目标表面限 premul kRGBA/kBGRA；其它格式（含 unpremul 目标）全走 legacy。
- HSL 四模式与 SWRenderTarget 的 `BlendPixelH` 链保持标量（后者是语义锚点，
  刻意不加速）。
