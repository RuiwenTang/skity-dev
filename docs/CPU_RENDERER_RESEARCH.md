# CPU 软绘后端调研结论(基于 Blend2D v0.21.3 分析)

> 调研时间:2026-11。本文件是跨会话的结论记忆,供后续实施时直接引用。
> 调研对象:本地 checkout 的 blend2d v0.21.3(`/Users/bytedance/Workspace/github/blend2d`)。
> 需求背景:skity 需要完整对齐 GPU 后端能力、性能较好的 CPU 软绘;主力场景为
> **无 GPU 的 Linux KVM 服务端(SSR)**;iOS/移动端作为软绘 fallback 场景仍需可编译。

## 1. 需求与约束(定死的前提)

- **能力**:与 GPU 后端全量对齐(28 种 BlendMode、5 类渐变、图像采样、滤镜、文字)。
- **性能**:主力平台 x86-64 Linux(KVM,CPUID 直通,AVX2 几乎必有,AVX-512 视宿主)。
- **格式**:目标格式基本只有 RGBA8888(premul)。
- **平台红线**:iOS App Store 禁止运行时 JIT(W^X + 私有 entitlement)→ **不能引入 asmjit/JIT**。

## 2. Blend2D 三支柱分析结论

| 支柱 | 位置 | 核心思路 | 对 skity 的价值 |
|---|---|---|---|
| 解析光栅化 | `raster/` | AGG 派生 cell-based signed-area AA,8.8 定点纯整数,cell 编码 `(cover<<9)-area`;边按 band 分桶(高度 8-64,cell 缓冲 ≤256KB);bit 向量(1bit=4px)跳空白;合成时顺带清零 cell | 算法层可参考;skity 现有 AOSP 扫描线光栅器质量等价,**保留不换** |
| JIT 合成管线 | `pipeline/jit/` | 32-bit Signature(dst fmt+src fmt+compop+filltype+fetchtype)→ asmjit(UJIT)把 part 树内联成单函数;函数签名 `void(ContextData*, fill_data*, fetch_data*)`;批宽协商 1/4/8/16/32;AVX-512/AVX2 掩码尾 | **只借组织形式,不借 JIT 本身**:签名 dispatch、part 分解、化简规则 |
| Band 多线程 | `raster/worker*` | 批量提交+flush 集中执行;两遍调度(job 级原子取号 → band 级 interleaved+命令重入);量化 y0 的 SIMD 命令过滤;用户线程参与 | 二期参考(DisplayList 按 band 重放) |

关键区分:**blend2d 的「SIMD」是两条独立机制**——
1. 编译期 SIMD 抽象层(`simd/`,`Vec<W,T>` 模板 + 按文件后缀多 TU 实例化 + 一次性函数表 dispatch),只用于 codec/pixelops 等固定算法;
2. 运行期 JIT 生成向量化合成代码,用于解决合成管线的**组合爆炸**(格式×混合×采样 = 数百万实例)。

skity 格式维度塌缩后组合数仅 ~1300,静态模板可展开 → **不需要 JIT**;多 flavor 静态编译就是「iOS 合法的 JIT 替代品」(编译器在构建期做 asmjit 在运行期做的事)。

## 3. 已定决策

1. **不用 asmjit**(三重否决:组合数不需要 / x86-ARM SIMD 各有免费基线 / iOS 政策禁止)。
2. **SIMD 抽象**(已定:**Google Highway**,2026-11 评审通过;自建薄层方案仅作
   本文档的历史参考,不再实施):
   - 协议:Apache-2.0 OR BSD-3-Clause 双许可,与仓库 Apache-2.0 同源,vendor 保留
     LICENSE 即可,无合规动作;
   - **Highway**:C++17(与 skity 一致)、Apache-2.0、以 header 为主(habitat 引入);
     一个 kernel 写一次(长度无关 + tag dispatch)自动产出 SSE4/AVX2/AVX-512/NEON/SVE
     多份代码;**内建运行期 dispatch**(HWY_DYNAMIC_DISPATCH,每 TU 多目标编译,
     MSVC per-function pragma),自带 CPU 检测/坏 CPU 规避,`hwy::DisableTargets()`
     直接实现 AVX-512 默认关闭;像素惯用法齐全(TableLookupBytes/PromoteTo/
     OrderedDemote2U8/IfThenElse/SaturatedAdd/AverageRound);JPEG XL/Skia 生产验证。
   - **兜底(零依赖时)**:自建 `src/render/sw/simd/` 薄层——128-bit 基线(SSE2/NEON,
     均为平台保证,零运行期检测)+ scalar 数组参照(CI/TSan/oracle)+ `_avx2` 后缀 TU
     + 一次性函数表级联(捆绑判定 AVX2=BMI+BMI2+POPCNT);形状取 blend2d simd 层 10%。
   - 无论选哪条,算法层纪律不变:**语义 op 而非 intrinsic 别名**(div255/mulh_u16 是
     最大分歧点)、**不依赖 movemask**、掩码统一全 1/全 0 向量、数据表示定为
     「px packed RGBA + u16 lane 展开」。库只解决指令映射,不解决算法可移植。
   - **体积实测**(Highway 1.4.0,clang -O2,12 kernel spike,2026-11):库运行时本体
     仅 ~0.7KB(targets.cc);增量模型 = kernel 代码 × 目标副本数。x86 基线为 SSSE3;
     默认动态目标集 = SSE4/AVX2/AVX3/AVX3_DL/AVX3_SPR/AVX3_ZEN4(7 副本,其中 4 份
     AVX3 家族对 128-bit kernel 冗余);`HWY_DISABLED_TARGETS` 位掩码可裁剪,推荐
     服务器构建禁 AVX3 家族(3 副本)。按 ~150 个 kernel 外推:x86 默认 ~300-500KB、
     裁剪后 ~100-200KB、arm64 单副本 ~30-60KB;与自建 SSE2+AVX2 双 flavor 体积同级。
     另:多目标副本由 `foreach_target.h` 单次编译内 pragma 切换产出,无需构建系统
     分 TU(比 blend2d 后缀 TU 机制干净)。
   - **podspec 集成(实测,2026-11)**:vendor 固定 tag 的源码到 `third_party/highway/`,
     subspec 拾取 `hwy/*.{h,cc}`(运行时仅 targets/per_target/abort 三个 .cc,其余
     exclude),`header_mappings_dir` 指向 vendor 根以保持 `<hwy/…>` 包含路径;
     iphoneos arm64 与模拟器 x86_64(pragma 多目标,6 动态副本)均实测编译通过,
     零额外宏;hwy 头不得进 module map(guard 翻转与 C++ modules 冲突);
     `-fno-exceptions` 工程需额外定义 `HWY_DISABLE_EXCEPTIONS`。
3. **管线结构**:两段式(fetch→span→composite)为主——gradient/pattern 走 span buffer;**solid/文字(A8 mask)/boxA 走一段式特例**(solid 常量进寄存器);SrcCopy+solid→memset、SrcCopy+对齐 blit→memcpy 特例保留。signature dispatch + context 级 16 项 SIMD 查找缓存照搬。
4. **多线程**:SSR 主答案 = **进程级并发(每请求单线程渲染)**,DisplayList 录制/回放分离已是现状,零新增机制;band 级并行(DisplayList 重放重入)二期做。
7. **打包分层(2026-11 定稿,dlopen 已剔除)**:kernel 管线做成**编译期可选加速器**,
   核心库永远只带旧路径(零增量)。三档体积:0(legacy)/ ~30-60KB(slim 单目标)/
   ~100-500KB(多目标,服务器构建裁 AVX3 家族后 ~100-200KB)。
   实际平台版图(Linux/Windows 源码编译无体积约束):
   - Linux/Windows:默认编入 full 变体;
   - iOS:podspec subspec 编译期裁剪;
   - Android:**双 AAR 产物**(base / accel = 整库两档编译)编译期控制;
   - 实现红线:编译期裁剪必须**排除源文件出编译**(kernel 被函数表引用,
     dead-strip 剥不掉)。
   **内部结构(精简后)**:不做 C ABI/vtable/加载胶水/POD 序列化——skity_sw_accel
   静态编入,直接 C++ 调用;dispatch 就是 `kernel_table[kBlendMode]` 函数指针数组,
   无需 signature 缓存;`Validate()` 保留为**首帧保险丝**(std::call_once,失败禁用
   加速器回退旧路径):一份二进制分发到异构 KVM 机群,CI 无法覆盖所有目标副本
   (如 AVX-512 副本),首帧校验的正是本机将执行的那份副本。将来的正交补充:CI
   目标矩阵(DisableTargets 逐副本压测)。旧 brush 路径定位 compatibility-only
   冻结,目标态下线;注意回退档存在功能降级(advanced blend),需写进接口文档。
5. **光栅化器**:保留现有 `sw_raster`(AOSP 扫描线,梯形解析覆盖,与 cell 法信息量等价,中段天然 CMask 快路径),**重写消费端**。
6. **格式约定**:内部强制 premul RGBA8888;unpremul 只在导出边界一次性转换。

## 4. skity 现状诊断(src/render/sw/,2026-11 分支 capi-hpp-wrapper)

- 已是活的后端:Canvas NVI 三实现之一(HWCanvas/SWCanvas/RecordingCanvas),DisplayList 后端无关、可录制后任意回放;
- 瓶颈/缺口(改造点):
  1. 逐像素 `Bitmap::GetPixel/SetPixel`(switch+shared_ptr 解引用)→ 换批处理 kernel;
  2. **x86 零 SIMD**(仅 `SKITY_ARM_NEON` 路径)→ 新建 simd 层;
  3. Advanced blend 13/28 缺失(`blend_mode.cc:129` 降级 SrcOver)→ 按 GPU 侧 `GenBlendFunctionWGSL` 同一公式源补齐;
  4. clip O(n·m) span 线性扫描 → raster clip 数据结构;
  5. 文字逐 glyph path 光栅化 → A8 glyph atlas(复用 ScalerContext;CPU 不需要 SDF);
  6. cubic 降级 linear、无 mipmap;dst 默认 unpremul 每像素往返;
  7. 单线程立即模式(二期 DisplayList band 并行);
- golden 测试现只跑 Metal(需新建 CPU golden 通道作为「对齐 GPU」的验收设施);
- C API `surface_c.cpp:115` 只认 GL/VK/MTL,需加 CPU surface 分支。

## 5. span 管线评估结论(2026-11 代码级评审,src/render/sw/)

**结论:需要改造,核心是数据模型问题,不是局部优化。**

关键洞察:生产端 `blit_aaa_trapezoid_row` 本来就构造稠密 `alphas[]`,随即被打碎成
RLE `Span{x,y,len,cover}`,消费端 `BrushH` 又解压回稠密 `pm_colors[]` —— 两次转换全是
开销;且 RLE 与逐像素 AA 覆盖天然不匹配(斜边处 `Flush()` 等值合并全部失效,退化为
每像素一条 16B 记录,`sw_raster.cc:44-52`)。

问题清单(热路径行号):
- `sw_raster.cc:44-52` AA 中段逐像素 push_back;`:104` 行切换全宽清零(且为 path bounds 宽);
  `:390/453` 宽梯形逐行 new[]/delete[];`sw_span_brush.cc:121` 消费端每 span 堆分配;
- clip(`sw_canvas.cc:44-266`)逐 span 线性扫 O(n·m)、嵌套 find_span_y、逐 span sort、临时 vector 按值;
- blend mode 运行期值逐像素 28 分支 switch(`PorterDuffBlend`),从未段级特化;
  `BlendPixel` 逐像素 GetPixel(switch+shared_ptr)/SetPixel,x86 无批量;
- gradient 逐像素浮点(矩阵映射 + stop 线性搜索 + 浮点 tile),无 LUT 无增量求值;
- 质量 bug:`PerformMerge` 自带 TODO 承认不正确(`:198`);clip 相交 span 级 `min(cover)`
  对 AA 渐变覆盖是错误近似(`:239`);`safely_add_alpha` 饱和加截断(应超精度累计后量化)。

改造决策:
1. **保留** WalkEdges/AEL/边结构/梯形解析数学(质量 OK);
2. **替换输出表示**:RLE Span → 稠密行 coverage 缓冲(u16 累计 + 行末统一量化);
   `blit_*` 直接写行缓冲;消费端按行 batch(恒定段→CMask 快路径,变化段→SIMD kernel);
   行带 minX/maxX 跳空。此改造即 M1 的第一个交付物,与 kernel 是同一件事的两端;
   walker 现有的排序性质(y 严格单调、行内 x 升序)保证行缓冲**单遍写入、无需排序**;
   u16 累计同时解决:1/4 子扫描线对同一 device row 的多次贡献、饱和加截断精度问题;
   内部 run 信息行末对量化结果做等值 run 扫描(SIMD compare)或 walker 直接标注整数区间;
3. **clip 两步走**:一期 rect clip fast path + 现有 span clip 暂留;二期 path clip 改
   A8 coverage mask 离屏(Skia 同款,统一走 mask 合成,顺带修掉 PerformMerge/min(cover) 两个 bug)。

## 6. 里程碑(原第 5 节,M1 已并入 span 改造)

| 阶段 | 交付物 | 验收 |
|---|---|---|
| M1a 行缓冲 ✅(59ab9ba4..bf71de5f) | `CoverageRowBuffer`(稠密 u16 行累计)替换双 builder;行末
  `FlushTo` 适配器再生 `vector<Span>`,**下游(clip/brush/blend)零改动**;
  顺带删 per-trapezoid 堆分配、全宽清零、`edges_too_close` 兜底、死代码 delegate |
  现有 sw_canvas_test 5 用例 + 新旧 builder 逐行等价性单测(迁移期) ✅ |
| M1b 内核 ✅(e9278bef..fb471df4) | Highway 接入 + **28 BlendMode kernel 全表**(coeff=整数 SIMD,
  可分离 advanced=f32 SIMD,HSL=标量内核)+ 函数表 dispatch + Validate 首帧保险丝 +
  premul 强制 + gradient LUT 加速器(512 项 + 跨 draw 缓存)+ 宽度泛化(128/256/512)|
  三实现互拍单测 ✅ + `test/bench/micro/sw_benchmarks.cc` 前后对比 ✅
  (x86 -66%,arm64 位精确;kernel 直连行缓冲与 BrushH 逐像素路径的删除
  随 M2 clip mask 化落地。注:M1b 的场景级 A/B 数字见下方 M2-0 勘误——
  运行期开关双镜像使其 legacy 臂无效,纯混合微基准不受影响) |
| M2 结构(2026-11-24 定稿) | **M2-0 测量/回退设施修复**(开关单镜像、梯度标量回退、
  blit_two_alphas 语义回归、行缓冲重叠折叠、arm NEON 混合统一)✅ →
  **M2-1 图像采样** ✅(标量 cubic 镜像 GPU fast-bicubic + SIMD nearest/bilinear
  fetch/blend 引擎 + 逐像素 src 混合引擎提取复用,`cover & global_alpha` 位与 bug
  顺带修,arm NEON 采样统一到标量)→ **M2-2 glyph A8 atlas** ✅
  (软绘切 FreeType mask,复用 AtlasBitmap/PrepareDirectGlyphs)→
  **M2-3 raster clip**(rect fast path + A8 mask 两档,修 min(cover)/PerformMerge)→
  **M2-4 行直连整合** ✅(行缓冲直供消费端、梯度全 28 模式 staged
  fetch→blend、删加速态 BrushH)|
  unit + 软件 golden(`--backend=software`,已全绿)+ 分段/逐次绘制基准 |
| M3 验收 ✅(2026-11-26 功能对齐完成,CI 部分推迟) | CPU golden 通道(DisplayList→PNG diff);与 GPU/SwiftShader ±1~2/255 交叉容差 | test-runner 增加 CPU 后端。**实际落地**:test-runner `--backend=software` + 软件 golden 全量 310 case **167 过 / 0 败 / 143 跳**(skip 均为已登记的 GPU 管线专属),allowlist 115 全绿;渲染器真修复 10 处(leading kDifference、DropShadow 三连、SaveLayer 空间、blend filter resolve、premul 插值域、嵌套 image filter CPU 执行、各向异性 blur、设备对齐 layer);±1~2 已知差异族全部量化登记。**交叉容差设施与 Linux SwiftShader CI job 推迟到 PR 阶段**(不提 PR 时 CI 不会跑,见 M3-0 记录的豁免清单) | test-runner 增加 CPU 后端 ✅ |
| M4 主体 ✅(2026-11-30,AVX-512/mipmap 延后) | SWContext 进程级配置载体 ✅ → 单 draw
  blend-band 并行 ✅(2.8-8.8×,扫描-band 三方案否决后切分点上移)→ **DisplayList 重入批并行 ✅**
  (capture-task + 行带重放,详见下方「M4 阶段结论」)。AVX-512 评估、mipmap 延后。**mipmap 现状
  (2026-11-24 摸底,2026-11-30 复核修正):**职责已定:生成开关(内存
  +33%,用户显式开启)= 资源属性,走 `TextureDescriptor.mipmapped`;
  filter 请求 = 绘制的 `SamplingOptions.mipmap`;内部 pixmap 上传路径
  不接(维持现状)。**GPU 链路比摸底时更完整**:`UploadTextureImage`
  的 level count → mip 纹理 → GenerateMipmaps blit pass(vk/gl/web/mtl)
  全部写好(texture_manager.cc:121-166),采样半已直通绘制
  SamplingOptions 且带 `mip_level_count==1 → kNone` 防呆守卫
  (wgx_utils.cc:795-802);缺的仅是内部 Pixmap→Texture 创建路径不走
  descriptor(`FindOrCreateTexture` 四参构造 `mipmapped_` 恒 false,
  全仓库无置位点)——而按上述职责划分**内部路径本就不该接**,带 flag
  的用户 Image 走带 descriptor 的创建即可。剩余:TextureKey 加 mipmap
  维度(同 pixmap 的 flag/非 flag 两条纹理防撞)+ 用户侧 Image 创建
  opt-in 参数(公开 API 小改)。CPU 侧同构:mip 链只为 flag 图片生成
  (缓存 keyed on pixmap+flag)、`BitmapSampler`/`ImageParams` 读
  MipmapMode(kNearest 选级、kLinear 跨级)、LOD 按 span 从仿射 scale
  预计算;未开 flag 的图片即使绘制传 kLinear 也维持 base-level(两侧
  对齐,内存代价显式化)。验收用小图大缩放棋盘(摩尔纹)对 GPU | 基准驱动 |

**M1a 实测记录(2026-11,arm64,commit a4d3cd13)**:
- 关键教训:第一版把不透明内部段也塞进稠密累计,纯光栅化基准回归 11.5×
  (BigTriangle 14.9→172μs)——**常量覆盖段必须 O(1) 直发,绝不能逐像素物化**。
  最终形态为混合表示:AddDirectRun(O(1),legacy 直发语义)+ 稠密 u16 累计,
  flush 按 x 归并;
- 交替 A/B 三轮:端到端场景 parity(premul 1804 vs 1818μs;unpremul 场景两侧
  方差 ±15%,之前的"+6-8% 回归"是测量噪声——**基准结论必须交叉测量**)；
- 纯光栅微基准 +35%(20.3 vs 15.1μs)= 两段式 flush 每行固定开销 ~6.5ns,
  接受:M1b kernel 直接吃行缓冲后该路径整体消失；
- 顺带修复 legacy bug:blit_two_alphas 累计分支把第二像素写到 (x, y+1)。

**M1b 实测记录(2026-11,arm64,coeff 模式于 commit b13fa150 补全)**:
- 内核形态:15 个 coeff 模式(kClear..kScreen,含 kDst no-op)全部位精确对齐
  `PorterDuffBlend`。11 个双项模式共享单引擎
  `result = (s*src_scale)>>8 + (d*dst_scale)>>8`(AlphaMulQ 截断语义),
  scale 常量(来自 sa)或 per-pixel(dst alpha 经 TableLookupBytes 广播);
  Plus=饱和加、Modulate/Screen=MulDiv255Round 精确 u16 复刻
  (`t=p+128;(t+(t>>8))>>8`,p≤65025 全程 u16 内精确);标量尾巴直接调真实
  `PorterDuffBlend`,测试参考亦然——参考与实现不再是两份手抄公式;
- **关键代数结论**:PorterDuffBlend 里 sa/da 为 0/255 的全部快捷分支是统一
  scale 公式的精确特例(`(c*256)>>8==c`,`(c*1)>>8==0`),向量码无需复现分支;
- **premul 是混合求和型模式(SrcATop/Xor 等)的字节安全前提**(per-channel ≤255
  仅对 premul 成立),这是加速器的保证输入域;Validate/测试的 dst 一律折成 premul;
- Release A/B(交替 3×3):SrcOver 场景新旧持平(旧 1631/1669/1677μs,
  新 1694/1668/1675μs,重叠噪声带)——模板引擎化对热路径零代价;
- 教训(测量):**绝不能在 Debug/-O0 构建下做 SIMD A/B**——Highway 内联算子
  全部被 outline 成真实函数调用(反汇编可见循环体内 bl 到 `operator*`/
  `PromoteTo`),同一份代码在 -O0 下呈现 47% 伪回退;A/B 前先确认
  CMAKE_BUILD_TYPE。教训(kRGBA):skity 的 ColorType::kRGBA 内存字节序是
  [R,G,B,A](小端 u32 = 0xAABBGGRR),内核边界统一 PMColorSwapRB 一次进出;
  legacy NEON 路径的 PMColorSwapRB 往返正是同一原因。
