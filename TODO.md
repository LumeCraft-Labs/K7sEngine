# K7sEngine TODO

本文档只记录已确认但尚未实现的功能，不代表当前公开接口支持这些参数。

## mpv-pk `vf=k7e` 的 RGB 模型 Dolby Vision 支持

为 `mpv-pk` 的 `vf=k7e` 补充明确的 Dolby Vision 输入处理策略。K7sEngine
当前 RGB tensor 接口不表达 DOVI reshape 语义，桥接层需要在调用引擎前
选择正确的图像域，并定义输出时保留 DOVI、转换为 HDR10 或直接不处理。

在该接口完成前，RGB 模型可按旧转换路径继续超分并发出兼容性警告，但
不应声称输出仍是端到端正确的 Dolby Vision。

## luma 模型的 chroma 旁路

计划为 `mpv-pk` 的 `vf=k7e` 增加独立参数：

```text
chroma=inside|outside
```

默认值必须是 `inside`，以保持当前行为和兼容性。

### `chroma=inside`

- 保留当前 K7sEngine 内部分支，由引擎读取 YUV 参考帧中的 U/V。
- 旧链路仍可优化 CPU 热点、减少重复采样和避免非必要 alpha 计算。
- luma 模型只把 Y 平面送入 ONNX；YUV420/422/444 源保留原始采样，
  仅 RGB 源转换为 YUV444。
- 同位深与同 range 的 U/V 使用引擎内部 zimg graph 从原始平面直接缩放；
  bridge 负责传递 `chroma_location`。
- 引擎将模型输出的 Y 与中心参考帧的 U/V 插值结果合并，生成请求的
  YUV/RGB 输出。

这是现阶段唯一实现的模式。

### `chroma=outside`

- K7sEngine luma 模型只接受并返回单通道 GRAY8/10/16。
- `vf_k7e` 只把 Y 平面送给引擎；与 `inside` 的区别是 U/V 不再进入
  K7sEngine，全部由桥接层的 zimg 处理。
- 原始 U/V 平面走旁路，由 mpv 的 zimg 使用其原始尺寸、采样系数、
  `chroma_location` 和色度相位直接缩放到目标平面。
- zimg 输出的 U/V 与 K7sEngine 输出的 Y 在滤镜侧合并。
- 对已经是 RGB 的源，先由 zimg 转成 YUV444 才存在 Y/U/V 分量；这种
  情况不能使用“直接旁路原始色度”，应保持兼容转换路径。
- `outside` 必须与输出采样格式、奇数宽高、裁剪和动态分辨率变化一起验证。
- 异步 stream 的生命周期必须同时覆盖模型 Y 图像和 zimg U/V 图像，
  合并图像只能在所有底层引用释放后回收。

实现前必须保证：

1. `chroma=inside` 的现有输出作为回归基线；
2. 旁路正确保留 range、bit depth、matrix、primaries 和 chroma location；
3. 420/422/444 均逐像素验证相位；
4. P010/NV12/硬件帧不能错误地把存储平面当作普通 planar U/V；
5. 2K、4K、奇数尺寸和跨分辨率切换均可运行；
6. 只使用 zimg，不加入 swscale fallback。

## RGB/luma 模型的 alpha 旁路

计划为 `vf=k7e` 增加独立参数：

```text
alpha=inside|outside
```

默认值必须是 `inside`。

### `alpha=inside`

- 保留当前 K7sEngine 内部 alpha 插值路径。该路径同时适用于 RGB 模型的
  RGBA/RGBA64 与 luma 模型的 YUVA/YUVA444P。
- 输出带 alpha 时，alpha 由中心参考帧按输出尺寸插值。
- 只在输出确实需要 alpha 时执行插值；无 alpha 输出不得为其做无效计算。

### `alpha=outside`

- `vf_k7e` 不把 alpha 送入 K7sEngine 推理路径；RGB 和 luma 模型只接收
  各自需要的颜色通道或亮度通道。
- 原始 alpha 平面作为独立 GRAY8/16 平面由 zimg 缩放。
- 对 RGB 模型，缩放后的 alpha 与 K7sEngine 的 RGB 结果合并为 RGBA；
  对 luma 模型，则与 K7sEngine 的 Y 以及 chroma 路径产出的 U/V 合并。
- 输入没有 alpha 时不创建额外平面。
- `quality=efficient` 是否仍忽略 alpha 由现有质量语义决定，不由
  `alpha` 参数单独改变。

`outside` 的所有权、异步顺序、位深和奇数尺寸要求与 chroma 旁路相同。
该参数同样尚未实现，当前滤镜不得接受它。

## 参数关系

未来接口允许独立组合：

| `chroma` | `alpha` | 路径 |
| --- | --- | --- |
| `inside` | `inside` | 当前兼容链路 |
| `outside` | `inside` | U/V 旁路，alpha 仍由引擎处理 |
| `inside` | `outside` | U/V 仍由引擎处理，alpha 由滤镜侧旁路 |
| `outside` | `outside` | 两者均在 `vf_k7e` 侧使用 zimg 处理 |

对 RGB 模型，`chroma` 不适用，但 `alpha=inside/outside` 仍独立生效。
`quality`、`chroma` 和 `alpha` 是三个独立维度，不得把后两者折叠进 quality
模式。
