# K7sEngine

K7sEngine 是独立的原生 ONNX 视频超分辨率推理引擎，提供 C ABI 和
`k7se` 命令行工具。

当前版本实现 ONNX Runtime DirectML、CUDA 和 TensorRT 后端；补帧仍为预留接口。
三个 GPU 后端固定使用本地源码编译的同一份 ONNX Runtime **v1.32.0**，commit 为
`fab30a46491a40f5e4c968b80e8a59acbbb91b53`，不再通过旧版 NuGet Runtime。

## 支持范围

- Windows 11 x64（build 22000 或更高版本）；
- DirectML GPU，或支持 CUDA 13.5/TensorRT 11.5 的 NVIDIA GPU；
- ONNX Runtime DirectML/CUDA/TensorRT v1.32.0（本地源码构建）；
- CUDA 13.5.0 与 cuDNN 9.29.0.40 运行时随安装包分发；
- TensorRT 11.5.0.63 运行时随安装包分发；
- zimg；
- C23/C++23。

不支持 Windows 10、32 位 Windows、Linux 或 macOS。

## Windows 11 构建

构建系统为 Meson 1.3 或更高版本。`build.ps1` 优先使用 Clang64
Clang/Clang++，不存在时使用 UCRT64 GCC/G++；工程固定使用 C23 编译 C 文件，
使用 C++23 编译 C++ 文件，并根据实际编译器打包对应运行时 DLL。
ONNX Runtime 的依赖源码构建需要 Visual Studio 2022 x64、Windows 11 SDK、
Git、uv 和可用的本机代理。CUDA 13.5 不是从本机工具链读取，而是从 NVIDIA
官方 redistributable 固定下载；cuDNN 9.29.0.40 与 TensorRT 11.5.0.63
运行时同样下载并固定。最终用户不需要安装 CUDA Toolkit、cuDNN 或 TensorRT
Toolkit。

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\scripts\fetch_onnxruntime_dml.ps1 -EnableCuda -EnableTensorRt
.\scripts\build.ps1
```

`fetch_onnxruntime_dml.ps1` 会固定检出 ONNX Runtime v1.32.0，下载 DirectML
1.15.4、CppWinRT 和 protobuf 官方 NuGet 依赖。指定 `-EnableCuda` 时，还会
固定下载 CUDA 13.5.0 redistributable 与 cuDNN 9.29.0.40。指定
`-EnableTensorRt` 时会额外固定 NVIDIA `tensorrt_cu13_libs==11.5.0.63`
运行时与 TensorRT `v11.5` 源码 commit
`7fe18f085276e1e1dd1f872c5b6568143b31b57d`；源码头文件和已验证版本的 DLL
用于生成 CMake 所需的 MSVC import library。构建通过 Visual Studio 2022 x64
MSVC/Ninja Release 同时编译 DML/CUDA/TensorRT provider，并将头文件和运行时
阶段到 `.deps/onnxruntime-v1.32.0`。默认并行度为当前逻辑 CPU 数的一半，
可通过 `-Parallel` 覆盖；版本号不接受覆盖。

`build.ps1` 会调用 Meson 完成 configure、compile、test 和 install。
构建环境需要通过 pkg-config 提供 zimg。构建会把 ONNX Runtime DirectML、ONNX Runtime shared/CUDA/TensorRT provider、
DirectML、CUDA 13.5、cuDNN 9.29、TensorRT 11.5 和 zimg DLL 全部复制到引擎
旁边。默认安装目录为 `build/install/`，其中包含
`K7sEngine.dll`、CLI、导入库和公开头文件。只需要 DirectML 的纯 DML 构建
可使用 `build.ps1 -DmlOnly`。

CUDA 分发只包含当前超分算子路径实际需要的 runtime DLL：cudart、cuBLAS、
cuBLASLt，以及 Conv/graph/heuristic/op 引擎对应的 cuDNN DLL；不会携带未使用的
cuFFT、cuRAND、cuSOLVER、cuSPARSE、NVRTC/NVVM/JIT 工具链。
TensorRT 分发保留 PTX 和所有 GeForce RTX 所需的 builder resource：
SM75（RTX 20）、SM86（RTX 30）、SM89（RTX 40）与 SM120（RTX 50）；不能只按
当前测试机的架构裁剪。SM80、SM90、SM100 属于数据中心 GPU，不打包到 GeForce
通用分发。TensorRT 冷构建只加载匹配 GPU 的 resource，但 PTX resource 不能
替代对应 SM DLL。

安装目录的 `bin/licenses/` 会包含 K7sEngine MIT、ONNX Runtime MIT、
DirectML 1.15.4、CUDA 13.5、cuDNN 9.29、TensorRT 11.5 和第三方声明。
CUDA/TensorRT 许可只在相应 Meson option 开启时打包。

`onnxruntime.dll` 的加载顺序是：调用者通过 `runtime_path`/`--runtime`
显式指定，其次为 `K7sEngine.dll` 同目录，最后为 `PATH`。显式运行时目录、
引擎目录和 `PATH` 目录也依此顺序作为 CUDA/cuDNN/TensorRT 动态依赖搜索目录。

## 命令行

```powershell
k7se inspect --model model.onnx
k7se prepare --model model.onnx --backend trt --width 1920 --height 1080
k7se upscale input.ppm output.ppm --model model.onnx --backend cuda
k7se upscale input.ppm output.ppm --model model.onnx --backend trt
```

`prepare` 只支持 TensorRT。它会创建一次固定尺寸 session、生成或验证
engine/timing cache，然后立即退出，不读取或写入任何图像。动态尺寸模型必须
同时提供 `--width` 与 `--height`；静态尺寸模型可省略，两者都按模型元数据推断。
可一并指定 `--device`、`--threads` 和 `--runtime`。建议在首次播放视频前运行。

命令行根据扩展名直接读取 `.jpg`、`.jpeg`、`.png`、`.webp` 和二进制 P6 PPM。
JPEG、PNG、WebP 输出由输出路径扩展名自动编码，无需额外转换命令：

```powershell
k7se upscale input.png output.webp --model model.onnx
k7se upscale input.webp output.png --model model.onnx
k7se upscale input.png output.jpg --model model.onnx
```

PNG/WebP 的输入 alpha 会保留，JPEG 输入/输出不带 alpha。常见图片编码使用
8-bit RGB/RGBA；需要 10/16-bit 时使用下面的原始格式接口。若
`onnxruntime.dll` 不在 CLI/引擎目录旁，可用 `--runtime` 指定路径。
JPEG/PNG/WebP/PPM 的宽高从文件自身读取；raw 输入优先使用 ONNX 的静态
输入宽高。只有模型输入宽高为动态维度、raw 文件又无元数据时，才需要通过
`--width`、`--height` 指定尺寸。输出格式通过 `--output-format` 选择：

```powershell
k7se upscale input.rgba output.yuva --model model.onnx `
    --input-format rgba32 --output-format yuva32 `
    --width 1920 --height 1080