- **加速器 on/off 分场景**(commit ff8806b7,运行时开关在同一二进制内交替,
  arm64 Release 3×3 中位数,μs):

  | 场景段 | accel | legacy | Δ | 占全场景 |
  |---|---|---|---|---|
  | BasicShapes | 34.8 | 46.7 | -25% | ~2% |
  | PathEffect | 173 | 188 | -8% | ~10% |
  | DashStroke | 138 | 160 | -14% | ~8% |
  | Text | 416 | 446 | -7% | ~25% |
  | Gradient | 681 | 684 | 0 | ~40% |
  | EvenOddFill | 25.5 | 35.1 | -27% | ~1.5% |

  全场景 1670 vs 1894μs(-11.8%)。**内核在能到达的地方有效(纯 solid 填充
  -25~27%),但收益天花板在覆盖范围而不在内核**:Gradient 完全不进 solid 路径;
  Text 走 `DrawGlyphsInternal`→把字形轮廓当 path 光栅化(非 A8 atlas),
  时间花在光栅化大量小轮廓而非混合。推论:剩余里程碑的收益排序为
  M1b-4 gradient fetcher(~40%)> M2 glyph atlas(~25%)> 其余;
  在这两项落地前,solid 内核再怎么优化对端到端都是个位数百分比。

**M1b-4a 记录(2026-11,arm64,linear/radial + Src/SrcOver)**:
- 设计从"逐像素精确链"中途转向 **512 项 LUT**(Skia/blend2d 同款):精确链的
  逐像素停点搜索 + 动态 gather + 栈往返使其与 legacy 标量打平(实测 0 收益),
  LUT 把检索变为 定点索引 + 2 次标量取数 + u16 有符号增量 lerp;LUT 由
  `BuildGradientLUT` 用精确 legacy 链逐项烘焙(含 tile/硬停点/预乘),
  t 的计算(map/snap/remap/decal)保持与 legacy 逐位一致;
- 精度契约:与 legacy 标量链差 ≤4/通道(网格量化+lerp 舍入+premul 插值次序
  叠加),远小于 GPU 交叉容差;kRepeat 的 t→1 不连续(fract(1)=0 跳回
  colors[0])用**左极限约定**(LUT 末项取 t=1-2/4096),legacy 在 snap 带内
  自身的 1px 翻转语义不复刻;
- 本片连环坑(全部已修,均有单测锁定):①`SWSpanBrush::Brush()` 非虚——
  加速 brush 的覆写从未被调用,加速臂静默跑 legacy;②decal/edge/last 三个
  早退的覆盖顺序,decal 必须最外层;③kRepeat 包裹接缝的 LUT 跨跳变插值;
  ④`1.0f-FLT_EPSILON` 舍入回 1.0f,且 legacy 的 snap 带宽 1/4096 吞掉一切
  ulp 级左极限——左极限必须在 snap 带外取;⑤min/max 化 lerp 把权重镜像
  (下降通道算成 true(1-f)),f≈1 时落到错误端点——必须用有符号增量+
  算术右移;⑥加速 brush 的 LUT 构建在开关检查之前执行,legacy 臂白交税;
- **既有的跨架构不一致(待决策)**:arm 的 legacy NEON 混合
  (`PMSrcOverNeon` 等)与标量 `PorterDuffBlend` 在 28.6% 的 (sa,d) 组合上
  差 ±1(穷举验证)——x86 与 arm 的 legacy 渲染本来就不一致。accel 锚定
  标量语义,开启 accel 反而使 CPU 输出跨架构确定;是否把 NEON 统一到
  标量语义(改变 arm 既有输出 ±1)留给单独决策;
- 附带发现:Highway 的 NEON `Sqrt` 是 rsqrte+NR 近似(非正确舍入),精确
  链方案下会是隐患,LUT 方案将其吸收;
- 性能(arm64,M 系列):**持平**——Gradient 段两臂均 ~175μs。该机器标量
  浮点极强,legacy 逐像素链本来就快;收益预期要在部署目标 x86 KVM 上
  验证(标量吞吐相对向量更弱,预期收益更大),列入 M1b-4d;
- 端到端测试改为容差(accel vs legacy ≤4/通道,含 NEON ±1 叠加),
  fetch 级独立标量镜像 60 轮随机配置 ≤4,Validate 保险丝扩至 4 个梯度
  内核(容差 4,repeat 接缝带跳过)。

**宽度泛化与 x86 首次实测(2026-11,commit b52d54fb/99b4c089)**:
- 内核改为宽度无关(`ScalableTag`):同一源码 NEON/SSE=128-bit、AVX2=256、
  AVX-512=512 实例化;shuffle 控制改算术构造(`(iota&~3)+byte`,宽度无关),
  LowerHalf/UpperHalf+Combine 结构天然宽度无关,钉死宽度的只有 tag/表/定长
  数组。chunk 循环方案在 NEON 上回退 20%(2×8B 载存替代 1×16B)后弃用;
  arm64 实测与 128-bit 版逐位一致、性能持平;
- **x86 首次实测(Core Ultra 7 255H,MSVC,dispatch SSE4)——部署目标兑现**:
  premul 场景 **1545μs vs 4508μs legacy = -66%**(对照 arm64 仅 -12%),
  纯混合微基准 **9.8-13.2×**。证实了"x86 legacy 的 fetch+blend 两半都是
  纯标量(无 NEON 路径),向量化收益远大于 arm"的预判;
- MSVC 工程三连修(99b4c089):①`SW_ACCEL_API` 复用 `SKITY_API`——MSVC 的
  WINDOWS_EXPORT_ALL_SYMBOLS 不从静态库填导出表,必须让 dllexport 指令
  随归档成员进入 skity.dll;②micro bench 链接顺序(skity.lib 亦提供开关
  符号,后扫归档触发 LNK2005);③**MSVC 禁用 AVX2 目标**:多目标 TU 必须
  按基线 ISA 编译(MSVC 无 per-function target 切换),该模式下 MSVC 以
  128-bit 建模向量状态——AVX2 内核把每个 256-bit 值拆成两个 16B 栈存再
  32B 重载,无法 store-forward(~15-20 cycle/处,SrcOver 引擎每 8px 三处),
  实测 AVX2 0.5 Gpx/s vs SSE4 3.6 = **7× 回退**;`/arch:AVX2` 全 TU 可达
  5.6 但会把 VEX 编码泄漏进 SSE 拷贝,不可用。后续正解 = blend2d 式
  **每目标单独 TU 编译**(CMake 后缀注入,AVX2 拷贝独立 /arch:AVX2),
  列入 M4;
- Windows 上 `*_Legacy` A/B 臂语义失效(开关切的是 exe 内静态副本而非
  DLL 的),对比测试需在 macOS/Linux 跑;
- **LUT 跨 draw 缓存**(`AcquireGradientLUT`):thread_local 8 槽轮转,
  键 = 停点表 + tile(哈希快筛 + 全量比对防碰撞),**矩阵不参与键**——
  动画渐变(同停点、变矩阵)逐帧全命中;指针仅保证当前 draw 有效(文档化
  契约)。消除了每帧每渐变 512 次标量链烘焙(arm64 ~6% 段时间;x86 上
  标量链更慢,收益更大)。arm64 实测持平(166-167 vs 167-168μs);
- **多线程注意(M4 band 并行时)**:thread_local 使缓存结构本身无竞争,
  但指针契约是"获取线程内、当前 draw 内有效"——**禁止把带 lut 指针的
  params 跨线程分发**(获取线程继续取新渐变会轮转覆写槽,使用线程读到
  别的渐变颜色,静默错色不崩溃)。并行接法:worker 各自 Acquire(每唯一
  渐变每线程一次构建,缓存跨帧保温)或交付时拷贝 2KB 表;除非 profiling
  证明两者皆痛,不引入共享引用计数缓存。

**M1 收尾记录(2026-11,28 模式全表完成)**:
- **标量参考先行**:advanced 模式此前在 CPU 上回退 kSrcOver(LOGE)+私有
  unpremul SoftLight,与 GPU 不一致。现 `PorterDuffBlend` 将 14 个 advanced
  模式(Overlay/Darken/Lighten/ColorDodge/ColorBurn/HardLight/SoftLight/
  Difference/Exclusion/Multiply + 4 HSL)全部路由到 premul f32 域的
  `AdvancedBlend`——逐表达式镜像 GPU 的 WGSL 生成代码(含 component 助手
  的 guard、SrcOver 结果 alpha、HSL 的 set-color-luminance/saturation);
  量化 = clamp[0,1] × 255 + 0.5 截断,与内核逐位镜像。arm NEON 路径对全部
  advanced 模式旁路(它对未实现模式静默不写,原守卫只挡 SoftLight);
- **内核分三档**:coeff 模式 = 整数 SIMD(位精确,14×);可分离 advanced =
  f32 SIMD(交错布局 + alpha 广播 + 逐 lane select,除法用 IEEE 精确向量
  Div、guard 的未选分支产生的 Inf/NaN 被 select 丢弃——与标量 select 同构;
  位精确,SoftLight 因 Highway NEON Sqrt 近似为 ±1,保险丝表有意不含它);
  4 个 HSL 跨通道 = 标量内核(直接调 PorterDuffBlend,位一致由构造保证,
  向量化留待确有需求时);`SupportsSolidMode` → 全部 kLastMode;
- 实测(arm64):Overlay 3.0×、ColorDodge 2.7×(f32 域 + 转换固有开销,
  对比整数域 14×);28 模式 × 20 轮随机位精确矩阵通过;
- **M1 至此完整交付**:M1a 行缓冲、M1b 全模式内核表 + 函数表 dispatch +
  Validate 保险丝 + premul 强制 + gradient LUT 加速器,x86(-66%)/arm64
  双平台验证。遗留:M2 结构项(glyph atlas/clip/行直连)、sweep/conical、
  AVX2 独立 TU(M4)。

### M1 整体状态(2026-11 关闭)

**已交付并验证**:
- 光栅化前端:`CoverageRowBuffer` 混合行缓冲(O(1) 常量段直发 + 稠密 u16
  AA 累计),legacy 双 builder 与已知 bug(blit_two_alphas 错位)一并清除;
- 合成后端:Highway 加速器 `skity_sw_accel`,**全部 28 个 BlendMode 有内核**
  ——15 coeff 模式整数 SIMD(位精确,纯混合 14×)、11 可分离 advanced 模式
  f32 SIMD(WGSL 对齐,3×)、4 HSL 标量内核;函数表 dispatch + 运行时开关
  (仅 2 个导出符号)+ Validate 首帧保险丝 + premul/kRGBA 门卫;
- 梯度:linear/radial LUT 加速(512 项精确链烘焙 + 跨 draw 线程本地缓存,
  矩阵不参与键);sweep/conical 暂回退 legacy;
- CPU 标量参考:advanced 模式从"SrcOver 回退"修正为 WGSL 逐表达式对齐
  (这是 GPU 对齐的必要修复,也是 advanced 加速的对照基线);
- 工程面:MSVC(导出/链接/AVX2 禁用)、iOS/Android 打包路径(编译期开关)、
  宽度泛化(NEON/SSE 128-bit 实测,AVX2/512 已实例化待 MSVC 独立 TU 启用)。

**验证状态**:arm64(位精确矩阵 + 全量单测 1269/1274,仅剩 Arena 环境项)、
x86/MSVC(场景 -66%、纯混合 9.8-13.2×,Core Ultra 7 255H)。

**有意遗留**(非阻塞,均有记录):M2 结构项(glyph A8 atlas、raster clip、
kernel 直连行缓冲——Text 段 ~25% 是下一个最大杠杆)、sweep/conical、
AVX2 独立 TU(M4)、Windows 上 *_Legacy A/B 臂失效、两个待决策项
(arm NEON 统一、Color4fToColor 舍入等 legacy 瑕疵)。

### M2-0 记录(2026-11-24,测量/回退设施修复,先行切片)

M2 动工前先修测量设施,过程中发现 **三处 M1 记录与事实不符**,均已证实、
修复并有单测锁定:

1. **运行期开关双镜像(自 f54a5a32 起失效,不限 Windows)**。
   `skity_micro_bench`/`skity_unit_test` 静态链接 `skity_sw_accel` 且排在
   `libskity` 之前,exe 内自带一份 `SetEnabled/IsEnabled/g_runtime_enabled`,
   而渲染器(libskity 内)读另一份——`*_Legacy` 基准臂和端到端 A/B 测试
   切的永远是 exe 本地副本。**M1 所有场景级「accel vs legacy」数字因此
   无效(两臂都在跑加速路径)**:「全场景 -11.8%」「Gradient 持平」
   「arm64 -12%」及第 6 节分场景表全部作废;纯混合微基准
   (直调 FillSolidSpans)不受影响;x86 -66% 的对照臂来源同样存疑,
   需在修复后的构建上复测。修复:开关状态移入 skity 目标自己的 TU
   (`src/render/sw/accel/sw_accel_switch.cc`,CMake 在 SKITY_SW_ACCEL 块
   `target_sources` 进 skity),加速库只留内核;`FillSolidSpans/
   FillGradientSpans` 不再读开关(调用方门卫),`Available()`(Validate
   保险丝)保留在库内。nm 验收:测试/基准二进制对开关符号均为
   undefined import(来自 libskity)。
   **修复后重测(arm64 M 系列,7 轮中位)**:全场景 1105 vs 7760μs
   (-86%)、BasicShapes 33.8 vs 294μs(-88%)、Gradient 171 vs 1179μs
   (-86%,此前「arm64 梯度持平」即本缺陷所致)、Text 355 vs 528μs(-33%)。
2. **梯度加速 brush 的运行期回退输出全透明**。`AcceleratedGradientColorBrush`
   继承返回透明的基类 `CalculateColor`,开关关闭/保险丝熔断/配置拒绝时
   落入该路径——示例按 S 切 legacy 会丢全部渐变;端到端测试因缺陷 1
   两臂同跑加速而从未发现。修复:构造时持有真实标量
   Linear/RadialGradientColorBrush 作为 fallback;
   `GradientCanvasAccelMatchesLegacy` 增加两条断言:legacy 臂必须真的
   画出渐变(防回退失效)+ 两臂必须存在 LUT-vs-标量差异(防双镜像复发,
   solid 模式两臂逐位相同无法承担此断言)。
3. **M1a 的 `blit_two_alphas` 缩放是语义回归**。legacy 累计路径
   (SpanBuilder)接收 a1/a2 原值(已按子扫描线切片表达);M1a 引入
   `scale_partial_alpha` 先乘 fullAlpha——45° 斜边覆盖减半(实测
   `(110*128)>>8=55`,两条半步累计 110,legacy 为 220)。这是
   ClipPathDifference(62 像素差)、PositionedGlyphs(68 像素差)、
   DrawDegenerateCubic(120 像素差)三个 golden 红例的共同根因。
   已恢复原值直传(仅此一处;blit_single_alpha 的缩放与 legacy 一致,
   保留)。
   同批修复 **CoverageRowBuffer 发射不变量**:direct run 与稠密脏区间
   (或另一个 direct run)重叠时必须折叠进稠密累加器(`FoldDirectRunsIntoDense`,
   O(1) 范围预检保住 AAA 行的常量路径),否则 flush 发出两条重叠 span,
   同一像素被 SrcOver 混合两次(描边角部实测 208+48 双混合变暗)。

**软件 golden 基线判定**(merge-base `5d2af705` worktree 构建 + 三方像素
对比;merge-base 上 4 条基线全部精确复现 → 差异确系分支引入):

| 用例 | 修复后 vs 基线 | 判定 |
|---|---|---|
| ShapeGolden.DrawDegenerateCubic(共享 GPU 基线) | 200 像素全部 ≤2(与 main 相同的 NEON 舍入水平) | 无需重录,通过 |
| ClipGolden.ClipPathDifference | 21 像素 >2(≤50 容差内);残余为 span 合并喂给 spans_subtraction 的边界近似 | 无需重录,通过;M2-3 raster clip 重做时一并消除 |
| SoftwareTextGolden.PositionedGlyphs | 3 像素 ≤2 | 无需重录,通过 |
| SoftwareTextGolden.ClipRect(require_exact) | 42 像素 ±1 = NEON→标量统一的预期输出变化 | 重录 `_sw` 基线 ✅ |

现状:**golden-shape 24/24、golden-text 2/2 全绿**(`--backend=software`)。

**arm NEON 混合统一(M1 遗留决策落地)**:删除 `sw_render_target` 的
`ProterDuffBlendNeon` 路径(BlendPixelH 全平台标量;`blend_mode.cc` 的
NEON 块与声明一并删除;`color_priv_neon` 的采样助手被 PixmapBrush
最近邻路径使用,保留)。arm legacy 输出与 x86/加速路径逐位一致,
「28.6% 的 (sa,d) 组合 ±1」跨架构漂移消除。代价:legacy 图像 1:1 blit
2.3→6.2 ns/px(兼容路径,M2-1 SIMD 图像管线取代)。

**新基准基线**(arm64 Release,accel on,加入 `sw_benchmarks.cc`):
逐次绘制开销 **810 ns/draw**(1 万个 6×5 矩形,M2-3/M2-4 目标)、
缩放线性采样 **38.7 ns/px**(M2-1 目标)、文字 **3.7 μs/glyph**
(M2-2 目标)、1:1 最近邻 blit 6.2 ns/px。

单测 1275 项:1270 通过 + 3 跳过 + 2 失败(既有 Arena Release death test
环境项),新增 `SWCoverageRowBuffer.OverlappingDirectRunFoldsIntoDenseCoverage`。

### M2-1 记录(2026-11-24,图像采样)

**交付**:

1. **`cover & global_alpha` 位与 bug**(`SWSpanBrush::Brush()`):位与改为
   `MulDiv255Round` 乘法折算。仅影响 PixmapBrush(solid/gradient brush 恒传
   global alpha 1.0,`MulDiv255Round(cover, 255) == cover` 恒等):半透明
   paint 下的 AA 图像边缘此前严重过不透明(cover 128 × alpha 128 实际混在
   128 而非 64——部分覆盖 span 直接被吞成 alpha 位模式)。加速梯度路径的
   原始 cover 直传与该恒等式一致,不受影响。
2. **标量 cubic**:`BitmapSampler::SampleUnitCubic` 镜像 GPU
   `wgsl_texture_fragment.cc` 的 fast-bicubic(cubic_weight +
   cubic_sample_1d 每轴折叠出两个加权点 + 4 次双线性采样合成,16 个最近邻
   tap → 4 次双线性);每个子采样点按 tile 模式二次 remap(与 GPU shader 的
   per-sample remap_float_tile 对应);kRepeat 包裹沿用
   `SampleUnitLinear` 的 tap 处理。取代原「cubic 回退 bilinear」。
3. **SIMD 图像引擎**:`ImageParams`(纹理基址/矩阵/tile/filter/alpha type/
   global alpha)+ `FillImageSpans`(nearest/linear × kSrc/kSrcOver 共 4 个
   kernel,HWY dispatch)。uv 变换与 tile remap 走 f32 lane,texel gather 走
   偏移数组 + 标量取字(基线 target 无 SIMD gather),双线性组合逐位复刻
   `SampleUnitLinear` 的浮点链,premul(A phaType)/coverage(AlphaMulQ)/
   blend 折叠走既有 u16 引擎算子。decal 蒙版在原始 uv 上先行判定(与
   GetColor 次序一致);所有索引在 tile 寻址后统一 clamp,溢出/越界 uv 也
   不会越界 gather。Validate 保险丝扩至图像 kernel(2 alpha type × 2 filter ×
   4 tile 组合 × 2 mode × 2 cover,位精确)。
4. **PixmapBrush 挂接**:`Brush()` 覆写把整个 span 列表一次交给加速器;
   构造期判定加速条件(kRGBA 纹理、色彩变换 noop、非 cubic、无 color
   filter、kSrc/kSrcOver、有限矩阵、偏移 fit u32),其余配置(cubic、色彩
   过滤、非 noop 色彩空间、其它 blend)留在标量 sampler 路径。
5. **逐像素 src 混合引擎提取**:`VariableSrcOverStore`(r = s +
   (d*(256-sa))>>8,掩码尾组 + **零填充栈缓冲**)由 gradient/image kernel
   共用;顺带修复 gradient kernel 尾组 `LoadU` 对 span 末尾的越界读(行末
   最后一组可达 vl-rem*4 字节越过缓冲区)。
6. **arm NEON 采样统一到标量语义**(M2-0 混合统一同款决策):删除
   `PixmapBrush` 的 `CalculateImageColorsNeon` 路径——`vmlaq` 的 FMA uv
   数学与标量链差 ulp,arm/x86 legacy 输出本就不一致;加速内核锚定标量
   链后,legacy 臂保留 NEON 只会污染 A/B。`color_priv_neon.hpp` 随之失去
   全部使用者,M2-0 记录中「采样助手保留」的状态就此失效(文件已删除)。

**位精确经验(本轮方法论核心)**:SIMD kernel 与标量链「表达式相同」≠ 位
相同,编译器收缩形态必须逐链匹配(均有单测锁定):