```

需要减少量化误差时使用高位深模式：

```powershell
k7se upscale input.rgba64 output.yuva444p16 --model model.onnx `
    --input-format rgba64 --output-format yuva444p16 `
    --quality high --color-range full `
    --width 1920 --height 1080
```

`vf=k7e` 的 `quality=efficient` 忽略输入位深和 alpha。三通道 RGB 模型未
显式指定输出格式时，内部输入/输出固定为 8-bit `GBRP8`；这使 zimg 的
pixel-depth/range/subsampling graph 可直接写入 planar buffer；单通道模型固定使用
8-bit YUV 输入，但保留源的 420/422/444 采样；默认输出仍为 `YUV444P`。
RGB 源交给单通道模型时先转换为 YUV444。CLI/raw 库调用者仍直接提供 `K7sEngine_Frame`
的原始格式，只有输出格式可由 `quality=efficient` 自动选择。

`quality=high` 在未显式指定输出格式时，RGB 模型默认输出 `rgba64`，单通道
模型默认选择 `yuv444p16`/`yuva444p16`，具体依据输入是否带 alpha；RGB 模型
同理选择 `rgb48`/`rgba64`；`vf=k7e` 则优先使用 `gbrp16`/`rgba64`，让后续
zimg 直接进行颜色/位深转换。显式指定 10/16-bit 输出格式时，`auto` 和
`standard` 会启用高位深输入；`efficient` 只改变输出格式，输入仍保持 8-bit
GBRP8/YUV native sampling。mpv 默认 `efficient`。原始 planar 文件按 Y、U、V、A
顺序保存，10/16-bit 样本使用小端 uint16_t；10-bit 有效值位于低 10 位。