- 组合式 `w00*v00 + w10*v10 + w01*v01 + w11*v11` 被 LLVM **前端**收缩成
  fmadd(fp-contract=on,**-O0 也收缩**),而标量 sampler 的乘与加隔着 glm
  算子函数边界、不收缩 → kernel 侧把四个乘积拆成独立语句(独立语句 =
  独立 full expression,前端不跨语句收缩);
- uv 链 `(fx*m00 + fy*m01) + m02` 的标量版被收缩成
  `fmadd(fx, m00, fy*m01) + m02`(**第一个**乘积融合、第二个乘积先舍入,
  反汇编确认),而 kernel 的 hwy 算子(NEON intrinsics)天然不可收缩 →
  必须显式 `MulAdd(fx, m00, Mul(fy, m01))` 匹配同一形态;MulAdd 参数顺序
  反了(融合第二个乘积)仍是错;
- 验证集同时覆盖 Debug(-O0)与 Release(-O3)构建(SWAccel 10/10 双侧)。

**性能(arm64 Release,`cmake_bench_release`;Debug 构建的数字无效,见
M1b 教训——本轮重蹈后再次确认)**:
缩放线性采样 500×400 **966μs vs 7263μs = -87%**(4.8 vs 36.3 ns/px,
M2-0 锚点 38.7 ns/px 闭环);全场景 premul 986 vs 7958μs = -88%
(M2-0 记录 1105 vs 7760 = -86%,增量来自场景内的图像段接入);
逐次绘制 757 ns/draw、文字 3.44 μs/glyph(M2-0 锚点 810/3.7,噪声带内)。
采样链路级(探针直拍 `FillImageSpans` vs 逐像素 `GetColor` 链,同轮测量,
legacy 臂未计 blend/brush,比例偏保守):linear 1:1 与 2× 缩小
**5.2 vs 29.0~29.6 ns/px = -82%(5.6×)**,nearest 1:1 **1.3 vs
12.2~12.8 ns/px = -89%(9.3×)**;端到端 1:1 nearest blit 973μs/800k =
1.22 ns/px(M2-0 legacy 锚点 6.2 = -80%)。测量注意:Validate 保险丝的
一次性成本(约 30ms)会摊销到进程内第一个基准配置上——采样级 A/B 必须
先空转一轮再计时。

**GPU 基线一致性(probe 实测)**:`image_cubic_catmull_rom` /
`image_cubic_mitchell`(GPU 共享基线):max channel diff = 1,无任何像素
通道差 >2(81.6% / 76.4% 像素逐位相同)——CPU cubic 与 GPU fast-bicubic
的浮点残差全部落在 ±1;cubic 基线无需重录,旧 bilinear fallback 时代的
宽容差通过也升级为 ±1 级一致。

**验证**:golden-shape 284/284、golden-text 8/8 零失败(`--backend=software`,
含 4 个 ImageGolden——nearest/linear 面板直接打 SIMD 路径、cubic 面板打
标量新路径);单测新增 `ImageSpansMatchLegacySamplerChain`(对真实
BitmapSampler + PorterDuffBlend 链位精确:premul/unpremul × 双 filter ×
4 tile 组合 × 双矩阵 × kSrc/kSrcOver × 双 global alpha)与
`ImageCanvasAccelMatchesLegacy`(canvas A/B 双臂位相等:tile-mode shader、
非 sRGB 纹理、半透明 paint、cubic 各走对应路径);Debug + Release 双构建
单测全绿(Release 目录 7 个 ShaderWriter 失败为该目录 WGX_SPIRV_BACKEND=OFF
的配置遗留,与本片无关)。

### M2-2 记录(2026-11-25,glyph A8 atlas)

**方案取舍**(为什么是 mask atlas 而不是"span 缓存"):
1. **表示形态决定混合内循环**——24px 字形 ≈ 50~80 个 1~3px 碎片 span,重放
   span 缓存仍是逐 span 分支 + 标量混合;稠密 A8 行直接吃 SIMD(M2-1 实测
   nearest blit 1.3 ns/px 那一档)。文本是碎片化惩罚最大的负载。
2. **FreeType 原生输出就是 A8 mask**(`FT_RENDER_MODE_NORMAL`),mask 路径的
   "光栅化" = FreeType 渲染 + memcpy 进 atlas;span 缓存要么保留自研扫描
   转换器(正是要删的成本),要么把 mask 再转 span(白绕一圈)。
3. **设施已在**:`src/render/text/atlas/` 的 AtlasBitmap(纯内存打包页)+
   ScalerContext 的 PrepareOwnedImage 是 GPU 字形管线的现成生产链,缓存 key
   (GlyphKey = PackedGlyphID + ScalerContextDesc)已定型;CPU 复用同构,
   span 缓存是两边都要新建的设施。GPU/CPU 对称。
4. span 缓存的正确场景是**大路径反复填充**(M2-4/M4 范畴),与文本的
   "海量重复小图元"是不同形状的负载。

**实现**:
- `SWGlyphAtlas`(进程级、mutex 保护):AtlasBitmap 512×512 A8 页惰性分页,
  miss 时经 `ScalerContextCache → PrepareOwnedImage` 渲染并插入;key = 全量
  ScalerContextDesc(字号/scaleX/skewX/**设备 2×2 变换**/hinting/edging/
  亚像素开关),缩放/旋转文字按矩阵桶缓存,与 GPU 行为一致;
- 落位契约(port 已文档化):packed phase 融进 mask、`origin = bitmap_left -
  phase`,blit 位置 `quantized pen + origin` 恒为整数网格点;
- 准入(run 级):fill + 非 color emoji + 无 shader/color filter + 目标
  premul kRGBA + 无 path 裁剪(HasClip → M2-3 后放开;rect 裁剪经全局 clip
  bounds 天然生效);kTooLarge/kInvalidImage 字形逐个回退 path 管线
  (**path 懒加载**:命中的字形不再 LoadGlyphPath);stroke 文字走原管线;
- 混合:kSrc/kSrcOver 走新 SIMD kernel(`BlendMaskRect`:mask 字节经
  TableLookupBytes lane/4 广播 → MulDiv255Round 折 global alpha →
  AlphaMulQ 折颜色 → `VariableSrcOverStore`;mask==255 的 lane 保色跳过
  折叠——截断会差 1;lane/4 广播依赖 TableLookupBytes 的 128-bit lane
  局部性,与 BroadcastLaneByte 同一算术,任意向量宽度成立),其余模式标量
  `BlendGlyphMaskRect`(sw_render_target,全模式,与 kernel 位精确);
  Validate 熔断扩至 mask kernel(位精确);
- Debug 构建下 golden 与单测同样有效(本轮 mask 折叠全为整数运算,无
  M2-1 那类 fma 收缩敏感点)。

**测量教训(重要)**:`test-runner.py` 的 golden 套件默认 `--backend=metal`,
**不带 `--backend=software` 时软件专属 case 全部被 skip**——M2-1 记录里
"golden-shape 284/284、golden-text 8/8" 计入的是 GPU 后端 case,软件路径
当时并未真正打到。M2-2 起以 `--backend=software` 的
**golden-shape 24/24、golden-text 2/2** 为准(与 M2-0 口径一致),M2-1 的
图像 golden 在软件后端复验同样通过。bench_release / host_rel 的 CMake 缓存
存在 `SKITY_VK_BACKEND=ON + WGX_SPIRV_BACKEND=OFF` 的不一致状态,CMakeLists
变更触发重配置时才暴露(`cmake -DWGX_SPIRV_BACKEND=ON <dir>` 修复)。

**golden 归因与重录**(M2 计划已批准"接受 FreeType-mask 文字 + 重录基线"):
`--backend=software` 下 PositionedGlyphs 59 像素超容差(max 51,均值 4.6)、
ClipRect(require_exact)36 像素(max 68)——均为 FreeType 光栅化器与自研
扫描转换器在抗锯齿边缘的覆盖值差异,目检实际输出字形/位置/裁剪全部正确后
重录两条 `_sw` 基线。

**性能(arm64 Release,cmake_bench_release)**:
文字 blob(34 字形)**117μs → 7.3μs ≈ 16×**(0.215 μs/glyph,M2-0 锚点
3.7 μs/glyph 闭环;跨构建对比,但量级远超构建方差);全场景 A/B 同二进制
1040 vs 8574μs = -88%(维持 M2-1 水平,场景内文字段收益部分被场景方差吞没)。
单测新增 `MaskRectMatchesScalarChain`(对拍真实标量链,含负偏移表面裁剪)与
`TextCanvasAccelMatchesLegacy`(canvas A/B 位相等 + atlas 反退化断言);
Debug 1274 通过 + Release 12/12(仅既有 Arena 2 项)。

### M2-3 记录(2026-11-25,run-encoded raster clip)

**方案**(讨论定稿,回应"Save/Restore 深栈的内存"关切):裁剪在 clip 时刻
解析成"每像素覆盖",存储走**行程编码**(每行有序 `(x, len, cover)` 段,与
CoverageRowBuffer 输出同构)而非稠密 A8——内存 ∝ 边缘复杂度而非面积,
全屏 path 裁剪 1080p 下 ~10-30KB(稠密 2MB),深栈安全。两档制:
- 第 0 档 bounds(整数 rect 交裁剪,零分配,与既有全局 clip bounds 行为
  一致);第 1 档行程(path 裁剪 / 分数 rect / 混合 op 栈);
- combine 在 clip 时刻一次完成:kIntersect 逐行归并、交叠处覆盖
  `MulDiv255Round` 相乘并拆段;kDifference 逐行减法钳零。leading
  kDifference 从全表面隐式基减起(帧形区域);
- 填充消费统一一条覆盖链:`ClipSpans`(fill span × clip 段,乘法拆段)→
  既有 `MulDiv255Round(·, global_alpha)` → `AlphaMulQ(color, ·)` → blend,
  四类填充(solid/gradient/image/mask)零 kernel 改动;文字走逐行
  staging(glyph mask × stage 行),`HasClip` 门放开;
- 正确性:差分测试锁死——随机 clip op 序列(run/bounds 混合、200 轮)+
  随机 fill spans,行程结果 vs 稠密逐像素参考逐位一致;边界语义
  (覆盖 0 的像素不 blit、小覆盖相乘舍入为 0)与 legacy/Skia blitter 对齐。

**语义变化与 golden 归因(重要)**:AA 裁剪边缘从旧实现的"硬减法"
(`spans_subtraction` 忽略 clip 段覆盖值、整段删除)变为**乘法软边缘**
(Skia AAClip 同款)。ClipPathDifference vs GPU 基线从 21 像素(M2-0 残余)
变为 1000 像素(全 >8,max 255)——M2-0 预言"重做时一并消除"方向错了:
精确的软边缘与 GPU 的**二值 stencil 硬边**差异比近似更大,但这正是
Skia CPU 的语义(CPU 渲染器全程 AA 哲学的延伸),`_sw` 每后端基线存在的
意义就是承载它。重录 `_sw` 基线;**跨后端在裁剪 AA 边缘的分歧(软 vs 硬)
登记为已知语义差异**,M3 交叉容差验收时按边缘带豁免或对齐 GPU。

> **勘误(2026-11-26,main 同步后)**:上文 ClipPathDifference 的归因
> 大部分是错的。真实根因是 `SWCanvas::PushClip` 的 leading kDifference
> 分支把 `DifferenceClip` 参数写反(`diff − 全屏 = 空`),差分裁剪后的
> 蓝色填充**整个消失**(33590 像素差 ≠ "软边语义"),当时误当作软边差异
> 重录 `_sw` 基线、掩盖了 bug。修正参数序后 vs GPU 共享基线仅差 3322
> 像素(2.1%)——这才是软/硬边语义差异的真实量级,M2-0"重做时一并
> 消除"的方向判断其实大体正确。`_sw` 基线已按正确行为重录,并补 canvas
> 级回归单测 `SWCanvas.LeadingDifferenceClipSubtractsFromWholeSurface`
> (既有 `SWRasterClip.LeadingDifferenceFramesTheSurface` 只测了
> `DifferenceClip` 函数本身的参数序,没测 PushClip 接线,故未拦截)。
> 教训:**重录基线前必须先解释每一处差异的机制来源**;量级突变(21→
> 33590)不可能由"边缘近似方式变化"解释。

**顺带退役**:PerformMerge(TODO "not correct")、FindSpan(第三分支 `+1`
off-by-one)、spans_subtraction、RecursiveClip 的 op 匹配逻辑、每次填充的
span 求交。OnDrawPaint 统一走 DoBrush。

**性能(arm64 Release,cmake_bench_release)**:全场景 A/B 同二进制
1009 vs 8136μs = -88%(维持);逐次绘制 805 ns/draw、文字 7.29μs
(0.215 μs/glyph)——锚点全部维持。带 clip 的填充新增逐像素折叠成本,
本场景无 path 裁剪,无回归。
单测新增 `SWRasterClip.*` 5 项(差分 fuzz + 边界 + span 合成 + staging);
`TextCanvasAccelMatchesLegacy` 扩展 path-clip 交/差两种文字绘制;
Debug 1279 通过 + Release 17/17(仅既有 Arena 2 项)。

### M2-4 记录(2026-11-25,行直连整合 + 梯度全 28 模式)

**梯度全 28 模式(staged fetch→blend)**:M2-1 的梯度加速只有 kSrc/kSrcOver
(融合内核取色+混色一趟)。补齐其余 26 个模式走**分级行直连**架构:
- kSrc/kSrcOver 融合内核原样保留(单趟、无往返,不回归);
- 其余模式复用 **kSrc 取色内核做 fetcher**——每 span 先把"稠密颜色行"
  (premul 内存字、cover 已折)取进 512px 栈分级缓冲(>512px 分块),
  再交给 **variable-src 混合引擎**一次混一行:kClear memset / kDst no-op
  在 dispatch 直处理;11 个 coeff 模式 = ScaleKind 表的逐像素 sa 泛化
  (kInvSrcA/kSrcA 由常量变向量,均匀公式与逐像素 shortcut 的等价性
  与 M1b 同理成立);10 个可分离 advanced = f32 引擎,sf/saf 从分级行
  逐像素加载;3 个 HSL 保持标量 PorterDuffBlend 循环;
- `SupportsGradientMode` = 全模式,brush 侧加速门相应放开(sweep/conical/
  color filter/unpremul 仍走 legacy);
- 验证:保险丝 ValidateGradientModes 以**逐像素变化 src**(覆盖 0/255
  shortcut 边界)驱动每个引擎,coeff 引擎与标量混合**位精确**;单测
  `GradientStagedModesBlendOwnFetch` 用 kSrc 跑捕获 fetch 词,断言**所有
  28 个模式**输出 = 对这些词的真实 PorterDuffBlend(coeff/HSL 位精确、
  advanced ±1、SoftLight ±2),覆盖 >512px 分块与 dispatch 接线;
  画布级 `GradientAdvancedModesAccelMatchesLegacy` A/B ±4。

**重要发现(记录进方法论)**:f32 advanced 引擎与标量链存在 **±1/通道**
的最终舍入差——Release(-O2 也含 -O0)标量 `AdvancedBlend` 把
`a*b + c*d` 契约成 fmadd(反汇编证实,342 条),而 Highway 内核显式
Mul+Add 不契约。M1b 的固定位精确保险丝只是测试值集**碰巧**没跨舍入
边界;连续域扫描(随机梯度)必然命中。处理:variable 引擎保险丝对
kOverlay..kMultiply 放宽 ±1(SoftLight ±2 含 NEON Sqrt 近似),coeff
引擎保持位精确(整数构造,结构性)。±1 在 M3 交叉容差(±1~2/255)
之内,GPU WGSL 侧自身也有舍入,不做逐表达式契约形状对齐(M2-1 在
bilinear 上做过一次,成本收益不成立)。

**行缓冲直供消费端 + 删加速态 BrushH**:
- `SWSpanBrush` 退役逐 span 虚函数 `BrushH`(M1 加速时代的扩展点):
  标量回退路径在基类 `Brush()` 内联——span 钳位、cover×global_alpha
  折叠后,稠密颜色行写进**成员复用行缓冲**(此前每 span 堆分配
  `vector<uint32_t>`),一次 `BlendPixelH` 调用交给消费端;
- `SWRenderTarget::BlendPixelH` 增加 premul kRGBA **直连行混合**:
  逐像素 GetPixel/SetPixel/边界检查只在 unpremul 等直连不可服务的
  格式保留;premul 行直接按行指针混合(FastBlend 捷径语义不变,
  PorterDuffBlend 公式不变,输出位一致);
- 加速态不受影响:kSrcOver 融合、图像、mask 内核不变;solid 早已
  `FillSolidSpans` 直连。

**性能(arm64 Release,cmake_bench_release)**:400×300 kMultiply 全屏
梯度 525 vs 1704μs = **-69%(3.25×)**(f32 advanced 数学 + 分级往返,
比 kSrcOver 融合路径的 -89% 低是预期内的)。行直连让**标量回退臂本身**
大减:全场景 legacy 臂 8136 → 4733μs(-42%,BlendPixelH 直连行 +
删每 span 堆分配);加速臂锚点全部维持——全场景 1015μs(M2-3:
1009)、逐次绘制 ~820 ns/draw(805)、文字 7.21μs(7.29)。
单测 15/15 SWAccel 全绿;Debug 32/32(渲染四套件)。

### main 同步记录(2026-11-26,M3-0 前置)

远端 main 在 M2 收尾期间并行补了一批**旧软绘修复 + 软件 golden 扩容**
(f5103227..67c9ff66,#603-#609),已 merge 进本分支。对 M3 规划的影响:

- **main 已占位 M3-1/M3-3 的一部分**:`kSoftwareGoldenFilter` 扩到 ~34
  case(新增 BlendMode.Screen、11 个 ColorSpace、gradient fallback×2、
  Image linear/nearest-colorfilter、RetainedFrames、CullRectClipDrawPaint),
  CI 新增 `osx_software_golden_test` job(shape + ft text,再切 CT text)。
  M3 的清单扩容改为**与 main 协同**:剩余大头是 blend_mode 其余 27 模式、
  save_layer/image_filter 组、skp;
- **main 的修复是针对旧软绘的**,逐个与本分支重写的对应关系:#603
  (DrawPaint 尊重 device clip bounds)分支已有等价实现;#604(color
  filter 组合顺序)共享代码直接生效;#605(NEON screen 饱和)分支已删
  NEON,标量+内核输出与 main 修复后 `_sw` 基线吻合(Screen golden 绿);
  #606(bilinear 坐标 clamp,负浮点转 u32 UB)共享 sampler 生效,分支
  SIMD 内核的 i32 域 clamp 语义本就与修复后一致;#607(CI)/#609(nearest
  采样保留 color processing + software golden surface 标注 target color
  space)的 sw_span_brush NEON 部分整体过时(分支已删),golden env 的
  color space 标注合并生效;#608(退化梯度解析为 tile color)自动合并进
  分支 GenerateBrush(stop 空间转换之后,语义正确);
- **同步暴露并修复一个 M2-3 真 bug**(见 M2-3 勘误):`PushClip` leading
  kDifference 参数反转,`RecorderGolden.DisplayListCullRectClipDrawPaint`
  (共享 GPU 基线)抓到,`ClipPathDifference` 的 `_sw` 基线按正确行为重录;
- 同步后验证:软件 golden shape 42/42、text 2/2;unit 1290(1285 通过,
  2 失败为既有 Arena death test 环境项,3 skip);
- `ImageGolden.NearestPaintColorFilter` 是**共享 GPU 基线**(无 `_sw`),
  即软绘直接对 GPU 交叉验收的先例——M3-2 交叉容差设施的第一块拼图
  已在 main 落地一例(逐 case 手工形态)。

### M3-0 记录(2026-11-26,全量摸底)

绕过 allowlist(`GTEST_FILTER` 环境变量使 `golden_test.cc` 不套默认清单)把
shape 二进制全部 310 case 在 software 后端跑通,归因分类后按类处置。

**本轮交付**:
- **崩溃修复**:`RectGeometryGolden`(5 case)与 `ColorSpaceCoreReviewGPU`
  (4 case)在 helper 里解引用 `GetGPUContext()==nullptr` 直接 SIGSEGV——
  均为 GPU 管线专属测试(rect-batch/MSAA/P3 snapshot),TEST 体加
  software skip guard;注意 `GTEST_SKIP` 是 **return 语义不是异常**,
  有返回值的 helper 无法承载(第一版编译错误),guard 必须落在 TEST 体或
  void 函数内;
- **GPU 机制 helper guard**(blend_mode 6 处):TextureCopy/SaveLayer
  TextureCopy/ImageFilterSaveLayerTextureCopy/ClipReplay/RestoredClipPath/
  SaveLayerClipReplay——config 强制的 GPU capability tier 在 software 下
  no-op,测不到任何东西,统一 skip;`NativeBlend_/FramebufferFetch_` 系列
  已有 cap guard 自动 skip;
- **15 个基础 blend 模式 `_sw` 基线**(Modulate/Overlay/…/Luminosity)+
  allowlist 扩容:**软件 golden 42 → 57 case 全绿**。归因:面板构图 =
  红圆(r=30)+ 蓝矩形直接混合,~150px 差全部落在圆周 AA 边缘带(解析
  AA vs GPU MSAA 覆盖差穿透进混合结果,15 模式等差分布 130-165px 互相
  印证),与 Screen 的 main 先例同机制;`SaveLayer_` 系列(隔离后
  SrcOver 合成)无需 `_sw` 直接过 GPU 基线;
- 摸底终态:**310 case = 104 过 / 70 失败 / 136 跳过**,全量串跑无跨
  case 状态污染(逐 suite 二分验证)。

**剩余 70 失败的四层归因(M3-1 待办清单)**:
1. **第 0 层:0px diff 但断言失败(9 case)**——`StrokeDepthOverlap`、
   `FilledRRect45DegreeAAEdges`、`TextureCopyPreservesTransformedLayer
   Contents`、`P3TargetSaveLayerComposite`、`DeclaredBlendFilterColor
   ResolvesIntoTarget`(blend filter 色彩解析差 12/255)、
   `DeclaredShadowMatchesImageOnSRGBTarget`(**阴影颜色差 127/255**)、
   `RoundTripPreservesDeclaredShadowOnP3Target`、`FailedSaveLayer
   PreservesMatrix`、`NearSingularDrawPaintPreservesShaderCoordinates`。
   测试内数值断言而非像素比对——**软绘色彩空间/阴影/矩阵保持管线的真实
   差距**,优先深挖(修 bug,不是录基线);
2. **第 1 层:≤500px AA 边缘带(~25 case)**——描边/rrect/curve/checker
   类(`StrokeJoinAndCap` 1310、`CatHeadPath` 1355、`ClipRect` 1847、
   Recorder CullRect 系列等):解析 AA vs MSAA 边缘覆盖差,机制同
   blend 面板,批量目检抽验后录 `_sw`;
3. **第 2 层:500-8000px 混合(~15 case)**——`ClipPath` 3544(max 65%)、
   `CoverageAwareBlendModes` 7995、`DrawYinAndYang` 3255 等:量级超出
   边缘带解释范围,逐个看 diff 图归因(部分可能是 conflation/覆盖累计
   语义差,部分可能挂 `_sw`);
4. **第 3 层:>10000px 或 max 100%(11 case)**——`Tiger` 55929、
   `FallbackPathAndRRect` 44408、`TwoCircleWithTranslate` 31962、Blur
   系列 5 个(stack blur vs GPU 两遍模糊的实现差)、`RadialGradient
   Flags` 30184(max 25%)、`LinearGradientWithColorStops` 16276。
   渐变两个疑似色彩空间插值路径差距(与第 0 层 ColorSpace 断言失败
   同族),blur 系列大概率登记实现差异 + `_sw`。

**第 0 层首查线索(DropShadow,2026-11-26,已修复)**:
`DeclaredShadowMatchesImageOnSRGBTarget` 定位到
`DropShadowImageFilter::OnFilter` 三连缺陷:①declared `Color4f` 直接
线性量化当 sRGB(丢空间转换);②`ColorSetA(srgb_color, mask_a)` 用 mask
覆盖度**替换** alpha,declared 半透明 alpha 丢失;③tint 后的
`filtered_bitmap` 默认 premul/sRGB 声明,回读 blit 再 premul 一次、宽色域
target 上再转换一次。修复(commit ad09b35c):tint 走
`ColorTransformSteps::Resolve(declared, layer空间).Apply` →
`Color4fToColor` → `ColorToPMColor`(与 `BitmapSampler::GetColor` 的 image
decode 链逐位同构)→ `AlphaMulQ(shadow_color, mask_a)`;`HandleFilter`
的 temp layer(sRGB glyph 版两处)补 `SetColorInfo(画布空间)`。
`DeclaredShadowMatchesImageOnSRGBTarget` / `LegacyShadowRidesIntoP3Target`
转绿。**排查过程的方法论教训**:(a) 探针中途一度把正确的 encoded 值
(0.9175,0.2002,0.1385 = sRGB red 的 P3 表示)误当 linear 值,推出
"encode 步失效"的假说——数值归因必须先算准一个已知正确值再对比;
(b) `ColorTransformSteps`/`InvertTransferFn`/`EvalTransferFn` 全链验证
无误,真正的 bug 全在调用方(drop shadow 自己),共享层没有问题。
**新登记缺口**:`RoundTripPreservesDeclaredShadowOnP3Target` 的 wire 形态
是 `Matrix > ColorFilter(Blend) > Blur` 嵌套组合,软件渲染器只实现了
Blur/DropShadow 叶子,`MatrixImageFilter`/`ColorFilterImageFilter` 无 CPU
`OnFilter`(基类空实现)→ 嵌套回放 no-op,case 已加 software skip;
**嵌套 image filter 的 CPU 组合执行**列为 M3-1a 后续工作(也是
ImageFilterGolden 的 Matrix/Compose 系列第 3 层失败的候选根因之一)。

### M3-1b 记录(2026-11-26,AA 边缘批量 + GPU 管线段 gating)

- **20 个 AA 边缘 case 录 `_sw` 并进 allowlist(57 → 77 全绿)**:
  描边宽窄(Tiny/Large/Scaled)、TileBoundary、ConcaveSelfIntersecting、
  Curves、CanonicalEdgesExact(746px 全 ≤2 但超 50px 数量门槛)、
  SimpleShape 7 个(rrect 描边/DRRect/filled)、Recorder CullRect 5 个、
  ClipRRectDifference。抽验目检:filled_rrect diff 94% 部分覆盖像素
  (标准边缘带);curves/tiny_stroke 的 diff 像素不透明(覆盖内外判定
  的浮点边界差,同族);
- **GPU 管线段 gating(不是软件路径的段不再跑)**:整 case skip ×6
  (StrokeDepthOverlap=stencil overlap exact、TextureCopyPreserves
  =texture-copy 合成、FilledRRect45=simple-shape 解析边、Conflation×2、
  ClipUsesGlobalBounds=coverage-AA 基线);多段 case 的 GPU 段
  (coverage/contour/simple-shape)改为**条件包裹**而非 GTEST_SKIP——
  教训:已 PASS 的比较之后再 GTEST_SKIP 会把整个 case 报成 SKIPPED,
  掩盖第一段的验证结果;Recorder 的 CompareRecorderGolden helper 对
  coverage_aa 段 early-return;
- **录制工具坑**:`SKITY_UPDATE_MISSING_GOLDEN=1` 会让**所有段**都录
  (含 GPU 变体目录 coverage_aa_images/ 等),多段 case 录制前先加
  gating,或录制后删除变体目录的 `_sw`(本轮删了 11 个误录);
- 全量终态:**128 过 / 38 败 / 144 跳**(M3-0 起点 104/124+2 崩),
  剩余 38 = 第 2/3 层(Blur 族 5、渐变 flags 族 3、ClipPath/ClipRect、
  CoverageAware、Tiger、SaveLayer 大场景等)+ 嵌套 filter 族
  (ImageFilter Matrix/Compose 3 个)。

**M3-1c 第一批(Blur 族,2026-11-26)**:7 个 blur case(Blur×5、
DropShadow_0_0_10_10、ScaledBlurMaskFilter)录 `_sw`。归因:
`BlurBitmapToCanvas`/`DropShadowImageFilter` 都走
`SWStackBlur(round(max(rx,ry)))`——**各向异性半径折叠成对称方核**
(stack blur 的已知简化),vs GPU 可分离精确核,差异 = 晕区的核形状
分布(max 通道差 ~40/255,16% 像素)。非正确性缺口;**两半径可分离
stack blur 扩展**登记为后续可选优化(对齐 GPU 更近)。嵌套 filter
三 case(Matrix_translate/RotateMatrix/ComposeBlurMatrix)随 RoundTrip/
FailedSaveLayer 一起 skip,等 CPU 嵌套执行落地。allowlist 77 → **84**;
全量 **135 过 / 28 败 / 147 跳**。剩余 28 待归因:渐变 flags 族 3
(RadialGradientFlags 3 万 px/25%——疑似色彩空间插值真差距,优先)、
SaveLayer 大 diff 族 3(TwoCircleWithTranslate 3.2 万/PerspectiveZ0Plane/
ThreeCircle)、Shape 中量级 5(CatHeadPath/DrawCheck×2/StrokeJoinAndCap/
PathTransformFillType)、SimpleShape 残余 5(rrect 变换描边 + Coverage
Aware + YinAndYang)、ClipRect/ClipPath、Gamma ColorFilter×2(457px,
疑似 8bit 表量化 vs GPU 浮点)、DisplayP3AndLinearSRGBDecode、
CullRectClipPathTransform、Tiger。

**M3-1c 第二批(渐变 flags 族,2026-11-26,premul 插值域实现)**:
渐变插值的 **premul 域(非零 gradientFlags)此前软件零消费者**——两列
flag 变体渲染相同,半透明 stops 与 GPU 整面板发散(RadialGradientFlags
差 3 万 px)。实现(commit bf882776):`GenerateBrush` 在 stop 空间
resolve 之后 premul 化停点表(镜像 GPU 的 `Premul` uniform 上传,注意
**不 clamp**——GPU 靠 shader 尾部 clamp 收敛);brush 侧
`FinalizeColor4f` 按域量化——premul 域 clamp RGB 到 [0, A](shader 输出
clamp 的镜像,同时把超 gamut 的 resolved stops(如 sRGB target 上的
P3 红)折回规范 premul 域)并跳过尾部 round-premul;LUT 参考链
`ReferenceGradientColor` 同构镜像。**两个连环坑**:①`GradientInfo` 的
字段名是 `gradientFlags` 不是 `flags`(`flags` 是 `GradientOptions`
的);②**LUT 线程缓存键必须含 premul_stops**——不透明/全透明的表
premul 化后字节相同,不同 flag 变体会碰撞取错表(RadialGradientFlags
修好 premul 后 diff 纹丝不动的根因)。验证:
`GradientClampsBeforePremultiplying`(flags 双臂,clamp 语义)+
`RadialGradientFlags` 直接过 GPU 共享基线;LinearGradientWithColor
Stops(硬停点的 LUT 量化噪声 ≤4 契约)、Gradient/ImageShaderLocal
Coordinates(陡峭渐变区的亚像素采样相位,紧邻列 RGB 交错)录 `_sw`。
allowlist 84 → **88**;全量 **139 过 / 24 败 / 147 跳**。渐变族仅剩
`FallbackPathAndRRect`(4×4 fallback 面板,row0 白 vs 蓝白的整块差,
退化渐变 fallback 色选择与 GPU 的语义分歧,待深挖)。