### FP32 模型转 FP16

`quality` 只控制像素格式、位深与引擎输入/输出布局，不会量化 ONNX 权重，
也不会修改模型算子或张量类型。K7sEngine 接受已经导出的 FP32 或 FP16 ONNX
模型，不在启动或推理时进行模型量化。

优先由模型作者从训练框架直接导出原生 FP16 ONNX；没有训练源码时，再使用
Microsoft Olive、`onnxconverter-common` 等受维护的专业 ONNX 转换工具。转换时
建议保留图输入/输出为 FP32，并只把目标 provider 中有验证过 FP16 实现的内部算子和权重转换为
FP16；`Resize`、`Upsample`、`ReduceMean`、`GridSample` 及自定义算子等需要保留
在 FP32，直到它们在目标 ONNX Runtime/DirectML/CUDA 版本上验证通过。

转换结果不能只看文件大小或速度，至少完成以下验证：

1. 使用 `onnx.checker.check_model` 检查静态图；
2. 在目标版本的 ONNX Runtime DirectML/CUDA 中加载并完整运行；
3. 对同一输入比较 FP32、转换后模型和原生 FP16 模型的最大误差、PSNR 与
   实际画面，重点检查热点、暗部和插值边缘；
4. 在完整视频链路中确认没有逐帧漂移、类型不匹配或仅在冷启动时出现的失败。

## 库接口

应用程序链接 `K7sEngine` 并包含 `include/k7sengine/k7sengine.h`。通用接口
`K7sEngine_Process` 支持下列像素格式：

- `RGB24`：打包 R/G/B；
- `RGB48`：打包 16-bit R/G/B；
- `GBRP8/GBRP10/GBRP16`：G/B/R 连续平面；
- `RGBA32`：打包 R/G/B/A；
- `RGBA64`：打包 16-bit R/G/B/A；
- `YUVA32`：打包 Y/U/V/A，YUV 使用 BT.709 全范围表示；
- `YUV420P8/YUV420P10/YUV420P16`；
- `YUV422P8/YUV422P10/YUV422P16`；
- `YUV444P8/YUV444P10`；
- `YUV444P16`：三个同尺寸的 16-bit Y/U/V 平面；
- `YUVA444P8`：四个同尺寸的 8-bit Y/U/V/A 平面；
- `YUVA444P16`：四个同尺寸的 16-bit Y/U/V/A 平面。

后端性能取决于模型图。DirectML 能把包含逐通道 `PRelu`、Resize 和像素重排
的静态超分图整图融合；CUDA EP 对不支持激活融合的节点仍按独立 kernel
执行。对这类大量高分辨率中间张量模型，DML 可能快于 CUDA；CUDA 的优势
更常出现在 cuDNN 能融合或有现成优化 kernel 的图结构中。TensorRT 使用
ORT TensorRT EP 对输入 ONNX 分图、构建和缓存 engine；不支持的节点回落到
同一 stream 的 CUDA EP。TRT 11 使用 strong typing，K7sEngine 不额外强制
FP16/TF32 精度。

输入可以是任意上述格式，输出通过 `K7sEngine_OutputOptions.pixel_format`
显式选择。模型没有 alpha 输出，因此 alpha 从时域窗口中心帧双线性重采样；
输入没有 alpha 时引擎不会创建 alpha 平面，而是使用不带 alpha 的 RGB/YUV
格式。单通道/luma 模型从 YUV/YUVA 输入直接读取 Y 平面，不做 RGB/YUV
往返；只有 RGB 模型才构造三通道 RGB 张量。高位深路径直接把 10/16-bit 样本
归一化为模型 float，不经过 8-bit 中间量化。旧 luma `inside` 链路使用 zimg
在引擎内部从原始 U/V 平面拉伸色度；YUV420/422 输入不再强制转换为 YUV444。
K7sEngine 的所有像素格式、位深、range、YUV↔RGB、subsampling、alpha 和
模型 FP16/FP32 plane 转换均只通过 zimg；engine 侧只进行 packed/planar
数据布局适配和 tensor window 管理。
`K7sEngine_Frame.chroma_location` 必须传入对应的色度采样位置。时域模型的
`frame_id` 必须对不可变源帧保持稳定且唯一；桥接会自动填充。外部调用者可将
`frame_id` 保持为 0 关闭滑窗 tensor 复用，mpv 只对真实源帧使用非零 ID。

输出图像由 `K7sEngine_ProcessedImage` 返回，调用前必须将 `struct_size`
初始化为 `sizeof(K7sEngine_ProcessedImage)`，使用完成后调用
`K7sEngine_FreeProcessedImage`。同一 session 的重叠
`K7sEngine_Process` 调用会按顺序执行；需要并发推理时应创建独立 session。
调用者仍需独立管理每次调用的输入、输出和推理结果。

`K7sEngine_CreateOptions.input_width/input_height` 应在已知输入尺寸时同时
设置。引擎会先通过仅 CPU 的元数据 session 读取动态符号，再创建固定尺寸的
DirectML/CUDA/TensorRT session；这样不会先创建并丢弃一个动态 GPU session。两个字段都为
零时，创建仍可用于读取模型元数据，首个 `K7sEngine_Process` 会在推理前完成
固定尺寸初始化。初始化只创建并缓存静态 input/output tensor，不再用零输入
额外执行一轮或两轮预热；首个真实帧直接驱动 provider graph。CUDA 后端为每个
session 缓存 pinned host staging tensor、device input/output tensor 和独立 CUDA
stream；H2D、ORT 计算与 D2H 在同一 stream 上异步提交，仅在该 stream 完成后
读取输出。run-level provider 同步关闭，模型常量与中间 tensor 由 CUDA
provider 在 GPU arena 管理。

TensorRT 后端沿用同一份 pinned host staging tensor、device input/output tensor
和独立 CUDA stream。每个模型/设备/输入尺寸的 engine 与 timing cache 位于
`%LOCALAPPDATA%\K7sEngine\TensorRT\11.5.0.63`；首次使用该组合时由 ORT TensorRT
EP 构建，后续 session 优先复用缓存。并发 stream 的 engine 构建按 ORT
`trt_force_sequential_engine_build` 顺序执行，避免同时编译造成额外显存峰值。
切换模型、输入尺寸、TensorRT 版本或 GPU 时会触发独立缓存；冷启动构建时间
取决于模型，不能代表已缓存后的实时推理速度。
TensorRT 后端不是原版 vs-mlrt `vstrt` 的独立 `trtexec` engine 载入器；模型输入
仍是 ONNX，构建、分图、fallback 和 cache 均由 ORT v1.32 TensorRT EP 管理。

模型约定：

- 仅支持一个 NCHW 输入和一个 NCHW 输出；
- 支持 FP32 或 FP16 张量；
- 输出通道必须为 1 或 3；
- 输入通道必须是输出通道的奇数倍，用于表示时域帧窗口；
- 输入宽高可以是动态维度，也可以与调用者提供的帧尺寸完全一致。

单通道模型预测亮度，色度从窗口中心的 RGB 帧重建。多帧超分模型按照时间顺序接收
帧，调用方需要负责首尾边界补齐。