**M3-1c 第三批 + 收官(2026-11-26,全量 0 失败)**:
- 21 个边缘带/舍入族录 `_sw`:ClipRect/ClipPath(乘法软 clip 边缘带)、
  CatHeadPath/DrawCheck×2/StrokeJoinAndCap/PathTransformFillType、
  变换 rrect 描边 ×4、SaveLayer 小场景 ×4(TwoCircle/ThreeCircle/
  PerspectiveZ0Plane/SaveLayerIsolation)、Gamma×2(圆 AA 边缘经 transfer
  曲线非线性放大——case 注释自证"rasterization noise covered by shape
  goldens")、DisplayP3AndLinearSRGBDecode(全差 ≤2 超数量门槛)、
  CullRectClipPathTransform、Tiger(5.6 万 px **全部 ≤2.5/255**——大图
  AA 边缘累积)、DrawYinAndYang(细弧线边缘);
- `CoverageAwareBlendModes` skip(全部段都是 coverage-AA/contour/simple
  GPU 管线基线,无共享段)、`TwoCircleWithTranslate` skip(layer 经
  MatrixTransform image filter 合成,嵌套 filter 族);
- `FallbackPathAndRRect` 收官:premul 修复后两图 4×4 面板**结构完全
  一致**(fallback 色/alpha 折叠/kSrc 全对),4.4 万 px 全部 ≤2.5/255
  = 平均色量化链的舍入差,`_sw` 承载。**教训:大 diff_pixel_count +
  低 max_diff_percent(≤1%)组合 = 全图舍入/边缘族**,先看 max 再惊慌;
- **终态:全量 161 过 / 0 败 / 149 跳,allowlist 110/110 全绿,
  golden-text 2/2**。M3-1 全部完成。剩余 149 skip = GPU 管线专属
  (coverage-AA/texture-copy/stencil overlap 等,已登记)+ 嵌套 filter
  族(6 case,等 CPU 嵌套执行)。

### 嵌套 image filter CPU 执行(2026-11-26,M3-1 后续,commit 11d14b23)

**交付**:`ApplyFilterNode` 递归核(image_filter.cc)——每节点先执行
input 链,再分派:blur(自带 halo pad)/ drop shadow(声明色 resolve 进
layer 空间 + shadow/src 合成)/ matrix(经变换重采样到映射 bounds)/
color filter(declared blend 色按 GenerateBrush 同规则 resolve 后逐像素)/
compose(递归 outer(inner))。结果以 `shared_ptr<Pixmap>` 传递(Bitmap
move-disabled);内部合成用默认 paint(镜像 GPU filter graph,只有最终
blit 带 paint)。`HandleFilter` 的 temp layer 改为覆盖**未扩展的 content
bounds**(过滤器自己长输出;image filter 的 bounds 走多态
`ComputeFastBounds`,matrix 变换/shadow offset 得以进层),叶子 OnFilter
签名加 `content_bounds`;**mask filter 路径保持旧的预扩展层布局不变**
(零风险)。

**连环坑(全部实测定位)**:
1. **`GetRadiusX()` 的语义是 radius 不是 sigma**(工厂收 sigma 经
   `ConvertSigmaToRadius` 转换存储,`DropShadow(…,3,3,…)` 的 radius=4.33);
2. **SWStackBlur 对贴边内容层的核偏斜**:内容满层(无 pad)时 blur 中部
   alpha 塌到 ~4、角落反而 255——blur 叶子和 shadow mask 都必须先 pad
   (内容居中,halo 预留);这也顺带解释了旧 DropShadow 布局的正确性
   来源于预扩展层的内容居中;
3. **wire 序列化的 DropShadow 是 `Matrix{ColorFilter{Blur}}` 的 input 链**
   而非 Compose 树——`ImageFilterBase` 补 `GetInputs()`,核入口统一先跑
   input 链(GPU 的 HandleImageFilter 同样尊重各节点 input);
4. `Bitmap` 拷贝/移动构造均 delete——核返回值用 `shared_ptr<Pixmap>`
   (Pixmap 的 Data 是 shared);
5. **数值误读浪费时间**:把 `4278059008`(=0xFEFE0000,即 (254,0,0,254))
   误读成 0xFF000030 绕了远路——实际只是 stack blur 内部 ~254 的已知
   量化撞上 `EXPECT_EQ` 精确断言,software 下放宽 ±1 即可。

**遗留登记**:`FailedSaveLayerPreservesMatrix` 仍 skip——它测 layer 内
`SetMatrix` 的**设备绝对矩阵**语义(GPU 对 identity filter matrix 的
layer 直接折叠),软件 layer 是局部矩阵坐标系,属独立的 layer-matrix
语义对齐工作。**终态:全量 166 过 / 0 败 / 144 跳,allowlist 114/114,
golden-text 2/2**;嵌套 filter 族 5 个 skip 全部解除。

### 各向异性 blur + 设备对齐 layer(2026-11-26,commit c2d525a6)

- **各向异性 stack blur**:`SWStackBlur` 拆 H/V 两遍各用 radius_x/y
  (radius≤1 的遍为恒等,H 遍仍拷贝保证下游读到行)。核的 pad 按各向
  半径;`BlurFilter_10_5` 对 GPU 基线的差减半(6452→2840px,max 40→
  12/255),`BlurFilter_10_0` 不再纵向糊。教训:此前 `max(rx,ry)` 折叠
  是把各向异性 case(10_5/10_0)录进 `_sw` 的原因之一,修后两个基线
  重录且 GPU 基线距离显著缩短;
- **设备对齐 layer 模型**(解锁 `FailedSaveLayerPreservesMatrix`,
  共享断言直接过):layer canvas 经完整 CTM 渲染(layer 像素=设备
  对齐,GPU layer 纹理同构),合成 ResetMatrix 后 1:1 blit 到
  `rel_bounds`(设备矩形),不再二次乘 CTM;layer bitmap 分配失败
  (退化巨 bounds)时回退直绘 target(GPU 的 failed-layer 路径)。
  **两个坑**:①合成期间的 Save/Restore 对会递归 OnLayerRestore
  (saved state 带 has_layer)——改 SetMatrix 存恢;②`IsDrawingLayer`
  的 shader 快路径**丢弃 dst translate**(只匹配旧模型 dst.l=0 的
  layer 局部合成矩形)——合成移出该标志外。ThreeCircle/
  TwoCircleWithTranslate 因合成重采样微变重录 `_sw`(max 1% 舍入族)。
- **终态:全量 167 过 / 0 败 / 143 跳,allowlist 115/115,
  golden-text 2/2**。143 个 skip 全部为 GPU 管线专属(已逐类登记)。

**宽度泛化补遗(2026-11-26,commit 6527eacd)**:审查发现内核仍残留
**硬编码的定长栈缓冲**(src_bytes/dst_buf/color_bytes/mask_buf 的
`[64]`、梯度 LUT gather 表与图像 bilinear tap 表的 `[16]` ×14 处)——
循环上限全部按 `Lanes()` 参数化,固定 64B/16-lane 下行为正确,
但更宽目标会静默栈溢出。已统一改为 `HWY_MAX_BYTES` /
`HWY_MAX_BYTES/4` 尺寸。**勘误**:`HWY_MAX_BYTES` 并非全局 64,
而是**按 TU 编译目标定义**(NEON/SSE2=16、AVX2=32、AVX3=64、
SVE=256、RVV=65536,见 set_macros-inl.h)——foreach_target 的每个
目标副本各自取值,修改后每个副本的 scratch 按自身宽度精确尺寸。
**性能上无收益**(噪声级):FillSrcBytes/LoadU 只触碰 vl 字节,
`[64]` 时代未触碰部分与热数据同 cacheline,无额外内存流量;
真正的宽度收益仍在 dispatch 启用 AVX2/512(独立 TU,M4)。结论修正:M1b 宽度泛化
记录中"钉死宽度的只有 tag/表/定长数组"的最后一项至此消除;
`LowerHalf/UpperHalf+PromoteTo/Combine` 的 half 拆分是 u8→u16 展开
的结构性形态(非 128-bit 假设),`BroadcastLaneByte` 依赖的是
TableLookupBytes 的 128-bit **lane 局部性**(4B 像素不跨 lane,任意
总宽成立)。
另:stack blur mask 内部覆盖 ~254(非精确 255),是 `EXPECT_EQ(direct,
Color_RED)` 类精确断言在软件下的固有 1 值差来源。

**第 0 层收尾(2026-11-26,9/9 处置完)**:修复 5(DropShadow×2、
`P3TargetSaveLayerComposite`——`LayerState::Init` 的 layer bitmap 补
SetColorInfo(画布空间),commit ba1d422e、`DeclaredBlendFilterColor
ResolvesIntoTarget`——`GenerateBrush` 入口把 declared Blend filter 颜色
resolve 进 target(`ResolveColorFilterForTarget`,镜像 GPU uniform 解析);
**生命周期教训**:resolved filter 曾放局部 shared_ptr,brush 持裸指针,
GenerateBrush 返回后 use-after-free(单跑侥幸过、全量崩)——brush 持裸
指针的约定要求任何替换 filter 的生命周期挂在 canvas 成员上、
`NearSingularDrawPaintPreservesShaderCoordinates`——渐变末端 ±1 lsb,
software 下放宽 ±1(GPU 保持精确));skip 2(RoundTrip、
`FailedSaveLayerPreservesMatrix`——后者确认 **SaveLayer + image filter
的 layer 内容在软件下整体丢失**(MatrixImageFilter::OnFilter 空实现),
是第 3 层 SaveLayer/ImageFilter 族失败的共同根因,嵌套 filter CPU 执行
是它们的统一解);基线类 2(StrokeDepthOverlap、FilledRRect45Degree
AAEdges + TextureCopyPreservesTransformedLayerContents,均 use_backend
specific 缺 `_sw`,归第 1 层批量)。全量 310 case 终态:
**108 过 / 64 败 / 138 跳**,色彩空间管线(Layer 空间/filter 声明色/
阴影声明色)在软件上与 GPU 语义对齐。

**方法论(本轮教训)**:stdout 的 `GOLDEN_TEST_FAILED_METRICS` 解析必须
按"**最后一个** `test name:` 行"归属——正则 `test name:.*?METRICS` 的
非贪婪跨测试串位曾误报 8 个"全量失败/单独通过"的假阳性,引出一次
"跨 case 污染"误判(逐 suite 二分 + JSON 权威列表复核后排除);gtest
json 报告的 failure 列表才是权威。

### M4 前置讨论(2026-11-26,立即模式并行的路径取舍)

M4 band 并行锚定 DisplayList 回放,但 SWCanvas 默认立即模式(OnDrawXxx
直拍光栅化,OnFlush 为空)——非 DisplayList 调用方的并行需求真实存在。
band 并行的机制前提是「**有全局视野的集中执行**」(拿到完整命令流才能做
band 过滤/调度/interleave),立即模式每 draw 即执行、无全局视野,必须先
攒批。三条路径:

- **路径 A 内部隐式批化**(blend2d BLContext 的实际形态:立即 API +
  内部命令队列 + flush 集中执行):`DisplayList::Draw(Canvas*)` 本身也是
  逐条虚调用,**执行器可与 DisplayList 回放共用同一套「命令批 + band
  执行器」**,SWCanvas 增量仅内部队列 + flush 点(显式 OnFlush/surface
  回读/析构)。代价:读 dst 操作前强制 flush、错误报告延迟、队列持资源
  延长生命周期;
- **路径 B 单 draw 粒度 band 并行**(零语义变化):WalkEdges/AEL 为
  y 单调扫描,band 间行区间不相交、天然无竞争无需排序;clip/matrix 在
  draw 入口已解析为只读。对大图元(Tiger/全屏 path)有效,对海量小
  draw 无效(线程同步开销吃掉收益);相当于 blend2d 两遍调度中「band 级」
  那一遍的退化形态(少了跨 draw 的 job 合并);
- **路径 C 不做,靠进程级并发**(决策 4 主答案):立即模式单帧重的
  调用方迁移 DisplayList 成本低(设施现成,还能吃跨帧缓存)。

结论:**M4 执行器做在公共层**(DisplayList 回放与 SWCanvas 内部队列
共享),DisplayList 重入回放先落地;SWCanvas 隐式批化为同一切片的可选
后半段;路径 B 可作低风险起点单独评估。前置待确认:SSR 实际调用方
立即模式 vs Picture/DisplayList 的占比(主流已录制回放则路径 A 降级为
「执行器预留接口、不实现前端」)。

**路径 B 准入判定**(判据不是面积,是工作量——面积只是最方便的代理
变量):

- 判定式:`预估串行耗时 × (1-1/N) > 并行固定开销` → 切 band。面积是
  坏代理的场景:细长对角线(bounds 大覆盖窄)、大 bounds 被 clip 削到
  一角、hairline(bounds 高但每行覆盖 1px);且精确覆盖要光栅化完才知道,
  **只能用保守上界**;
- 入口零成本可得的估计量:`bounds ∩ clip` 面积 → 合成工作量
  (~1.2-5 ns/px 按 paint 分档,solid ≈1.5、gradient/image 采样 3-5);
  bounds 高度 × 边数 → walk 工作量 ∝ 边数 × 高度(verb 计数用 path
  现成字段,勿临时遍历链表);paint 类型定每 px 系数 + gradient 的
  thread_local LUT 每 worker 首建税(~10μs 级,见 M1b 多线程注意);
- 盈亏平衡数量级(锚点推算):并行固定开销 = dispatch + join fence +
  band 起始活跃边重建(边按 ymin 分桶)+ LUT 首建,估 10-30μs;按 8
  线程、综合 2-4 ns/px:小 draw 6×5 矩形 ≈0.1μs(锚点 810 ns/draw)
  并行必亏;盈亏平衡 = 串行 50-100μs ≈ **2-5 万 px 实覆盖(~150²-220²
  实心块)**;1080p 全屏 solid ≈3ms → 8 线程 ~400μs,阈值无感。中间
  地带窄,粗阈值即可正确决策,不需要精细模型;
- **两级门**:第一门 `bounds ∩ clip` 面积低于阈值(默认 4096px=64²,
  **经 `SWContext::MinParallelDrawArea()` 配置,不写死**——2026-11-30
  定:阈值本就要按部署目标(x86 KVM vs arm)与负载特征校准,且校准
  基准的交叉点各机不同)无条件串行(挡掉 99% 小 draw;glyph run 走
  atlas 不进此路);第二门过门后估算串行耗时超阈值才并行(内部参数,
  不暴露——两个阈值可配出矛盾组合,调用方可感知的只有「多大的图算
  大图」),**band 数随面积自适应**(blend2d band 高度 8-64 可变同
  逻辑,cell 缓冲 ≤256KB 约束单 band 内存),边多的大 path 光栅化项
  重、同样过门;
- 校准:`sw_benchmarks.cc` 加「同一 draw 串行 vs band 并行」面积扫描
  (32² → 1080p 对数),交叉点读出 + 2-3 倍安全余量定阈值(宁可漏并行
  不可错并行——错并行在小 draw 密集场景是净亏损),校准结论更新
  MinParallelDrawArea 的默认值。

### M4 第一切片落地(2026-11-30,单 draw band 并行)

**交付**:`SWThreadPool`(进程级 fork-join 池,惰性 worker,主线程认领
job 0 参与,mutex+cv barrier;static 单例故意 leak 防 joinable-thread
析构 terminate)/ `SWRaster::PrepareEdges+PartitionBands+ScanBand` 拆分
(边表构建排序一次,整数 band 边界分区,跨界边 clone,每 band 独立
CoverageRowBuffer+WalkEdges)/ `SWCanvas::RasterAndBlend`(两级门卫:
`ParallelEnabled && ThreadCount>1 && bounds∩clip 面积 ≥
MinParallelDrawArea`;band 数 = min(ThreadCount, 高度/64+1))/
`BrushDescriptor`(paint 解析与 brush 构造两段化,worker 各自实例化
brush,gradient LUT 每 worker 首次 Brush 时 thread_local Acquire——
契约天然满足)/ 校准基准 `BM_SWBandSweep`(64²→1920²,两臂 + painted
自检)。**`ParallelEnabled` 默认 false 交付、全量验证(位一致矩阵 +
golden 双跑零差异 + TSAN)通过后同日切换默认 true**(golden 复跑
115/115 维持);含 quad 边的 draw 与面积低于阈值的 draw 恒走串行
(行为零变化)。

**位一致的五个连环坑(全部实测定位,高价值)**:
1. **quad 的 `lower_y` 是当前段的终点**(随 UpdateQuad 推进),不是
   quad 总范围——分区判定用 `q_last_y`(否则 quad 后半丢失,整块
   内容消失);
2. **边 clone 拷贝了旧表的 prev/next**:band 链表必须**完整重链中间
   节点**(只接 head/tail 哨兵会让扫描沿旧指针游走进别的 band 的边
   对象——TSAN 一发定位);
3. **`GoY(dst)` 的 x 公式用旧 y**(AOSP 抄写级 bug):串行中该分支
   dead(start_y = 最小 upper,init 不跳行)从未暴露;band init 从
   band_top 跳行触发 x 落后 → 边界行覆盖错位。改用 dst_y(串行
   零影响);
4. **`GoY(dst, y_shift)` 相对累积(`x += dx>>shift`)改绝对式**
   (`x = upper_x + SWFixedMul(dx, dst-upper_y)`,int64 中间值):
   每跳成为边构建态的纯函数——band clone(保留原始 upper 基准)与
   串行同式 → 位一致基石。**两次定点 Mul 之和不等于一次 Mul**
   (分配律不精确),所以 clone 不可重设 upper_x/upper_y,只能保留
   原始值作推进基准;串行 golden **零重录**(单跳内两式数学相等,
   累积差 ≤1 LSB 被既有容差吸收);
5. **相交扰动的 sub-scan 相位不跨 band**:`check_intersection` 在行
   尾种下的 1/4 行强制细分(next_next_y)是扫描历史——band 重启后
   init 尾部**重放活跃集的 check_intersection**(同条件同状态,精确
   复刻;对串行幂等)。漏掉它 = fuzz 自交多边形在 band 前部若干行
   ±1~55 的覆盖差。
排序键:band 列表按 (eff_upper = max(upper, band_top), x_at_eff, dx)
分发时排序(复用 SortEdges 比较器形态);band 0 = 原表前缀,与串行
逐位同源。

**quad 暂不并行(第二切片)**:`KeepContinuous` 把段端点拉到扫描位置
(段-扫描对齐是 WalkEdges 协议的一部分,删掉它 505 断言必炸),段
状态因此路径依赖、band 不可重放——含 quad 边的 draw 在
PartitionBands 内直接回退串行(输出零变化)。数学 chop 也不解决
(串行的段边界被 KeepContinuous 重塑,理论切点与之不同)。

**第二切片尝试记录(2026-11-30,三个协议方案全部实测否决,回退
保持串行门卫)**——目标是让 quad 段序列成为边状态的纯函数(可重放),
三条路线各撞一堵墙:
1. **删 KeepContinuous(段端点纯理论序列)**:段推进后 y 落在理论
   snap 点而非扫描行,`y == next_y` 断言炸——KeepContinuous 是段-
   扫描对齐机制(段链连续性),不是可省的历史污染;golden 实验虽只
   ±1(5 case),断言语义即协议;
2. **段推进限定整数行**(`lower <= next_y` 加 `next_y 取整` 条件):
   **next_y 链可以跳过整数行**(sub-scan 链由活跃边 lower 与相交扰动
   驱动,不保证经过每个整数),跳行时段推进被绕过,AEL 断言连环炸;
3. **改写点与扫描脱钩(规则 X:推进时 `GoY(ceil(lower_y))` +
   KeepContinuous,改写点永远取段耗尽所在的整数行)**:看似最干净
   (快进循环与主循环同构,可精确复刻),但**串行输出本身损坏**——
   段 lower 进入 [y, next_y) 的瞬时使 next_next_y 收集错位,扫描链
   与边状态互相干扰,测试位图出现 winding 断续斑驳(实测 y=394 行
   零/非零交错)。根因:WalkEdges 的 next_y 链、nn 收集、AEL 维护、
   blit trapezoid 的边斜率是一个耦合系统,段的改写时机是其中一环,
   任何「脱钩」都会撕开收集窗口的缝。
**结论**:quad band 并行需要 WalkEdges 扫描协议的重构级设计(如
Skia 的 blitter banding 是把 chop 放在边构建期、扫描协议本身无段
状态),不是局部改造。在此之前 quad draw 保持串行门卫——输出零
变化、基础设施(线程池/分发/门卫)全部就绪,直线场景收益不受影响。
后续候选优先级调整:mipmap(完全正交)> DisplayList 重入(同样
绕不开 quad band 光栅化)。

### M4 架构反转(2026-11-30,blend-band 并行取代扫描-band 并行)

用户提出反转切分点(WalkEdges 不并行,多线程只作用在合成阶段),
实测数据完全支撑:**纯扫描仅 ~1ns/px**(RastePath-only 基准 413μs/40
万 px,CoverageRowBuffer 的 O(1) run 直发),而扫描+blend 的 82ns/px
主体是 **blend 的内存写带宽**(每次 DrawPath 重写 ~6MB 位图,122ms
→ ~48GB/s ≈ 内存带宽墙)——第一切片的 7× 本来就来自 blend 写并行,
扫描并行化是白白承担了 quad 协议风险。新架构:
- `RastePath` 恢复串行原样(整个边分发器删除:PartitionBands/
  ScanBand/CloneEdgeChoppedTo/相交重放);**保留**两个通用正确性
  修复(GoY(dst) 的 dst_y 插值、GoY(dst,shift) 绝对式);
- `RasterAndBlend`:串行扫描 → 门卫 → **spans 按像素量(Σlen)贪心
  均衡切分**(span 是行内不重叠的原子区间,任意切分点安全;同行
  不同 span 允许不同 job——x 不相交)→ 每 job `BlendBandSpans`
  (ClipSpans + solid 快路径/brush);
- 位一致**必然**(同一 spans、同一参数、不同像素)——quad 协议
  问题彻底消失,曲线场景同样并行。
**性能(16 线程 arm64,手测口径)**:直线 128²/256²/512²/1024²/
1920² = 2.8×/4.7×/6.4×/7.9×/**8.8×**(全面优于扫描-band 的
1.29×/2.16×/4.08×/6.77×/7.08×——blend 切分比 band 扫描切分更均衡);
**曲线(大圆,此前 1× 不并行)256²→1920² = 6.1×~9.1×**。
**线程数扩展曲线(同口径实测)**:512²/1920² × 三角/圆,2/4/8/16
线程 = **2t ≈ 1.9-2.0×、4t ≈ 3.3-3.6×、8t ≈ 5.8-7.2×、16t ≈
6.5-9.0×**——2/4/8 近线性(SSR 常见配额直接拿满);8→16 边际骤降
= 内存带宽墙(16 核共享内存控制器),**~8 线程是性价比甜点**;
512² 在 16t 的效率低于 1920²(调度/切分开销占比升高,
MinParallelDrawArea 门卫的正当性佐证)。
验证:位一致矩阵(直线+曲线+quad fuzz)0 容差;unit 1295/1295;
golden 两态各 115/115;golden-text 2/2;TSAN 零竞争。
**教训**:并行化之前先测各阶段耗时占比——瓶颈在哪(此处是内存
带宽)决定切分点应该在哪;把并行做在非瓶颈阶段(AEL 扫描)是
纯风险无收益,还引出了 quad 协议的深水区。

**性能(arm64 16 线程,AA solid 大三角,手测 wall)**:128² 1.29×、
256² 2.16×、512² 4.08×、1024² 6.77×、1920² **7.08×**(112ms→
15.9ms);64² 不并行(n=1,kMinBandRows=64)——**盈亏平衡 < 128²**,
`MinParallelDrawArea` 默认 4096 合理偏保守。**benchmark 教训**:
google benchmark 多线程下第二列时间(items_per_second 的依据)不是
wall——第一列才是;已去掉 SetItemsProcessed,Label 带 painted 自检。

**验证**:位一致矩阵(solid/gradient/AA × 三角/星形/quad 回退 ×
2/3/8 线程,容差 0)+ 40 轮随机多边形 fuzz 位一致 + 门卫测试;
unit 1295/1295;golden 双跑(ParallelEnabled 两态)**各 115/115 零
差异** + golden-text 2/2 + 全量 310 = 167 过;TSAN 零竞争;cpplint/
clang-format 通过。

**配置载体定稿(2026-11-26,并行化前置)**:SWCanvas 目前零配置入口
(`MakeSoftwareCanvas(Bitmap*)`),accel 开关是进程级原子变量——引入
`SWContextOptions`(纯配置 POD,先例 = blend2d `BLContextCreateInfo` /
`GrContextOptions`):

- 作用域分层「**能力进程级,策略 Context 级**」:Validate 保险丝/CPU
  检测/glyph atlas/线程池留进程级;`accel_enabled`、`parallel_enabled`、
  `thread_count` 是调用方对本次渲染的意图,随 canvas 走(SSR 单进程多
  请求下进程级可变全局会互相污染);
- `thread_count`:0=auto(hardware_concurrency,进程级检测一次)、
  1=强制串行(等价 parallel_enabled=false);
- 注入路径三处:MakeSoftwareCanvas 加带 options 的重载(默认参数=现行
  为零破坏)、layer sub-canvas 继承父配置、C API 的 CPU surface 分支
  (M3 已登记遗留一起做);**不做重 SWContext 对象**(GPU Context 持
  设备资源才需要,SW 侧 options 值拷贝进 canvas 成员即可,几个字节);
- **配置解析纪律(M2-0 双镜像教训的推论)**:canvas 创建时解析一次,
  下游(brush/fill 路径)全部值传递,不回头读任何全局;现有
  `SetEnabled/IsEnabled` 语义降级为「修改后续创建 canvas 的默认值」,
  A/B 基准逐步迁移到 options 直传;
- **线程池 = 进程级单池(定稿)**:重设施不随 Context 复制(N 个
  Context ×M 线程爆炸),Context options 只配配额(执行时取
  min(配置, 池容量));池接口按「借 N 线程执行一批 job」设计,不暴露
  池本身,留将来 per-request 差异化的升级缝。

**勘误与落地形态(2026-11-26,实现时两轮修订)**:上文的 per-canvas
`SWContextOptions` 方案被否——`SWCanvas(Bitmap*, const SWContextOptions&)`
签名把配置摆成了「画布实例级选项」,而这些是渲染环境级属性(线程数
尤其不该是画布参数;layer 子画布靠内部值穿透也别扭);显式多实例
`Create(options)` + `GetDefaultSWContext()` 双入口方案随后也被否
(`Create` 会被误认成返回默认实例)。**最终落地:`SWContext` 进程级
单例,唯一入口 `Get()`,配置走运行期原子 setter**
(`AccelEnabled/SetAccelEnabled`、`ParallelEnabled/SetParallelEnabled`、
`ThreadCount/SetThreadCount`,0=auto→hardware_concurrency;2026-11-30
补 `MinParallelDrawArea/SetMinParallelDrawArea`,0=恢复默认 4096——
路径 B 第一门面积阈值不写死,按部署校准),公共头
`include/skity/render/sw_context.hpp`。要点:
- `sw_accel::SetEnabled/IsEnabled` 变为单例的薄委托(独立全局原子
  删除),现有消费者(example 按键、单测 RAII、bench AccelToggle)
  零改动;**canvas/brush 每 draw 读单例**(`SWCanvas::context_`、
  `SWSpanBrush::GetContext()`),运行期切换下一 draw 生效,example
  无需重建 canvas;「每 draw 读」与「解析一次值传递」的纪律不矛盾——
  目的本来就是单一数据源(单一镜像),单例原子正是唯一事实来源;
- `MakeSoftwareCanvas` 公共 API 零变化;canvas/brush 持 `SWContext*`
  的间接点即将来多实例化的升级缝;
- 渲染路径 5 处 `IsEnabled()` 读取点清零(grep 验收),4 个内核入口
  的「caller must check」契约措辞改为「caller 门卫 SWContext accel
  gate」,内核行为零变化(仍只查 `Available()` 保险丝);
- 验证:新增 `sw_context_test.cc` 3 项(单例性/委托等价双方向/
  **canvas 创建后切换仍到达渲染器**——梯度 LUT vs 标量差异断言,
  双镜像缺陷的语义级守卫);unit 1290/1290;software golden-shape
  全量 166 过 0 败 143 skip + golden-text 2/2。
- **附带发现的既有回归(与本改动无关,stash 对比证实)**:
  `ImageFilterGolden.BlurFilter_10_5_Perspective` 在 software 后端
  确定性崩溃于 `sw_raster.cc:461` 的 AEL 不变量
  `DEBUG_CHECK(curr_edge->lower_y >= next_y)`(透视矩阵下边跨越
  违反扫描区间假设;疑似 c2d525a6 各向异性 blur/设备对齐 layer 引入,
  M3 记录的 115/115 全绿不含此崩溃)。待单独归因修复。

**透视崩溃归因与修复(2026-11-26,同日完成)**:三层缺陷叠加,全部实测
定位(探针直拍 RastePath 参数 / AEL 边数据 / brush 矩阵):
1. **`CopyWithMatrix` 保留齐次坐标**(glm `matrix * point` 不做透视除法,
   这是**有测试锁定的 legacy 契约**——`Path2D.QueriesCopyXYWithout
   ChangingLegacyGeometryOrDividingByW`,不能改):透视 CTM 下 path 坐标
   滞留 w 倍(本例 ×2000,scan bounds 68000..316000px);
2. **无 clip 时全局 clip bounds = kMaxCullRect**(±1e9),scan 范围不受
   设备约束;
3. **SWFixed 16.16 上限 32767px**:`SWIntToFixed(84000)` 溢出回绕成
   18464,WalkEdges 用回绕后的 y 做初始 `GoY` 外推,把 y 范围仅
   2080..4739 的边推出其 `lower_y` → 断言崩。
   **M3 时代此 case 不崩但内容全丢**(溢出回绕后恰好裁空,旧 `_sw`
   基线目检为全黑空图)——「115/115 绿」是空图对空图,不是正确性。
修复(commit 见 git log):
- **`SWCanvas::CurrentTransform()` 常数 w 折叠**:w 行不依赖 x/y 的透视
  CTM 在 z=0 绘制平面上有精确仿射等价,出口处折叠(除 w + **z 行/列
  标准化**——z 行残留会让 glm 通用逆的 translate 混入 z 列贡献,实测
  +800 = -50 + 0.425×2000,而 MapPoint 只取 2x3 分量)。下游(path
  光栅化、brush 纹理/渐变逆矩阵)全部自动正确。真透视(w 依赖 x/y)
  仍不支持,登记为既有缺口;
- **`GetScanClipBounds()` 与本 canvas 设备尺寸求交**(注意在
  `global_offset_` 应用**之后**——先裁后 offset 会把 layer canvas 的
  全局坐标错误裁进 local 尺寸,SaveLayer 系 4 case 因此全挂过一版),
  作为定点溢出的最后防线;
- 回归测试 2 项(`SWCanvas.PerspectiveTransformMapsPathToDevice` /
  `PerspectiveImageFilterCompositeDoesNotOverflowScanRange`):常数 w
  透视下内容精确落位 + blur 回画不溢出;
- **`blur_filter_10_5_perspective_sw.png` 重录**(旧基线 = 空图;新输出
  与 GPU 共享基线目检同构,halo 差为既有 blur 实现差族)。
验证:unit 1292/1292;software golden-shape **全量 310 = 167 过 / 0 败**
(M3 终态恢复,修复前 166+1 崩)、allowlist 115/115、golden-text 2/2。
**教训**:(a) CopyWithMatrix 的「不除 w」是被测试锁定的公共契约,改
公共函数前先 grep 测试;(b) 定点坐标系(16.16)下 >32767px 的坐标是
静默回绕,必须在进入光栅化前钳制;(c) 全黑基线的 golden 绿不构成
正确性证据,重录/新增 case 时基线内容必须目检。

### M4 DisplayList 批并行(2026-11-30,capture-task + 行带重放)

blend-band 单 draw 并行的结构性盲区:①`MinParallelDrawArea` 以下的
draw 全串行,且每 draw 各起一轮 fork-join(池在 draw 间空闲);②文字
不走 `RasterAndBlend`(A8 mask 逐 glyph 直发)。海量小 draw 帧(文字
密集 UI,路径 A 的目标场景)此前在多线程上仍是串行帧。GPU 侧同构问题
的产业答案=tile binning + tile 内按序重放(TBDR/blend2d),本切片把
同一形状搬进 CPU 执行器。

**最终形态(capture-task + 行带重放)**:

- **拦截点**:`Canvas` 增两个默认 no-op virtual
  `OnBeginPlaybackScope/OnEndPlaybackScope`(protected + friend
  DisplayList;公共头必要改动,是唯一能让既有 `dl->Draw` 全部调用方
  含 C ABI 透明受益的方式),`DisplayList::Draw` 两重载 RAII 包住回放;
- **捕获**:`RasterAndBlend` 在 scope 内把「扫描产物 + draw 期 clip
  快照(shared_ptr)」冻成任务返回;状态 fold 仍在调用线程逐 op 进行,
  无需录制期状态物化或状态预扫描。**固色任务**(无 shader/filter)在
  捕获期一次性解析颜色+blend(与串行 DoBrush 同次数),flush 热路径
  纯 SIMD;**非固色任务捕获期冻结 BrushDescriptor**——descriptor 折叠
  的 `CurrentTransform()` 逐 op 不同,flush 期重推会拿到最后一个 op 的
  矩阵(此 bug 让 22 个 gradient/image/blur golden 挂过一版,靠
  bit-exact 单测抓不到——单测场景矩阵不变,golden 内容矩阵多变);
- **顺序=构造保证**:任务按 bounds 注册进行带(kBlendBandRows=32),
  flush 时 worker 认领连续行带、按 op 序重放带内任务切片(spans 行
  有序,切片=二分一段;glyph 窗口按行裁)。重叠 draw 落同一带、同一
  worker、按序混合→无 overlap 检查、无回放内 flush 边界;不可捕获的
  立即写(StrokeGlyphs/不合格 glyph 路径管线/OnDrawPaint/HandleFilter
  输出/OnFlush)保持 flush-first;scope 出口清零;4MiB 水位防长回放
  无界内存;
- **flush 调度**:逐带像素精确计数(任务 spans 各走一遍)→连续贪心
  分给 worker(每 worker 顺读一段任务内存);聚合像素过
  `MinParallelDrawArea` 才并行,串行回退走同一 band walk(位一致);
- **glyph 捕获**:`FillGlyphs` 的 ready-mask blend 抽成
  `BlendGlyphMaskWindow`(立即/任务共用);mask 指向 atlas 页——页永不
  释放、条目写入后不可变,裸指针跨 flush 窗口安全;gradient 文字走
  不合格分支 flush+串行(与 kStrokeAndFill 的 stroke 先 flush 保持
  绘制序)。

**否决的中间形态**(均有实测数据):①overlap 即 flush + 逐任务
bin-pack——PendingOverlaps 线性扫描 O(n²)(3 万 rect 4.5 亿次相交,
profile `Rect::Intersect` 热点直指),换 32×32 网格后仍是文本帧杀手:
glyph 互相重叠→逐 glyph 串行 flush,文字帧 +25%;②descriptor 惰性化
(为省颜色解析)——与固色快路径不对称,且引发上述矩阵 bug;③超大
draw 捕获期回退 per-draw 路径——行带重放下全屏 bg 按行自然摊到各带,
无需特判。

**实测(arm64,负载噪声 ±5%,探针固定迭代数同进程对比)**:
- 文字帧(100/300 blob × 55 glyph,atlas 命中无扫描):1.0-1.1×
  (blend 占比 ~95% 中每 glyph 摊到的绝对 blend 时间太小);
- 混合帧(全屏 bg + 4800 小 rect + 渐变 + 文字):~1.0×(capture
  ~330μs,并行 flush 收回 ~220μs);
- 极端小 rect(30000 × 30px²):~1.0×(-3% 最差)——scan+固定成本占
  ~88%(profile:main 线程 88% 在 RastePath,15 worker 全程 cvwait),
  blend 份额 ~10% 是并行化理论上限;
- 大 draw 不回退(per-draw 路径原样保留,Tiger 2.8-8.8× 不变)。
**诚实结论**:回放批并行消除了「DL 帧并行度=0」的天花板,收益∝帧内
blend 份额;海量微小 draw 的剩余瓶颈在 scan/每 op 固定成本(逐 op
回放派发、path 构建、atlas 查找),那是扫描级并行的课题(维持 M4
架构反转的否决记录)。

**基础设施**:`test/ut/render/sw_dl_batch_test.cc` 8 项——0 容差三方
对比(DL 并行 vs DL 串行 vs 立即模式同场景)、海量小 rect/混合/重叠
半透明/SaveLayer/中途 clip(含 run-encoded clip 的 glyph staged
rows)/文字 run/cull_rect 重载/门卫(开关/单线程/聚合面积不足);
`BM_SWDisplayListSmallRects{Serial,Parallel}` +
`BM_SWDisplayListMixedFrame{Serial,Parallel}`。
验证:unit 1303+3skip;software golden-shape 115/115 × 双态
(`ParallelEnabled` 翻转重建各跑一遍)+ golden-text 双态;TSAN
(SWDisplayListBatch+SWBandParallel+SWCanvas)零报告;format/cpplint 过。

### M4 阶段结论(2026-11-30,跨切片汇总)

**已落地**(commits caef5491 → 5d820d23,均 push dev):

1. **`SWContext` 进程级配置载体**:accel/parallel 开关、线程数、
   `MinParallelDrawArea` 全部运行期原子 setter,唯一入口 `Get()`;
2. **单 draw blend-band 并行**(路径 B):扫描串行、spans 像素均衡切分
   后 fork-join blend;大 draw 2.8-8.8×,曲线(Tiger 类)同等受益,
   线程曲线近线性至 ~8 线程后撞内存带宽墙;
3. **DisplayList 重入批并行**(路径 A 执行器):capture-task + 行带
   重放,顺序由构造保证,glyph mask 进批,聚合准入复用同一配置。

**三路径最终处置**:
- 路径 A(DisplayList 回放级)——以 capture-task + 行带重放落地,非
  录制侧改造;既有 `dl->Draw` 调用方(含 C ABI)经 scope 通知透明受益;
- 路径 B(单 draw)——blend-band 落地,且成为超大 draw 的自动通道
  (捕获免除后大 draw 仍走自己的 fork-join);
- 路径 C(进程级并发)——维持原决策:SSR 吞吐主答案,零新增机制。

**架构级结论**(跨切片成立,后续切片引用):
- **扫描不并行、blend 才是可并行阶段**:scan ~1ns/px,blend 是内存
  带宽墙主体(~82ns/px 量级);扫描-band 并行的 quad 段协议三方案
  否决记录维持有效——WalkEdges 的 next_y 链/段改写/收集窗口是耦合
  系统,任何「脱钩」都撕开缝;要并行扫描需重构级设计(chop 放边
  构建期,如 Skia blitter banding),登记为长期课题;
- **行带重放 = GPU tile 模型的 CPU 等价**:worker 认领行带、按 op 序
  重放带内任务,重叠 draw 同带同 worker 按序混合→顺序构造保证,
  无 overlap 检查/回放内 flush 边界;与桌面 GPU 的「空间任意并行、
  写碰撞点(ROP)保序」和移动 TBDR 的「binning + tile 内有序重放」
  同构;
- **并行收益 = 帧内 blend 份额 × 并行效率**:每 op 固定成本(逐 op
  回放派发、path 构建、atlas 查找、scan)是海量微小 draw 的串行地板;
  合成微基准(小 rect/16px 文字)实测 ~1.0-1.1×,真实 UI 帧(24px+
  文字、图标、卡片)blend 份额更高,收益待真实内容实测;
- **位一致验证纪律 + 其盲区**:三方对比(立即/串行/并行)0 容差 +
  golden 双态是基本盘;但单测场景的状态跨 op 不变,**跨 op 状态依赖
  的 bug(CurrentTransform 折叠进 descriptor 的矩阵)只能靠 golden
  的多变内容抓出**——新增并行机制必须同时过 golden 双态;
- **共享静态的原子引用计数在多线程热路径上是争用源**(sRGB 单例的
  shared_ptr 拷贝,实测 16 线程比串行慢 8×)——热路径逐切片调用
  color-space 机制的东西必须在调度侧解析一次。

**剩余候选(优先级序,2026-11-30 二次调整)**:
1. **mipmap**(设计与职责划分已定案并记录于顶部 M4 行:生成开关=
   `TextureDescriptor.mipmapped` 资源属性、filter=绘制 SamplingOptions、
   内部 pixmap 上传不接;GPU 生成链与防呆守卫已写好,剩用户 Image
   opt-in 参数 + TextureKey 维度 + CPU 链路,两侧可独立落地);
2. **AVX-512 评估**;(sweep/conical 渐变 LUT 补齐已落地,见下方
   「Sweep/conical 渐变 LUT 补齐」节);
2. **AVX-512 评估 + AVX2 独立 TU**(M1b 宽度泛化已留好缝,x86 主
   平台的直接收益);
3. **扫描级并行**(长期,需边构建期 chop 的重构,海量微小 draw 的
   串行地板在那里);
4. M3 推迟项(交叉容差 CI、Linux SwiftShader job)与 C API CPU
   surface 分支维持登记不变。
5. **(2026-12-03 增补,x86 实测)**`SWContext::ThreadCount()` 的 auto 值
   逐 draw 解析(每 draw ~270ns)与 DisplayList 批聚合准入补 accel
   下限——默认配置下小 draw 密集帧的两个主要损耗,见下方
   「x86/Windows 收益实测与两项配置缺陷」记录。


### Sweep/conical 渐变 LUT 补齐(2026-11-30,M1b 遗留闭环)

M1b 的梯度加速只覆盖 linear/radial(kernel `type` 两态),sweep/conical
留标量 legacy。本切片把两者接入同一 512 项 LUT + SIMD 体系:

- **`GradientParams.type` 扩到 6 态**:2=sweep、3=conical general
  (Skia 设计文档二次方程)、4=conical 同心不等半径退化、5=conical
  同心等半径退化;`GradientRunKernelT<bool kRadial,...>` 改
  `<int kGradType, kBlendSrcOver>`(6×2=12 实例化),t 计算段
  `if constexpr` 分派(独立块,不用 `else if constexpr`——cpplint
  readability/braces 解析不了后者);
- **sweep 用 vendored Highway contrib `hn::Atan2`**(`math-inl.h`,
  accel TU 的 PUBLIC include,无需自写多项式):高精度、完整处理
  ±0/象限符号(atan2(±0,-0)=±π 契约自带),表达式序严格左结合镜像
  标量 `SweepGradientColorBrush`;向量 Atan2 与 std::atan2 差数个 ulp
  → 偶发 LUT index ±1 → 落在既有 ±4/通道契约内(kernel 级测试的
  exact 率门槛对 sweep 放宽到 >40%,linear/radial 保持 >80%);
- **conical 三型全程 SIMD 化无超越函数**:判别式 `Sqrt`、双根
  min/max 与 `xt<0` 透明经 mask 选择,分类标志(r1 near-one /
  r1>1 / 两根、swap01、pick_min)全部在 BuildParams 预计算成 uniform
  分支;**case 矩阵不做预合成**——标量链是 device_to_local 后二次
  MapPoint,保 float 顺序(第二个矩阵进 params 的 n00..n12);
- **透明语义**:conical 判别式/xt<0 的 pre-LerpColor 透明与 kDecal
  mask 合一(kernel `zero_mask`),Validate 参考链以 NaN 标记透明
  lane、期望词为 0;
- **brush 侧逐行镜像 `OnPreBrush` 分类**(同 float 表达式序,含
  `1.0/delta_radius` 的 double 除法),负半径与完全退化维持标量回退;
  `fallback_` 增 Sweep/Conical 标量 brush 分支;
- **接线**:`SelectGradientKernel` 改真 type switch,staged fetch 复用
  同一选择器,`ValidateGradients` 增 6 fixture(3 general kind + 径向
  退化 + 条带退化 + sweep × 4 tile)——Validate 保险丝是全局的,新
  kernel 校验失败会整体静默回退,新测试以 `ASSERT_TRUE(FillGradient
  Spans)` 锁死保险丝覆盖。

**新增测试**:`GradientSweepMatchesScalarReference`(60 轮随机 sweep ×
4 tile)、`GradientConicalMatchesScalarReference`(80 轮:固定 fixture
× 4 tile 扫全部分类 + 随机含 swap 分支);staged 混合模式测试扩到
sweep/conical 轮次;场景注释与 `GradientCanvasAccelMatchesLegacy` 更新
(conical rect 进场景)。

**golden**:新增 `GradientGolden.SweepGradient`(全弧/部分弧 45-315/
mirror/repeat 四象限块,基线随本切片录制,进 software 白名单);8 个
既有 conical case 全部通过。

**实测(Release,arm64,全屏 400×300)**:sweep 加速 114μs vs 标量
300μs = **2.6×**;conical 107 vs 288 = **2.7×**。

**验证**:unit 1305+3skip;software golden-shape 116/116(accel 默认
开)+ golden-text 两态;TSAN(SWAccel 梯度组)零报告;format/cpplint
过。**预存性质澄清(stash 对照证实,非本切片引入)**:golden 基线在
bf882776(premul stop 域插值)时代以 accel-on 输出录制——渐变类
case 的基线里烤着 LUT 噪声,故 accel-off 全量 golden 有 1 个预存失配
(`LinearGradientWithColorStops`,AA 对角边 ±50 级结构差)——accel
开关的 golden 双态不可位稳定,两态验证以 kernel 级 accel-vs-标量
容差测试 + accel-on golden 为准。

### main 合入与缺口重评(2026-11-30,merge 1d72acb6 + 16ff92a0)

main 新进 8 个软绘提交(#610-#618),与分支并行演进后合入(merge 方式,
17 冲突)。**调和原则**:blend 子系统保持 WGSL 对齐标量链——accel
Validate 保险丝以 `PorterDuffBlend` 为已知答案,main 的 #610/#615
标量重写(高级混合 + SSE2/NEON `PorterDuffBlendRow` +
`color_priv_neon/sse2.hpp`)不采纳、登记为回退路径候选;image filter
取 main #614 统一 `DrawFiltered` 管线(矩阵/颜色/组合 filter,新
`OnFilter` 签名,`inputs_` 链保留 + `ComposeImageFilter` 超集);
brush + render target 保持成对的 brush 侧 coverage 折叠(含
MulDiv255Round 修复)与 `BlendGlyphMaskRect` accel 参考。

**功能缺口重评**(main 测试套即规格,禁用项即缺口清单):
1. **写入侧 coverage 语义(#611 port,最高优先)**:GPU 忠实语义是
   `lerp(dst, blend结果, coverage)` 在写入时插值;我们的管线 pre-blend
   折叠(对 SrcOver 代数等价且位精确,kClear/kPlus/ATop 等非可分离
   模式结构性偏差:目标被丢失/舍入差 2 级)。main 的 5 个规格测试
   禁用中,即本项的实现规格;涉及 brush 折叠外推、staged fetch 去
   coverage、写入插值、Validate 参考更新;
2. **BGRA/unpremul 目标布局写入**(同族):标量写入路径 premul-RGBA
   字序假设,布局感知写入缺失(3 个禁用测试);
3. **BlendColorFilter 的 premul 组合序**:探针证实 paint color filter
   kSrcIn 在 premul 链上 RGB 被清零(main 出 R=64)——待归因;
4. main 标量路径的 SSE2/NEON(#615)未采纳:回退路径(非 accel 配置:
   color filter/cubic/非 RGBA/保险丝熄灭)的加速候选,与 1 有耦合
   (其 coverage 语义是写入侧);
5. **mipmap**(职责划分已定案,不受本次合并影响)。

**基线重录**:6 个 blur/文本 golden(0.03-0.3% 差异,旧管线输出;
main 自带基线全过,合并后渲染正确);`blend_mode_advanced_grid_sw.png`
等 main CI 时代的 software 基线随合并进入并通过。

**验证**:unit 1359 过 + 3 skip + 7 禁用(缺口规格);software
golden-shape/text 全绿;TSAN accel 套件干净。

### 写入侧 coverage 语义 + 约定统一落地(2026-12-01)

缺口 #1/#2 闭环:全管线(标量 + accel)统一为 **write-side coverage**——
`ApplyCoverage(PorterDuffBlend(src, dst), dst, coverage)`,GPU 忠实语义,
main 的 7 个规格测试全数恢复通过(含 `ComposedImageFilters` 仍禁用,缺口
#3 独立)。SrcOver 不再保留折叠快路径:折叠与写入侧仅**代数**等价,整数
舍入下有 ±1 偏差,而规格测试(BGRA 半覆盖行)钉死的是写入侧位值——
加速内核补上 blend 后插值(`VariableSrcOverStore` 带 cover 参数 +
`SolidRunSrcOverCoverKernel`),全覆盖内部走原快路径零开销。

**舍入约定全面采纳 main 家族**(/255 rounding,MulDiv255Round/
PMColorScale/PMColorWeightedSum/ApplyCoverage):
- 标量:`BlendPixel` 写入侧插值;`BrushH` 纯 main 设计(opacity 颜色级
  折叠,coverage 原样到写入);`BlendGlyphMaskRect` 去掉 SrcOver 折叠
  特例,全模式写入侧(mask 字节 = coverage,不与 global_alpha 预乘);
- 内核:`VariableSrcOverStore` 从 (256−sa)>>8 截断族改为
  `src + RoundMul(dst, 255−sa)`;`VarTermScale` 256 基权重修正为 255
  基(修正后与标量 `PorterDuffBlend` 逐位一致,此前的 256 基配
  `RoundMul` 会把恒等权重算成 x+1);mask/solid/gradient/image 各
  折叠点统一 MulDiv255Round;图像内核 ga→cover 两次折叠改为
  「ga 颜色级 + cover 写入侧」与标量 BrushH 逐步一致;
- **kSrcATop/kDstATop/kXor 补齐 joint-round 内核**:main 的
  `PMColorWeightedSum` 对**两个乘积之和**单次舍入,两个独立
  `RoundMul` 项会差 1。u16 装不下和(≤130050),新增 u32 通道
  `JointDiv255`(p=256h+l ⟹ floor(p/255)=h+floor((h+l)/255),二层
  恒等式在 ≤65280 全域穷举验证)+ `WeightedSum32`,solid/variable
  两侧三模式内核补齐——accel 模式表恢复完整,门控只剩「非 SrcOver
  部分覆盖回退标量」一条;
- **`JointLerp`**:ApplyCoverage 的 joint round 在 u16 的精确分解——
  互补权重下 `lerp(a,b,w) = b ± MulDiv255Round(|a−b|, w)`,两次独立
  RoundMul 会差 1(保险丝实测抓获);solid cover 内核/SrcOver store/
  mask 内核共用;
- 删除死代码:`PMSrcOver`/`Alpha255To256`(旧 256 截断族)。

**保险丝修复(合并前就存在,本次暴露并修好)**:
1. **传播断裂**:gradients/images/masks/modes 四个子校验失配时只
   `return`,`ValidateOnce` 无条件 `g_available = true`——保险丝只覆盖
   solid 段。四段改 bool 返回,`ValidateOnce` 短路聚合,任一失配即全程
   回退标量;
2. **`ReferenceImageColor` nearest 分支 bug**:采样字节被 `/255.f`
   归一化后又截断回整数,任何 <255 字节都变 0(参考答案恒透明)。该段
   从未被执行过——保险丝先在别的段熄火,传播断裂又把失效吞掉;
3. **sweep/conical 校验夹具缺 stop table**:sweep 切片(e3cdf857)的
   夹具从未填 `color_count/seg/colors`,`build_lut(sw)` 恒 false →
   gentry 段整体从未校验过(同上被吞)。夹具补 4-stop 表,conical
   共享表循环移到 build 之前。

**顺带修复**:`PixmapBrush` accel 配置缺**目标面**布局检查——kRGBA
内存字直接写进 BGRA 面,通道对调(BGRABlends... 测试暴露);补
`bitmap` premul-RGBA 门(与 gradient brush 同款)。图像内核
`src_premul` 规则改为「仅 kUnpremul 折叠 premul」,与标量
`CalculateColor` 一致(kOpaque 标注的 CBDT emoji 位图按 premul 处理)。

**测试与基线**:sw_accel 镜像全部对齐写入侧链(含 staged/image 的
layout 一致性修正);`ft/text_emoji_alpha_color_filter_blending.png`
重录——HEAD 上即失配(125 px,旧 hw 时代基线与现行 freetype 栅格的
亚像素漂移,git stash 验证与本切片无关),本切片的写入侧切换再贡献
30 px(kDifference 行语义变化,预期内);`gradient/sweep_gradient.png`
补录缺失基线(sweep 切片只提交过 `_sw` 变体)。

**验证**:unit 1359/1359(7 个 main 规格测试恢复,1 个仍禁用=缺口 #3);
golden-shape 288 过 / golden-text 9 过;TSAN accel 全套干净(全套 7 个
ShaderWriter 失配为 `WGX_SPIRV_BACKEND=OFF` 的既有环境缺口,HEAD 同样
失配);cpplint + clang-format 通过;bench 无回归(solid SrcOver
~10.2 G/s≈12× scalar,gradient multiply 128µs vs legacy 326µs,
全覆盖内部零开销成立)。

**缺口清单更新**:#1(写入侧 coverage)、#2(BGRA/unpremul 写入)闭环;
#3(BlendColorFilter premul 组合序)独立遗留;#615 标量 SIMD 回退路径
候选不变;mipmap 定案不变。

### 渐变 paint-alpha 跨端缺口闭环(2026-12-01)

缺口 #3 复验:写入侧切片**顺带修好**——`ComposedImageFiltersKeepOrder
AndLocalBounds` 直接通过(kSrcIn 链的 alpha 语义正是写入侧插值保证
的),main 规格测试零禁用,缺口清单移除该项。

顺藤摸出的真缺口:**渐变绘制丢弃 paint alpha**。GPU 的
`gradient_info.global_alpha` uniform(`wgsl_gradient_fragment.cc` 四种
渐变末尾统一 `color * global_alpha`,来自 `paint.GetAlphaF()`)会乘
shader 色;SW 的 `GradientColorBrush` 基类硬编码 `global_alpha = 1.f`,
工厂不收 alpha——`SetAlphaF(0.5)` 的渐变完全不透明(image 路径与退化
fallback 都正确,唯独真渐变丢)。修复与 image 路径同构:

- `MakeGradientColorBrush` + 渐变刷构造链(含 accel 的标量 fallback
  twin)传入 `alpha_f`;标量侧走 `BrushH` 现成的颜色级折叠;
- `GradientParams.global_alpha`(默认 255,零初始化结构体渲染为不透明,
  `ImageParams` 同款加固);内核 LUT 插值取色后 `RoundMul` 折叠——
  **不进 LUT 缓存键**(缓存仍只键于 stop 表,动画 alpha 复用同一
  条目);
- Validate:sweep 夹具隔 tile 跑 128 半透,gentry 参考链在 coverage
  折叠前先乘 paint alpha。

**规格测试**:`GradientPaintAlphaScalesLikeGPU`(shape 与 text 各一,
accel≡scalar 逐像素 + 半透值断言)。**golden 零重录**:现存的
渐变+alpha 用例(gradient.cc 退化 fallback 路径、text.cc 小字区域)
要么不走真渐变路径要么差异在容差内,双套全绿。

**验证**:unit 1361/1361;golden-shape 288 / golden-text 9;TSAN
accel 套件干净;cpplint + clang-format 通过。

### x86/Windows 收益实测与两项配置缺陷(2026-12-03,HEAD aac57ef)

此前没有记录的五项落地(提交信息里的数字均为 Apple M3 Max):
`46647a2` 非 SrcOver 的写入侧部分覆盖(Solid/Gradient/Image/Mask)、1:1
整数平移 image blit、ColorFilter 进 Solid / 渐变 LUT / staged Image;
`76e9530` StackBlur 的 Highway 内核 + 行列带并行(顺带修标量
`BlurVertical` 两处潜在 bug);`39e067d` 光栅前端 / 行直连 blit / clip
SIMD,并给单 draw 并行准入加上 accel 下限;`18f4db9` kBGRA premul
目标面与纹理;`aac57ef` ColorFilter / Shader 填充的 glyph mask 文字。
本节是它们在部署级 x86 上的首次实测:**Windows/MSVC Release,Core Ultra
7 255H(6P+8E+2LPE,16C/16T),dispatch SSE4**(MSVC 禁用 AVX2 目标)。

**测量方法**:
- 同一 HEAD 重建两个 Release 树(`SKITY_SW_ACCEL` ON / OFF),0 error;
  另留五项落地前的 accel / legacy 构建(12-02 / 12-01 产物)作
  「之前」臂,共四臂;
- 仓库外的 DLL 级 harness(只用公开 API,一份对象链四个
  `skity.dll`),场景逐一对应 `sw_benchmarks.cc` 的新增 bench
  (AA 星形 × 非 SrcOver 为 harness 补充场景,in-tree 只有 kernel 级
  对照);轮转 3 轮,取各进程中位数的中位数,轮间极差多数 <20%,
  小矩形行 30-35%;
- Windows 的 `Typeface::GetDefaultTypeface()` 恒为 null:in-tree 文字
  bench 与 4 个 SWAccel 文字测试在本机全部 skip,harness 的文字场景
  改为从磁盘加载 Segoe UI;
- 线程数分两种口径:真实默认(auto)与显式 `SetThreadCount(16)`,
  原因见下方缺陷 1。像素类、文字类两口径一致,只有小 draw 密集的
  行不同——下文未注明的串行数字均为显式 16 线程口径。

**新增用例收益**(串行,μs;「accel 自身」= 五项前 → 后;「回退路径」=
五项前该 draw 在 accel 构建里走标量回退,旧 accel ≈ legacy):

| 用例 | legacy | accel | 倍数 | accel 自身 |
|---|---|---|---|---|
| 1:1 image blit 1000×800 | 29255 | 471 | 62× | 3153 → 6.7× |
| 1:1 BGRA blit(面与纹理均 kBGRA) | 29263 | 440 | 67× | 28791 → 65× |
| image × kMultiply 512²(linear) | 33101 | 1611 | 20.5× | 回退路径 → 21× |
| image + BlendColorFilter 512² | 10632 | 592 | 18.0× | 回退路径 → 18× |
| blur mask filter(kNormal,20,1000×800) | 70018 | 4072 | 17.2× | 17333 → 4.3× |
| 渐变 + ColorFilter 400×300 | 3452 | 628 | 5.5× | 回退路径 → 5.5× |
| 示例场景 kBGRA | 4879 | 1356 | 3.6× | 4942 → 3.65× |
| 10k 小矩形 kBGRA | 4267 | 1140 | 3.7× | 15599 → 13.7× |
| 圆形 clip 下 AA 星形 512² | 330 | 86 | 3.8× | 111 → 1.29× |
| AA 星形 × kMultiply / kColorDodge | 1357 / 1599 | 436 / 487 | 3.1× / 3.3× | 721 → 1.65× / 962 → 1.97× |
| 圆角 clip 文字(28px 两行) | 129 | 69 | 1.9× | 82 → 1.19× |
| 渐变文字(1 行 / 20 行) | 174 / 3679 | 39 / 783 | 4.4× / 4.7× | 239 / 4811 → 6.1× |
| 图片 shader 文字(1 行 / 20 行) | 451 / 9178 | 101 / 1962 | 4.5× / 4.7× | 331 / 6628 → 3.3× |
| ColorFilter 文字(1 行 / 20 行) | 126 / 2588 | 18 / 360 | 6.9× / 7.2× | 169 / 3446 → 9.6× |

**与 M3 Max 对照**:像素类在本机比值大得多——1:1 blit 13.1× → 62×、
image kMultiply 7.7× → 20.5×、image + BlendColorFilter 5.5× → 18×、
blur 13.5× → 17.2×、渐变 + ColorFilter 3.4× → 5.5×,与 M1 的结论一致
(x86 legacy 标量链相对 SSE4 内核比 arm 标量慢得多);文字类反而小
——渐变 8.7× → 4.4-4.7×、ColorFilter 12.8× → 6.9-7.2×,但两机字体
不同(Segoe UI vs 系统默认),不可直接比。

**既有用例在五项前后的变化**(串行,μs):

| 用例 | 旧 accel | 新 legacy | 新 accel | 新 accel / 新 legacy | 新 / 旧 accel |
|---|---|---|---|---|---|
| 10k 小矩形(100×100 个 6×5 AA 矩形) | 14853 | 4262 | 1232 | 3.5× | 12.1× |
| DisplayList 回放 10k 小矩形 | 14511 | 4159 | 1239 | 3.4× | 11.7× |
| DisplayList 混合帧 | 7062 | 8566 | 1331 | 6.4× | 5.3× |
| 示例整场景(premul) | 1859 | 5316 | 1524 | 3.5× | 1.22× |
| Band 三角 / 圆 1920² | 948 / 1537 | 10088 / 19368 | 813 / 1335 | 12.4× / 14.5× | 1.17× / 1.15× |
| PathEffect / DashStroke 分段 | 351 / 286 | 293 / 366 | 242 / 192 | 1.2× / 1.9× | 1.45× / 1.49× |

legacy 构建自身在 10k 小矩形上也从 13935 降到 4262(3.3×,不受 accel
开关控制的前端改动);逐次绘制开销 accel 123、legacy 426 ns/draw。

**kernel 级**(in-tree `skity_micro_bench`,accel 构建内关内核作对照):
- `BM_SWSolidBlend_*`(固定 span 表带 cover=128 尾巴,直灌
  `FillSolidSpans` vs 同 span 标量循环):SrcIn 12.8×、Modulate 12.9×、
  Overlay 1.65×、ColorDodge 1.73×(SrcOver 9.6× / SrcOverOpaque 9.9×
  作参照)。四个非 SrcOver 臂自 cbe1b7b 起因「部分覆盖即整 draw
  回退」恒为 0μs,`46647a2` 去掉该拒绝后才首次有效;
- `BM_SWStackBlur`(512²,r=20):串行 SIMD 646μs vs 关内核 3244μs
  = 5.0×,并行 SIMD 192μs = 16.9×(M3 为 3.49× / 8.59×)。

**两项配置缺陷(待修,均体现在默认配置下;上面的表格按显式线程数
口径测,已不含缺陷 1 的开销)**:

1. **auto 线程数下每个 draw 多花 ~270ns**。`SWContext::ThreadCount()`
   (`src/render/sw/sw_context.cc:33`)在存储值为 0(默认「auto」)时
   每次都调 `std::thread::hardware_concurrency()`,而
   `SWCanvas::BlendSpans()`(`src/render/sw/sw_canvas.cc:639`)每个
   draw 无条件调它(早于 `worth_parallel` 判断,串行时也调)。本机
   实测:10k 小矩形 3946 → 1251μs(显式 `SetThreadCount(16)`,
   3.2×)、DisplayList 回放 10k 小矩形 4008 → 1301μs、混合帧
   2600 → 1362μs(1.9×);draw 数少的场景不变。它给任何帧加了
   「~270ns × draw 数」的地板,盖住了 `39e067d` 大部分逐 draw 收益
   (真实默认下 10k 小矩形对 legacy 只有 1.5×,去掉后 3.5×)。自
   `a120cc0` 引入 SWContext 起即存在。**基准陷阱**:in-tree bench 里
   `ParallelToggle` 析构时把解析后的线程数存回,其后的 bench 全部
   摆脱该开销——`BM_SWDisplayList*` 比等价的全新进程场景快 1.8-3×,
   只有排在首个 `ParallelToggle` 之前的 `BM_SWDrawManySmallRects`
   如实反映默认配置。修法:auto 值只解析一次(首次读取写回原子量
   或函数级 static),或串行时不调 `ThreadCount()`;A/B 须同时报告
   auto 与显式线程数两种口径。
2. **DisplayList 批的聚合准入缺 accel 下限**。`39e067d` 给单 draw
   准入加了 accel 下限(`sw_canvas.cc:651`,shader 65536px、solid
   393216px),小 draw 不再派发;但 `FlushPendingTasks()`
   (`sw_canvas.cc:1117-1119`)仍只按 `MinParallelDrawArea`(默认
   4096)聚合准入。accel 开启时小 draw 密集的 DL 帧在默认配置
   (并行开,16 线程)下**比串行慢 2.8-4.4×**:回放 10k 小矩形
   5403μs vs 串行 1239μs,混合帧 3687 vs 1331μs;对 legacy 的默认
   配置(6057 / 3694μs)只剩 1.12× / 1.00×,而串行对串行是
   3.4× / 6.4×。并行仍划算的:图片 / 渐变 3.2-7.6×、≥1024² 的大
   形状 1.2-3.3×、StackBlur 2.6×;示例整场景默认配置比串行慢约
   13%(1724 vs 1524μs)。M4 结论里「海量微小 draw 的串行地板」在
   x86 上表现为负收益,批准入应与单 draw 同样带 accel 下限。

**像素核对**(harness 启动时每个场景画一帧取 fnv1a64,四臂对比):
- image × kMultiply、image + BlendColorFilter、blur mask filter、
  非 SrcOver AA 星形、clip 下形状 / 文字、BGRA 实心填充与 1:1 /
  linear blit,新 accel 与 legacy **逐位一致**;BGRA 面与 RGBA 面
  的输出 R/B 互换后 0 像素差;
- 渐变 + ColorFilter 每通道差 1(8.3% 像素),与所有渐变共有的 LUT
  舍入同量级(纯 linear 渐变分段 1.4% 像素差 1);
- Shader / ColorFilter 文字:accel 走 hinted 的 glyph atlas mask,
  关内核时走未 hint 轮廓的 path 管线,AA 边缘合法偏移(即
  `CompareTextArmsClose` 的设计前提)。用 harness 复刻三个 skip 掉
  的文字测试场景(`SWAccel.{GradientText,ImageText,ColorFilterText}
  CanvasAccelMatchesLegacy`,Segoe UI)并按同一判据比对 accel 开 / 关
  的 dump:差异像素(2509 / 1145 / 1479)在 3×3 邻域内全部精确匹配,
  残差 0——这三个测试若能在本机运行会通过。

**单测**(MSVC Release,`test-runner --run-only`):SWAccel 28 过 /
4 skip(即上面的文字测试);全量 1274 项 1223 过 / 25 失败 / 26 skip,
25 个失败均为本机环境项(默认 typeface 为 null / 字体文件缺失、
Arena death test),数量与此前在本机的记录相同。软件 golden 未在
本机运行(Windows 树不含 golden 目标),以上面的逐位核对代偿。

### mipmap 端到端闭环(2026-12-04,GPU 收尾 + CPU 侧)

剩余候选 #1 落地,按既定职责划分(生成开关=资源属性 opt-in,filter
请求=绘制 `SamplingOptions.mipmap`,内部 pixmap 上传不接):

- **公开 API**:新增 `Image::MakeMipmappedImage(pixmap, context)`
  工厂 + `Image::IsMipmapped()` 虚查询(仅 PixmapImage 覆写;纹理后端
  通过自身 descriptor 表达,保持 false)。GPU 臂走
  `CreateTextureWithDesc(mipmapped=true)`——`UploadTextureImage` 的
  level count 分配 + GenerateMipmaps blit pass 零改动即通。
- **GPU 收尾**:`TextureKey` 加 mipmapped 维度(同 pixmap flag/非 flag
  两条防撞,顺手删除声明未定义的死 operator==);
  `FindOrCreateTexture` 增 flag 参数,miss 路径按 flag 走 descriptor
  构造;`wgx_utils` PixmapImage 分支传 `IsMipmapped()`。采样侧零改动
  (`mip_level_count==1 → kNone` 守卫天然放行)。Web 端 GenerateMipmaps
  仍是 no-op stub,mip 天然不生效(登记现状)。
- **CPU 侧**(`src/render/sw/sw_mipmap_chain.*` 新文件):2×2 box 下
  采样链(premul 域逐通道 `(sum+2)>>2`,奇数行列 drop,与
  GL glGenerateMipmap / Metal 同族,Vulkan 逐级 LINEAR blit 差异在
  ±1~2 交叉容差内;字序无关——逐通道对称);缓存=进程级 mutex +
  bytes 预算(128MB)LRU,键 `Pixmap::GetID()`(代数 ID,变更即失效),
  entry 持 base `shared_ptr` 防悬垂,超预算链构建但不缓存;锁外构建
  + double-check。
- **LOD**:per-draw 常量(points_to_unit 仿射列向量 →
  `log2(max(hypot(m00*w, m10*h), hypot(m01*w, m11*h)))`);
  kNearest=round 选级(**accel 零内核改动**——入口换 level 的
  texels/dims,uv 与 level 无关已内核级验证);kLinear=floor+fraction
  两级,标量双采样 + premul 域 `PMColorWeightedSum` lerp(参考链),
  accel 拒绝(SIMD 三线性 fetch 内核登记为后续);放大(LOD≤0)、
  unpremul/非 4B 纹理、未 flag 图像一律 base level 逐位不变。
- **接入**:`BrushDescriptor.mipmapped`(MakeBrushDescriptor 从
  image 读);`CreateBrushFromDescriptor` 解析一次(`ResolveSWImageMipmap`);
  `PixmapBrush` ctor 加可选 trilinear 参数;glyph image mask 计划仅
  接 nearest 选级(trilinear 拒绝→path 管线),plan 持 level pixmap
  防逐出。

**测试**:`sw_mipmap_test.cc` 8 项(box 精确值含奇数边、缓存复用/
NotifyPixelsChanged 重建/门控、LOD 选级矩阵族、flag 传播、端到端
nearest 生效+未 flag/放大逐位不变、trilinear vs 手工双采样参考逐位)
+ `SWAccel.MipmapNearestCanvasAccelMatchesLegacy`(4x/8x 缩小 accel
开/关逐位);golden `ImageGolden.MipmapMinifyCheckerboard`(128px
2px 格棋盘 4x 缩小三面板:base 摩尔纹 / nearest / kLinear 非整比例),
metal 与 `_sw` 双基线已录,进 software allowlist。

**验证**:unit 1390 总数(+9)唯 2 失败=既有 arena death test;
golden-shape 289 过(+1)0 败 / golden-text 9 过 0 败(零重录);
software 后端全量 120 过 3 败(stash 对照确认 3 败为 HEAD 既有:
gradient_fallback_path_rrect / draw_stroke_rect_with_blending /
tiger,与本改动无关);cpplint + clang-format 通过。

**遗留登记**:kLinear 的 SIMD 三线性 fetch 内核(staged 两级 +
行 lerp);Web 端 GenerateMipmaps stub;C API 未暴露
MakeMipmappedImage(需要时补)。

### mipmap 生成(box 下采样)SIMD 化(2026-12-07)

mipmap 端到端闭环留下的生成侧热点:`BuildNextLevel`(sw_mipmap_chain.cc)
逐像素标量 2×2 box(premul 域逐通道 `(sum+2)>>2`,奇边 clamp),链在
首次缩小绘制时整链构建——大图首次绘制毫秒级一次性成本。本次接入
加速器(新入口 `MipmapBoxLevel`):

- **u16 提升域内核**(`MipBoxLevelKernel`):每字节独占一个 u16 lane
  (PromoteTo),`ShiftLeftLanes<4>` 把 x0 tap 对齐到 x1 tap(lane
  4k+c 收 byte 4k+c 加 byte 4k+c-4)——8-lane 组的高半段即该 dst
  像素四通道的 x 和;行对相加得 4-tap 和(上限 4·255+2 远在 u16
  内),+2 >>2 后一次 `TableLookupLanes` 压缩幸存组(索引数组必须
  与 lane 同宽:u16 → int16_t,本仓库 Highway 版本的硬约束),
  `Combine`+`DemoteTo` 打包回字节。全 target 原生指令,无查表。
  退化链尾(`src_w==1`,x tap 重复)与向量尾走标量镜像;`src_h==1`
  由调用方传 `row_b=row_a` 天然正确(倍加=clamp 语义)。
- **位精确**(纯整数,同 morphology 的序无关论证):`SWMipmap.Box
  GeneratorValues`/`TrilinearMatchesManualTwoLevelBlend`/golden
  `MipmapMinifyCheckerboard` 全部逐字节 pin,零重录零改动。
- **验证器** `ValidateMipBox` 入 fuse:偶/奇边、1宽/1高链尾、带 pad
  的行距、3 级链(内核吃自己的输出)。坑:pad 字节两侧都不写,
  expect/actual 必须**同填充**(0xcc)否则 memcmp 误报——morphology
  验证器无 pad stride 故无此问题。
- **接线**:`BuildNextLevel` 顶部 `AccelEnabled()` gate,返回 false
  回落原标量(位精确,A/B 无感)。

**实测**(arm64 NEON,`BM_SWMipmapChainBuild*`,整链构建含缓存簿记):
512² **71.7μs vs 198μs(2.76×)**,1024² **277μs vs 793μs(2.86×)**;
首次缩小绘制的卡顿等比缩小。kLinear 的 SIMD 三线性 fetch 内核仍为
登记后续(采样侧,与生成侧独立)。

### mipmap 三线性 fetch 内核 + ARM uv 漂移修复(2026-12-07)

mipmap 链路最后一块:kLinear 三线性采样此前整体拒绝加速
(PixmapBrush 的 `sampler_mip2_ == nullptr` gate),走标量双采样 +
`PMColorWeightedSum` 参考链。本次并入 fetch 内核,登记的"SIMD 三线性
fetch 内核"follow-up 收口:

- **ImageParams 增 5 字段**(texels_mip2/row_bytes/dims/mip_weight);
  `ImageRunKernelT` 的 fetch 包成按 level 的循环——uv/tile 重映射在外层
  共享,两级跑同一份位精确采样代码,随后**逐级量化、字级整数混合**
  (`WeightedSum32`/`JointDiv255` 既有 helpers,联合舍入精确镜像;
  禁止拆成两个 RoundMul——文件注释早有警告会差 1)。混合后的 words
  进既有 RB-swap/decal/folds/blend,零改动。staged(其余 blend 模式)
  与 fused(kSrc/kSrcOver)共用同一 fetch 自动获得;CanBlit1To1 防御性
  拒绝 mip2。
- **标量参考孪生**抽出按级参数化的 `ReferenceImageLevelColor`,外层
  直接调 color_priv 的 `PMColorWeightedSum`(逐通道对称,纹理序字上
  算术等价)——glyph mask 回退 oracle 同步一致;`MakeGlyphShaderPlan`
  删除三线性拒绝,plan 增 `pixmap_mip2` pin 防缓存逐出悬垂。
- **验证器**:ValidateImages 增三线性探针(4×3 第二级 × 权重
  {1,73,254} × 双滤波 × tile 对 × 双字序,容差 0);ValidateShaderMasks
  图像腿加 glyph-plan 形态例。
- **顺带修掉一个既有 ARM bug**:新探针撞上一个边界像素(4×3 纹理四
  tap 全坍缩到同一 texel,权和跨截断边界),暴露内核非 x86 分支的
  `MulAdd`(第一乘积融合)与 `-ffp-contract=off` 的标量采样器
  (sw_span_brush.cc)漂 2 ulp → 罕见边界像素 ±1 字节。历史:11-24
  写内核时采样器确实被收缩(验证无误);11-27 glyph 工作给
  sw_span_brush.cc 加 contract-off 静默不收缩化 ARM 采样器;12-02 的
  bacdddad 只修了 x86 半边("NEON keeps MulAdd"判断过时)。修复=全
  平台统一不融合;同时给 sw_accel_test/sw_mipmap_test 两个测试 TU
  补 contract-off 旗标(测试参考链自算 uv 表达式,AppleClang 默认
  收缩,与被测链漂移——ImageSpansMatchLegacySamplerChain pixel 171
  即此)。

**实测**(arm64 NEON,512² 内容图→70×70,kLinear filter+mip,
`BM_SWImageTrilinearDraw*`):**55.4μs vs 77.9μs cpu(1.41×)**——
双倍 tap 的三线性从此不再整体回退标量。位精确:
`MipmapTrilinearCanvasAccelMatchesLegacy`(25/64 非整数 minify,
fraction 活跃)逐位;golden `MipmapMinifyCheckerboard` 右面板
(kLinear)从标量切到内核,零重录。

### morphology SIMD 加速闭环(2026-12-04,Erode/Dilate)

DropShadow tint 收尾后 effect 层最后一个全标量热路径(c79084aa
登记的遗留项):`MorphologyImageFilter::OnFilter` 的两个 `morph<>`
方向 pass 原为 O(w·h·(2r+1)) 逐像素暴力滑窗。本次以两个 Highway
内核替换,**输出与标量逐位一致**(min/max 幂等+交换+结合,与窗口
求值分解无关;clamp-to-edge/窗口收缩/identity 填充三者对 min/max
等价):

- **字节域内核**:逐通道 byte min/max 与通道序/字序无关 →
  X pass 把行视为 `4w` 字节序列,窗口=4 对齐字节段
  `[4i, 4i+8r+4)`,按 4 字节步进取 tap(逐字节窗口≡逐通道窗口);
  Y pass 逐字节列独立,跨 x 向量化(每 lane 一列),块扫描沿行循环
  方向、零 lane shuffle。
- **X 大窗口用 dyadic tap 分解而非 van Herk**:字节交错行上
  van Herk 的块扫描是"连续字节"语义,而通道感知窗口是 stride-4
  tap 序列——寄存器内扫描需按 4 字节粒度位移+identity blend+按
  residue 的跨向量 carry,机构复杂易错(实现中已验证此路翻车);
  dyadic 则纯 shifted-load:level t[s]=起点 s 的 2^t 连续像素(同
  通道)之 op,每级一遍 doubling(`op(prev[s], prev[s+4·2^{t-1}])`),
  输出按 2r+1 的二进制分解拼 popcount(2r+1) 个 power-of-two run,
  每像素 O(log r),任意半径精确。小窗口(taps·4 ≤ 2·vl)走
  identity-pad staging 暴力路径(零边界分支,小半径比分解更快)。
- **入口**:`MorphHorizontalRows/MorphVerticalRows`(镜像 StackBlur
  的行/字节列范围参数,分带并行留口本轮单线程);radius 入口内
  clamp 到 extent-1 镜像标量,radius≤0/退化 extent/超大半径
  (>2^20)或 scratch 越界一律 return false 回标量。
- **接入**:`MorphologyImageFilter::OnFilter` 三分支统一走
  `RunMorphPass` helper——`#if SKITY_CPU && SKITY_SW_ACCEL` 下
  gate(RGBA/BGRA + AccelEnabled)调 accel,失败回原
  `call_proc_X/Y` 标量链(保留为逐位参考);GPU 端不实现形态学
  (hw_filters 透传),本轮不涉及。
- **fuse**:`ValidateMorphology` 入 ValidateOnce 链——双方向×双
  类型×半径 {1,2,3,5,8,17,40,≥extent}×尺寸 {2..73}(跨向量与
  尾)对暴力标量参考,任一 mismatch 全局关 accel。

**实测**(arm64 NEON,256×256 画布 200×200 矩形过完整 OnFilter 链,
`BM_SWMorph*` vs `*_Legacy`):Dilate r=3(暴力路径)729→101μs
(**7.2×**);Dilate r=15(dyadic)2183→138μs(**15.8×**);Erode
r=15 2543→140μs(**18.2×**)。

**测试**:`SWAccel.MorphRowsMatchScalarChain`(双方向×双类型×
半径/尺寸 sweep 含 clamp、行/列范围参数只写指定带、退化请求
return false)+ `SWAccel.MorphologyCanvasAccelMatchesLegacy`
(端到端 accel 开/关逐位,含 0.5 小数半径截断路径);golden 零新增
(逐位等价改动,GPU 端本就透传)。

**遗留登记**:SWThreadPool 分带并行(入口范围参数已就位,照抄
SWStackBlur::Blur 的行带/列带模式即可);morphology 无 golden
基线(如需锁定跨端行为可后补 software-only 用例)。

### ColorFilter(Matrix/Gamma/Compose)行内核闭环(2026-12-07)

kCallback 路径原为加速 fetch/blend 中间夹的逐像素标量
`FilterColor` 回调(sw_span_brush.cc 两个 RGBA/BGRA trampoline)。
本次换成**阶段遍历器 + 两个位精确 SIMD 行内核**:

- **MatrixColorFilterRowKernel**:u32-lane/像素;标量 OnFilterColor 是
  纯整数(int16 系数 `(int16)(f*255)`、int32 累加、截断 `/255`+偏移
  +clamp)——unpremul 走 `GetUnPreMultiplyScaleTable()`(新导出
  g_table_),值索引 gather 在本仓库各 target 均无向量指令,经栈往返
  批量取(4 向量共享一次,摊平 store-forward 延迟);**截断 /255 用
  两段式 i32 魔数**:`x/255 = 257·hi + (hi+lo)/255`(65536=255·257+1),
  `(t·32897)>>23` 在 t≤66044(全部可达域)精确、首失败点 66299,
  乘积 2.17e9 恰装 u32——fuse 对整个 t 域穷举证明;纯 32-bit 无加宽。
- **GammaColorFilterRowKernel**:共享 256 项 u8 表(`GetTable()` 新
  访问器,指针同一性保证与标量同字节)+ alpha 直通 + RoundMul 重
  premul。
- **遍历器在 CPU 侧**(sw_span_brush.cc,SKITY_CPU 可见访问器):
  Blend 阶段→既有 `ApplyColorFilterRow`(新导出)、Matrix/Gamma→
  新入口 `ApplyMatrixColorFilterRow`/`ApplyGammaColorFilterRow`、
  Compose→`GetFilters()` inner→outer 递归、未知→标量 FilterColor。
  skity_sw_accel 不定义 SKITY_CPU(ColorFilter 类布局守卫),故
  sw_accel 侧验证器用纯数学本地镜像(int16 矩阵+任意测试 LUT,
  与内核共享同一表指针)做 A/B。
- gradient 的 512 项 LUT 烘焙同走遍历器(每 draw 一次,顺带受益)。

**实测**(arm64 NEON,256×256 目标 200×200 图像绘制 + matrix 滤镜,
`BM_SWImageColorFilter*`):HEAD 的标量回调路径 **617μs**;内核后
**301μs(2.05×)**;全标量 legacy 279μs——内核路径距整条标量回退
仅差 8%(NEON 仅 4 lane u32,ILP 受限),AVX2/512 宽度 2-4×后为明确
净赢(部署主战场 x86)。逐位一致:38/38 SWAccel(含既有
`ColorFilterCanvasAccelMatchesLegacy` 图像行容差 0 自动覆盖)+
新 `ColorFilterMatrixGammaRowsMatchScalar`。

**顺带发现(登记)**:带 filter 的 staged 路径本身有可观开销——
标量回调版 617μs 比全标量 brush 281μs 还慢 2.2×(kBlend 走内核时
仅 106μs@512²,说明是 filter-in-loop 的 staged 引擎 detour +
回调间接成本);kernel 化已吸收大半,残余 staged 开销的进一步
归因(fused 内核旁路/prepare 行成本)登记为后续。

**遗留登记**:staged filter 路径残余开销归因;内核软流水(4 独立
向量交错隐藏 NEON 延迟链);gamma 的 LUT gather 在 128-bit 上与
标量近持平,仅宽 target 受益。

### 色彩空间转换 SIMD 化闭环(2026-12-07,图像 fetch 链)

原 `BuildImageDrawParams` 的 `ok` 门对任何非 noop 的纹理→目标
色彩空间转换直接放弃加速,整条图像绘制回退标量
(bitmap_sampler.cc 逐像素 float 转换)。本次把
`ColorTransformSteps`(decode 曲线→3×3 gamut→encode 曲线)
折叠成 POD `ColorTransformParams` 随 ImageParams 进内核:

- **单次量化语义是设计锚点**:标量链在 float 域完成采样+转换后
  才量化一次;若对已量化的 staged 字节二次转换/量化会引入复合
  舍入误差。故 fetch 内核改为——bilinear 的 4-tap float 混合保持
  标量(位精确既有实现),混合结果写入**通道平面 float 暂存**
  `chan[4][N]`,再由 `ColorTransformBlock` 向量批处理
  (premul 纹理 w>0 掩码分派除 alpha、decode/gamut/encode、
  clamp [0,1]、×w 重 premul、截断量化、按字序打包)。
  noop 转换走原内联量化路径,**逐位不变**(ValidateImages 原样
  重验)。nearest 分支同构(字节→float 平面→block)。
- **±1 容差决策**:唯一障碍是曲线段的 powf;向量用 hwy contrib
  `hn::Pow`(与 libm 末位不同),翻转概率 ~10⁻⁵/通道/像素,上限
  ±1 字节。验证器 `ValidateColorTransform`(srgb→p3/
  srgb→linear/linear→srgb/srgb→adobe × premul/unpremul ×
  bgra/rgba,LCG 随机输入)契约:RGB ±1、alpha 逐位。
  `PremulOutOfGamutClampsLikeCPU`(color_space.cc 唯一逐字节
  探针)EXPECT_EQ→±1;golden 框架默认容差(≤2/通道)覆盖其余。
- **CanBlit1To1 对非 noop 转换拒绝**(1:1 拷贝链无转换挂点)。
- 标量参考孪生 `ReferenceImageColor`(glyph mask 回退与
  ValidateImages 的 oracle)同步补上转换分支:noop 时字节语义
  原样,非 noop 时归一化 float 走与 legacy 采样器同式的
  std::pow 镜像,unpremul 纹理转换后仍走既有 premul fold。

**实测**(arm64 NEON,256×256 目标 200×200 P3 图→sRGB 目标,
linear 采样,`BM_SWImageColorSpaceTransform*`):加速后
**425μs** vs legacy 标量 **530μs(1.25×)**。Apple 芯片标量
powf 极快,收益受限;x86 的 libm powf 走完整 errno 路径,
`hn::Pow` 优势大得多(预期 AVX2 上显著拉开)。

**验证**:39/39 SWAccel;全量 unit 1389 通过(仅既有 4 条
Arena death-test 基线);golden-shape/golden-text 零重录全过
(p3_linear_decode_sw/p3_target_decode_sw 两 _sw 基线在默认
容差内,即新内核输出与原标量录制逐差 ≤2/通道)。

## 7. 性能预期(机制推算,待 M1 实测校准)

> **校准状态(2026-11)**:以下为开工前的机制推算,现在有实测锚点了。
> **合成端 8-16×:已实测兑现**——纯混合微基准(BM_SWSolidBlend*,固定 span 表
> 直灌 FillSolidSpans vs 同 span 逐像素 PorterDuffBlend,arm64 Release 三轮
> 一致):SrcOver 14.4×、SrcOverOpaque 14.3×、SrcIn 13.3×、Modulate 13.6×,
> 吞吐 ~16.6 Gpx/s vs ~1.16 Gpx/s;
> **"整体场景 3-10×:不成立**——solid 内核接通后端到端仅 -12%(第 6 节分场景
> 表,arm64)。差距来源不是内核不够快,而是推算只按"逐像素标量→SIMD"估了混合一段,
> 没计入 (a)gradient/text 根本不经过被加速的路径(Gradient 40% + Text 25%),
> (b)光栅化与 span 物化占其余大头。混合阶段已不再是瓶颈,后续收益排序:
> M1b-4 gradient fetcher(~40%)> M2 glyph atlas(~25%)> 其余。
> **x86 更新(2026-11,Core Ultra 7 255H/MSVC)**:gradient 加速 + SSE4 宽度
> 接通后,同一 premul 场景 **-66%**(1545 vs 4508μs)——"整体 3-10×"在部署
> 架构上以累计方式接近兑现(1.5-3× 端到端),arm64 的 -12% 是该机器标量
> 浮点过强所致,不是方案上限。
> **x86 更新(2026-12-03,HEAD aac57ef)**:同一 premul 场景串行 1524 vs
> 5316μs(3.5×),默认并行配置 1724μs;逐项收益、与 M3 Max 的比值差异和
> 两项默认配置缺陷(auto 线程数逐 draw 解析、DL 批准入缺 accel 下限)
> 见第 6 节「x86/Windows 收益实测与两项配置缺陷」记录。
- 合成端(逐像素标量→AVX2 批处理):微基准 8-16×;
- 整体场景 3-10×,叠进程级并发近线性;
- 对照:静态 SIMD 方案 ≈ blend2d JIT 的 85-95%(arm64 上 JIT 也只有 128-bit NEON,差距仅内联/常量折叠;两段式 span 税只落在 gradient/pattern 上),绝对量级对齐 Skia CPU raster;
- blend2d 自身 no-JIT 构建是纯标量管线 → 新 skity 软绘应显著优于「blend2d 的 iOS 形态」。

## 8. Blend2D 关键文件索引(回查用)

- 签名/dispatch:`pipeline/pipedefs_p.h:117-260`(FetchType 29 值、Signature 位布局)、`pipeline/piperuntime_p.h:101`(16 项 SIMD 查找缓存)
- one/two-stage:`pipeline/pipedefs_p.h:370-388`(`DispatchData`,fetch_func==nullptr 即 one-stage)
- JIT 编译与缓存:`pipeline/jit/pipegenruntime.cpp:298-407`;静态全量展开先例:`pipeline/reference/fixedpiperuntime.cpp:102-126`
- 化简规则(memset/memcpy 塌缩):`pipeline/jit/compoppart.cpp:217-255`
- 光栅化:`raster/analyticrasterizer_p.h:149`(类注释)、`:1203`(cell_merge);band 高度:`raster/rastercontext.cpp:4154-4193`
- SIMD 抽象:`simd/simd_p.h`(架构分发)、`core/api-internal_p.h:125-194`(BL_BUILD_OPT/BL_TARGET_OPT 双宏)、CMake 后缀注入 `CMakeLists.txt:928-944`、级联 dispatch 先例 `core/pixelconverter.cpp:1632-1647`
- 多线程:`raster/workerproc.cpp:260-352`(两遍调度)、`:73-160`(量化 y0 SIMD CommandMatcher)
- CPU 检测(asmjit CpuInfo + 捆绑规则):`core/runtime.cpp:128-168`

## 9. 构建注意事项(Linux,clang,2026-12-02 实测)

环境:veLinux(Debian 12 用户态,glibc 2.36,GCC 12.2),cmake 4.5.1,Ninja。对照过三套编译器:系统 GCC 12、`buildtools` 自带的 Fuchsia clang 18.0.0、mise 安装的 clang 23.1.6(conda-forge 构建,triple 为 `x86_64-conda-linux-gnu`)。以下问题都已实测复现并修复,新增依赖或换工具链时照此检查。

- Highway 的 `evex512`:clang < 19 不认识这个 target feature,会把整条 target 属性丢弃,Highway 的 AVX-512 内联汇编就按无 target 去编,报 `invalid output constraint 'v'`。修复是在 CMake 里对 clang < 19 给 `skity_sw_accel` 整个 target 定义 `HWY_HAVE_EVEX512=0`。`HWY_HAVE_EVEX512` 只在 GCC 14-15 和 clang 18-21 下为 1;clang >= 22 已移除 `evex512` 这个 feature,Highway 不再请求它,但 512 位指令照常生成(clang 23 实测 `libskity_sw_accel.a` 里 zmm 指令约 4.8 万条,ymm 约 4300 条)。另:Fuchsia clang 18 是 2023 年中的早期快照,不认 `-mavx10.1`(clang >= 20 才支持)。
- ExternalProject 的安装目录:上游 CMake 的 GNUInstallDirs 在 64 位 Linux 上默认 `lib64`(本机 mise 安装的 cmake 4.5.1 即如此),macOS/Windows 是 `lib`。libpng、libjpeg-turbo、libwebp 已显式传 `-DCMAKE_INSTALL_LIBDIR=lib`,zlib 用它自己的同名变量固定为 `lib`。新增 C 依赖时要照做,否则消费方按 `lib/` 找不到库。
- 链进 `.so` 的静态库要 `-fPIC`:libjpeg-turbo 的 `turbojpeg.c` 把 `errStr` 存在线程局部变量里,非 PIC 对象下 clang 生成 local-exec TLS 重定位(`R_X86_64_TPOFF32`),链接 `libskity-codec.so` 时报 `local-exec is incompatible with -shared`。加 `-fPIC` 后变为 local-dynamic(`R_X86_64_TLSLD` + `__tls_get_addr`)。zlib、libpng 本来就带 `-fPIC`;libwebp 没有 TLS 变量,暂未加。这与编译器无关:gcc 12 对非 PIC 的 TLS 同样生成 `R_X86_64_TPOFF32`,`gcc -shared` 同样报 `recompile with -fPIC`。
- C/C++ 编译器必须成对更换:只换 `CMAKE_C_COMPILER`、留着旧的 `CMAKE_CXX_COMPILER` 时,链接由 C++ 编译器驱动,却带上 C 编译器的 implicit link 信息(conda 目录的 `-L` 加 `-lgcc -lgcc_s`),`-lm` 解析到 conda sysroot 里的 ld script(写死 `/lib64/libm.so.6`),而 veLinux 的 glibc 在 `/usr/lib/x86_64-linux-gnu/`,于是报 `cannot open /lib64/libm.so.6`。换编译器要清空构建目录:`CMakeFiles/` 下的探测信息和已编对象都绑定旧工具链。
- ExternalProject 子构建不继承顶层的编译器和构建工具:zlib、libpng、libjpeg-turbo、libwebp 只认环境变量 `CC`/`CFLAGS` 等,不导出的话会落到系统的 `/usr/bin/cc`;`ninja` 也必须在 PATH 上(子构建不继承 `CMAKE_MAKE_PROGRAM`)。fontconfig 走 meson,同样从环境读取。
- mise 的 clang(conda-forge 构建)C++ 部分不完整:包里没有 C++ 标准库头文件(`include/c++/` 不存在),`clang++` 链接报 `cannot find -lstdc++`,也没有 libc++ 可切。解法是在 `CFLAGS`/`CXXFLAGS` 里加 `--gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/12 -L/usr/lib/x86_64-linux-gnu`,借用主机 GCC 12 的头文件和 libstdc++。代价是产物的 GLIBCXX 依赖到 3.4.30,正好是 GCC 12 的上限。注意 `.mise-bins/clang` 是个 shell 包装脚本,且 C 驱动模式编 `.cpp` 不链 C++ 运行时,不能拿它验证 C++ 链接是否可用。

实测可用的配置(桥接参数只存在于环境变量里,每个新 shell 都要重新设置):

```bash
MC=$HOME/.local/share/mise/installs/clang/23.1.6
export CC=$MC/bin/clang-23 CXX=$MC/bin/clang++-23
export CFLAGS="--gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/12 -L/usr/lib/x86_64-linux-gnu"
export CXXFLAGS="$CFLAGS"
export PATH=$PWD/buildtools/ninja:$PATH
cmake -S . -B out-clang -G Ninja -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX
ninja -C out-clang
```

构建后这样核对:

- 所有 `CMakeCache.txt`(含各子构建)里的 `CMAKE_C_COMPILER`/`CMAKE_CXX_COMPILER` 是同一套;
- `third_party/{libpng,libjpeg-turbo,libwebp}/lib` 存在,且没有 `lib64`;
- `third_party/fontconfig/meson-logs/meson-log.txt` 里 `FT_Get_BDF_Property` 等 5 项为 YES(为 NO 说明 fontconfig 的编译探测没通过);
- `readelf -V` 看 `libskity.so`、`libskity-codec.so` 需要的 GLIBCXX/GLIBC 版本是否被目标机器满足。