配套的 `mpv-pk` 已实现 `vf=k7e`。默认使用 `quality=efficient`、两个并发推理流并保持帧顺序，
可通过 `streams` 调整。`backend=dml`、`backend=cuda` 与 `backend=trt` 共享
同一个 ABI 和像素
转换链路，`device` 选择 DirectML/CUDA 设备索引；`threads` 只控制 ONNX Runtime
的 intra/inter-op
线程数。`skip-res` 可设置源视频面积阈值，例如 `skip-res=2048x1200`、
`skip-res=2048*1200` 或 `skip-res=2457600`。首帧面积严格大于阈值时直接
透传；该模式不加载 K7sEngine、不创建 session/thread pool/converter，等于
阈值时仍执行推理。
Dolby Vision Profile 5 仍按旧路径执行 ONNX 超分。`vf=k7e` 每次播放首次检测到
DOVI 时发出一次警告：3-channel RGB 模型继续使用通用 DOVI→RGB 转换，但该
路径尚未完整支持 DOVI reshaping。图像属性仍按现有机制复制，HDR10/HDR10+
的 `scene_max/scene_avg/ootf` 与 FFmpeg side data 也会保留。
mpv 读取首帧尺寸后才创建固定尺寸 GPU session；已完成但等待顺序
输出的帧不会继续占用 GPU stream，队列只保留一个额外的有序等待槽。
mpv 输入不需要预先限制为上述格式，而是通过
与 `vf=format` 相同的 `mp_autoconvert` 转换链接受其支持的软/硬件格式。三通道
模型只在源帧带 alpha 时接收 RGBA32/64；无 alpha 时 8-bit RGB 模型统一接收 GBRP8，
10/16-bit 源接收 GBRP10/16；单通道模型在源帧
带 alpha 时接收 YUVA444P8/16，否则保留 YUV420/422/444 的原始采样，避免亮度
超分产生额外 4:4:4 转换和无意义 alpha 平面。只有 RGB 源才先转换为 YUV444。
RGB 模型对 8-bit 源使用连续平面 `GBRP8`，对 10/16-bit 源使用连续平面
`GBRP10/16`；10-bit H.265 不会升到
16-bit 或降到 8-bit。滤镜输出可指定 `rgb24`、`rgb48`、`gbrp8`、`gbrp10`、`gbrp16`、
`rgba`、`yuv420p8`、`yuv422p8`、
`yuv444p8`、`yuva444p8`、`yuv420p10`、`yuv422p10`、`yuv444p10`、
`rgba64`、`yuv420p16`、`yuv422p16`、`yuv444p16` 或 `yuva444p16`；设置
`quality=high` 后，输入与默认输出均提升到 16-bit；`quality=efficient`
则把 RGB 模型固定到 8-bit planar `GBRP8` 路径，luma 模型固定到 8-bit
YUV444P 路径。
K7sEngine 将 `libzimg-2.dll` 作为硬依赖用于全部像素转换；
安装包必须将该 DLL 与 `K7sEngine.dll` 放在同一目录。

使用 `backend=trt` 时，mpv 首帧初始化需要构建或反序列化 engine。
`vf=k7e` 会在等待超过 500 ms 后显示一个 DPI 缩放的独立置顶 Win32
进度窗口，展示当前 session、已等待时间和最新 TensorRT/ORT 日志。该窗口
不依赖 mpv OSD 或已经提交的首帧，所以即使视频链被构建过程阻塞仍能更新；
TensorRT 未提供可靠百分比，因此显示的是不确定进度而非虚假的完成百分比。
完整日志追加写入对应 cache 目录的 `k7se-trt.log`；构建失败时错误消息会
包含该日志路径。

## 项目文本格式

K7sEngine 的源码、脚本、配置和文档统一使用 UTF-8 与 LF 换行。

尚未实现的计划功能记录在 [TODO.md](./TODO.md)；文档中的未来参数不代表
当前版本已提供这些接口。
