<div align="center">

# ps5-pc-mvfg

**将 PS5 游戏引擎原生的运动矢量与反向深度（Reversed-Z Depth）通过有线网口实时传输到 PC 显卡，在干净无水印的 HDMI 采集画面上同步驱动 DLSS 帧生成与 DLSSNR 神经渲染。**

[English](README.md) | [简体中文](README.zh-CN.md)

[![License: GPL-3.0-or-later](https://img.shields.io/badge/License-GPL--3.0--or--later-blue.svg)](LICENSE)
![Console: PS5 (jailbroken)](https://img.shields.io/badge/Console-PS5%20%28jailbroken%29-lightgrey)
![PC: Windows 11 · D3D12 · RTX](https://img.shields.io/badge/PC-Windows%2011%20%C2%B7%20D3D12%20%C2%B7%20RTX-76b900)
![Status: experimental](https://img.shields.io/badge/Status-experimental-orange)

</div>

---

## 4K 实机真实帧 vs. DLSS-G 3× 生成帧逐帧对比（`v2.1.0` / `VGA5.8`）

以下对比图均直接截取自 PS5（`vga58`，40 FPS 原生）+ PC RTX 4090（**4K 超分 + DLSSNR 神经渲染 + DLSS-G 3× 插帧三项同开**，关闭边缘神盾，1 分钟实录全程 `0` 次回退纯光流）的连续不重复 4K（`3840 × 2160`）实机画面。DLSS-G 3× 以 **`真实帧 → 生成帧 1 → 生成帧 2`** 3 帧为周期循环输出，因此每组连续 3～4 帧窗口均同时覆盖真实帧与中间生成帧（边缘特征可辨处已逐帧标明具体相位）。

### 密林树冠与天空边界（`vga58` 非天空优先预算）
满屏棕榈树林高速扫视角实测中，`sparse_raw_max` 冲至 `37,148`（其中 `sky = 21,869`），触发的 `250` 次截断 **`250 / 250`（100%）全部命中 `sky_trunc`**，非天空物体截断归零：

![VGA5.8 4K 高速横扫高楼与棕榈树叶 4 帧对比](docs/images/vga58-4k-canopy-building-sweep.jpg)
*高速横扫视角（`diffs ≈ 10`，`f_02` 上一周期生成帧 2 → `f_03` 真实帧 → `f_04` 生成帧 1 → `f_05` 生成帧 2）下的高楼阳台、百叶窗与棕榈树叶 —— 非天空建筑几何在全部 4 帧中稳固无扭曲、无成片截断黑点（仅 200% 放大下垂挂叶尖跨过亮墙时有轻微 `1 px` 边缘闪烁）。*

![VGA5.8 4K 蓝天树冠与棕榈叶尖 3 帧对比](docs/images/vga58-4k-palm-sky-tips.jpg)
*密集树冠与棕榈叶尖对纯蓝天背景（连续 3 帧不重复画面 `f_02–f_04`：含 1 张真实帧 + 2 张 DLSS-G 生成帧）—— 细碎枝叶边缘在整个 3× 周期内均保持干净利落。*

### 高速甩镜头人物轮廓（`AuxClean` FG 前景抗锯齿细边保护）
仅作用于 FG 插帧层的颜色门控 `1–2 px` AA 细边归前景保护（RTX 4090 4K 压测增量 `+0.081–0.082 ms`，不动 NR、HUD 与纯背景硬边；启动前设 `VEYRA_AUX_RIM_DILATE=0` 可关闭做 A/B 对照）：

![VGA5.8 4K 广场高速扫视角人物与棕榈树 4 帧对比](docs/images/vga58-4k-character-plaza-pan.jpg)
*广场高速横扫（`diffs ≈ 10.6`，`f_04` 真实帧 N → `f_05` 生成帧 1 → `f_06` 生成帧 2 → `f_07` 真实帧 N+1），亮色衬衫与发丝贴近暗色大楼与棕榈树 —— `f_05` 生成帧与真实帧高度接近，`f_06` 仅在 200% 放大下于头顶发丝外侧见发丝级浅弧及袖边少量 `1 px` 碎点。*

![VGA5.8 4K 深色长裤对亮色人行道 4 帧对比](docs/images/vga58-4k-character-sidewalk-pan.jpg)
*深色长裤对有颗粒纹理的亮色水泥人行道（`f_02` 上一周期生成帧 2 → `f_03` 真实帧 → `f_04` 生成帧 1 → `f_05` 生成帧 2）—— 裤边与地面颗粒保持锐利不发胖，但在 200% 放大下因水泥微纹理超出 `dilateRim` 保守的 `10%` 平坦度门控，生成帧裤腿外侧约 `5–15 px` 处仍可见连续 `1 px` 细暗轮廓线。*

![VGA5.8 4K 极限高速甩镜头人物轮廓 4 帧对比](docs/images/vga58-4k-character-extreme-pan.jpg)
*极限高速甩镜头（`diffs ≈ 14.0`，`f_02` 上一周期生成帧 2 → `f_03` 真实帧 → `f_04` 生成帧 1 → `f_05` 生成帧 2）—— 人物、武器与背后大楼主体几何完整，但 200% 停帧放大下生成帧（`f_04`/`f_05`）可见白衬衫靠暗大楼一侧紧贴衣边的 `1–2 px` 暗色锯齿描边，以及深裤外侧极细 `1 px` 竖线。*

---

## 致谢与上游项目声明

本项目只是建立在前人杰出工作之上的轻量跨设备胶水与适配层。饮水思源，致谢先行。

### 上游项目与作者

- **[@Swordpdf](https://github.com/Swordpdf)** 及 **[ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg)**（`GPL-3.0-or-later`）全体贡献者：发掘并定位了 PS5 原生运动矢量与深度缓冲，构建了游戏与固件 Hook 架构、PS5 Payload 构建工具链及 Vulkan 驱动集成方案；本仓库的 `ps5-mvexport/` 正是在此基础上改造而来。
  特别感谢 **Mihawk-99** 开源的 GPL-3.0 PS5 Vulkan 驱动（`ps5vk`，位于 `ps5-mvfg/driver/`），本项目的 PS5 导出器直接链接该驱动。
  众多社区开发者为 `ps5-mvfg` 贡献了关键研究与代码，完整致谢名单见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
- **[@Likely7](https://github.com/Likely7)** 开源的 **[Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo)**（`GPL-3.0`）：PC 端实时采集、超分辨率、光流、DLSS 帧生成与 DLSSNR 神经渲染引擎。本仓库的 `veyra-patch/` 是基于其上游源码的干净补丁系列。

  > **安全提示：** 请仅从官方仓库 <https://github.com/Likely7/Veyra-NRVideo/releases> 下载 Veyra 官方发布包，并逐一核对官方提供的 `SHA256SUMS.txt` 校验值。切勿运行任何第三方搬运站或仿冒网站提供的 Veyra 安装包。

- **[@Lilpez](https://github.com/Lilpez)** 开源的 [LPZ-Framegen](https://github.com/Lilpez/LPZ-Framegen)（`GPL-3.0`），以及 **[@ZiZc3](https://github.com/ZiZc3)** 开发的 [VI-Patch](https://github.com/ZiZc3/VI-Patch)（提供了本方案所依托的 40 FPS / 120 Hz 游戏模式）。
- **Yann Collet** 开源的 [LZ4](https://github.com/lz4/lz4)（`BSD-2-Clause`）：以 `ps5-mvexport/lz4.c` 与 `lz4.h` 随仓附带，同时用于 PS5 端实时压缩编码与 PC 端原生解码。
- **`ps5-payload-sdk` / `elfldr`** 社区生态：提供了编译加载器与常驻自启程序的 SDK，以及在主机端执行 ELF Payload 的加载环境。

### 上游已有能力 vs. 本仓库新增内容

| 模块 | 上游来源 | 本仓库（`ps5-pc-mvfg`）新增内容 |
|---|---|---|
| 原生 MV 与深度定位、Hook 点位、Payload 工具链 | `ps5-mvfg`（Swordpdf 及贡献者） | 改造为**纯导出模块** `ps5-mvexport/`，剥离主机端插帧 |
| PS5 Vulkan 驱动（`ps5vk`） | `ps5-mvfg` `driver/`（Mihawk-99） | 原样链接，零改动 |
| 帧生成执行端 | `ps5-mvfg`（截至 v0.9）在 **PS5 自身 GPU 上**完成帧生成 | 将帧生成与神经渲染全部卸载至 **PC 独立显卡**，PS5 仅负责导出引导数据 |
| 跨设备实时传输 | 无 | `VGA5`（`vga58` **v2.1.0 默认推荐**，两端均为 VGA5.8；旧版 PC 沿用 `vga56`）/ `VGA4` / `VGA3` / `VGA2`：`480 × 270` 主网格 + 每混合格 `4 × 4` 硬件深度掩码（`mask16`）、逐帧 TAA 抖动对齐、`vga58` 非天空优先树冠截断、FG 前景抗锯齿轮廓保护（`AuxClean`）、`960 × 540` 原生精确 UI 掩膜、`16 × 9` 亮度指纹、800 Mbps 节流有线 UDP；**Veyra v2.2.5 内嵌无锁 C++ UDP 接收与解码器**（`0001–0043` 共 43 个补丁） |
| 采集、超分、光流、DLSS-FG、DLSSNR | `Veyra-NRVideo`（Likely7） | 补丁系列（主推 v2.2.5，保留 v2.2.4 / v2.2.3）：新增内嵌 UDP 接收、Rank-ZNCC 视觉指纹与干净 HDMI 时序同步、懒执行 NVOF、稀疏背景与解析式相机运动融合及 FG/NR 双路分发 |

上游 `ps5-mvfg` 在 PS5 自身 GPU 上执行帧生成；**`ps5-pc-mvfg` 不在主机端做任何帧生成。** PS5 仅通过有线网口以 `VGA3` 协议（向下兼容 `VGA2`）实时发送原生运动矢量、反向深度、`16 × 9` 亮度指纹及稀疏背景边缘层，同时通过独立的**干净 HDMI** 信号输出原始游戏画面（不在画面里叠加任何光学条形码或水印标记）。Veyra v2.2.5 直接在进程内用 C++ 接收并解码 UDP、自动对齐两路信号、在原生引导新鲜完整时按需跳过光流（**Lazy NVOF**），并将同一份原生几何与运动引导**同时送入 DLSS 帧生成（FG）与 DLSSNR 神经渲染（NR）**。

---

## 目录

- [4K 实机真实帧 vs. DLSS-G 3× 生成帧逐帧对比（`v2.1.0` / `VGA5.8`）](#4k-实机真实帧-vs-dlss-g-3-生成帧逐帧对比v210--vga58)
- [PS5 原生运动矢量与深度可视化](#ps5-原生运动矢量与深度可视化)
- [系统架构与技术设计](#系统架构与技术设计)
- [有线网口传输协议（VGA3 / VGA2）与网卡调优](#有线网口传输协议vga3--vga2与网卡调优)
- [全链路延迟拆解与实机性能数据](#全链路延迟拆解与实机性能数据)
- [完整配置指南](#完整配置指南)
- [仓库结构、编译与安装步骤](#仓库结构编译与安装步骤)
- [开发工具、验证记录与测试套件](#开发工具验证记录与测试套件)
- [已知限制与如实说明](#已知限制与如实说明)
- [开源许可](#开源许可)

---

## PS5 原生运动矢量与深度可视化

以下三张图片均由 `ps5-mvexport` 在实机运行过程中直接从 PS5 原生渲染缓冲读取并生成。每张图分为四个象限，每个象限分辨率为 `320 × 180`（每个像素对应导出网格的一个单元格）：

<p align="center">
  <img src="docs/images/ps5-native-mv-depth-01.png" alt="PS5 原生渲染缓冲（植被场景）：亮度缩略图、反向深度、HSV 运动矢量方向与 RG 有符号运动矢量" width="100%">
</p>

<table>
  <tr>
    <td width="50%"><img src="docs/images/ps5-native-mv-depth-02.png" alt="PS5 原生亮度、深度与运动矢量抓取图（第二帧）" width="100%"></td>
    <td width="50%"><img src="docs/images/ps5-native-mv-depth-03.png" alt="PS5 原生亮度、深度与运动矢量抓取图（第三帧）" width="100%"></td>
  </tr>
</table>

| 象限 | 对应缓冲 | 读图说明 |
|---|---|---|
| **左上** | **亮度缩略图**（超分前场景灰度） | 画面参考。对游戏超分前的线性色彩按 Rec. 709 权重求亮度，经 `L/(1+L)` 色调映射得到 |
| **右上** | **反向深度（Reversed-Z Depth）**（`R32F`，`0` = 无穷远） | 暖色表示**近处**、冷色表示**远处**、暗色表示**天空 / 无穷远**。每片树叶与枝干都有清晰独立的前后深度分层 |
| **左下** | **原生运动矢量（HSV 色轮可视化）** | 色相代表运动**方向**，亮度与饱和度代表运动**幅度**，纯黑表示静止 |
| **右下** | **原生运动矢量（有符号 RG 速度图）** | 红色通道为有符号 X 方向速度，绿色通道为有符号 Y 方向速度，中性灰表示零运动 |

### 为什么原生深度 + 逐叶级运动矢量显著优于单纯采集端光流

- **游戏引擎掌握真实几何运动。** 运动矢量直接来自引擎自身的重投影数据；而采集端光流只能靠像素差分去猜，在细碎树叶、重复纹理、纯色天空、高光反射、遮挡显现（Disocclusion）以及 HDR 噪点处极易出错。
- **原生深度明确前后遮挡关系。** 当近景树叶掠过远景广告牌时，反向深度能准确区分前后层；导出器在每个网格内取**最近深度（Closest-Depth）**采样点，使纤细的前景细节在 `320 × 180` 下采样后依然完整保留。
- **亚像素精度。** 运动矢量以 Q12.4 定点数（渲染像素 × 16）传输，深度以 `UNORM16` 传输。
- **附带完整相机元数据。** 每帧携带切镜标记（Camera Cut）、垂直视场角（Vertical FOV）与近裁面（Near Plane），直接供 DLSS-G 构造相机参数并供同步器在切镜时精准重置历史。
- **主机端开销极低。** 每次翻转仅内联一次极轻量计算着色器调度，主机端不分配额外 4K 显示缓冲，也不执行主机端插帧。

需要注意的是，原生运动矢量并不包含 **HUD** 或后处理叠加层（因为 UI 是在运动矢量生成之后绘制的）。因此 PC 端在边缘、HUD 以及两路冲突区域会将原生 MV 与 NVIDIA 光流做混合融合（详见 [混合运动融合](#4-混合运动融合auxfuseh)）。

---

## 系统架构与技术设计

```mermaid
flowchart LR
  subgraph PS5["PS5 · GTA VI · 40 FPS · 原生渲染 1984×1116"]
    G["游戏渲染管线<br/>MV RG16F · 深度 R32F · 颜色"]
    H["ps5-mvexport<br/>超分虚表槽位 13 Hook<br/>（抓取 GPU 描述符）"]
    C["mvexport.comp<br/>内联于 sceAgcDcbSetFlip<br/>320×180 最近深度 + 最远背景 + 坏矢量扫描"]
    E["VGA3 / VGA2 编码器<br/>ZigZag 差分 · LZ4 条带 · 16×9 亮度指纹 · 稀疏背景 · CRC32"]
    VO["VideoOut<br/>120 Hz HDR 输出"]
    G --> H --> C --> E
    G --> VO
  end

  VO -- "HDMI · 干净原始画面" --> CAP["Elgato 4K Pro<br/>2560×1440 @ 120 Hz<br/>P010 HDR10 PQ"]
  E -- "UDP :45941 · 网线直连" --> UDP

  subgraph PC["Windows PC · RTX 4090 · Veyra v2.2.5"]
    UDP["内嵌 AuxUdpReceiver<br/>无锁 C++ 分片重组 · CRC 校验 · VGA3/VGA2 解码"]
    CS["CaptureCardSource<br/>160×90 行序 SIMD 亮度缩略图"]
    SY["AuxGuidance + AuxLumaFingerprint<br/>Rank-ZNCC 视觉指纹 + 干净 HDMI 时序同步"]
    OF["懒执行 NVIDIA 光流（Lazy NVOF）<br/>原生引导覆盖完整时自动跳过"]
    FU["AuxFuse<br/>解析式 6-DOF 背景 + 稀疏背景 + HUD 保护"]
    EG["Veyra EnhanceGraph<br/>RTX 视频超分（SR）"]
    NR["DLSSNR<br/>神经渲染（NR）"]
    FG["DLSS 帧生成（FG）<br/>3× · 40 → 120 FPS"]
    OUT["3840×2160 @ 240 Hz<br/>VRR · HDR10 显示输出"]
    UDP --> SY
    CAP --> CS --> SY --> FU
    OF --> FU
    CS --> EG --> NR --> FG --> OUT
    FU -- "融合 MV + 反向深度" --> NR
    FU -- "融合 MV + 正向深度 + FOV + 6-DOF 相机矩阵" --> FG
  end
```

### 1. PS5 导出端（`ps5-mvexport/`）

`mvexport_mod.cpp` 是注入游戏的常驻模块，可由 `mvexport_loader.c` 手动加载，或由常驻自启程序 `ps5-mvexport-auto.c` 自动挂载。**它不在主机端执行帧生成、不申请额外 4K 显示缓冲，也不改动原生翻转帧率。** 模块仅挂载两处 Hook（基址 `0x400000`）：

1. **超分器 Apply Hook**：挂钩当前激活超分器对象的虚表槽位 13（同时识别 PSSR 与回退超分器虚表），通过无锁序列计数器安全拷贝运动矢量、深度和颜色的 32 字节 GPU 描述符，以及切镜标志和垂直 FOV。
2. **`sceAgcDcbSetFlip` GOT Hook**（`0xa3eb6c0`）：刷新 L2 缓存，在翻转命令缓冲中内联**一次计算着色器调度**，随后原封不动调用原始 `sceAgcDcbSetFlip`。

`mvexport.comp` 是 Vulkan 计算着色器（`8 × 8` 工作组，编译期转为 SPIR-V），通过原始描述符读取游戏压缩渲染目标，输出 **`320 × 180` 网格**：

| 处理步骤 | 实现细节 |
|---|---|
| 网格采样 | 每个网格约覆盖 `6 × 6` 渲染像素；单边 `≥ 4` 像素时按步长 2 采样，将整次计算压在 `0.3 ms` 以内 |
| 最近深度胜出 | 采用反向深度（值越大越近），取每个网格内**最近有效采样点**的运动矢量与亮度作为代表 |
| 哨兵值识别 | 游戏会在天空与黑边区域写入精确值 `(-10000, -10000)`，这些网格保留深度并标记为哨兵 |
| 坏矢量扫描 | NaN/Inf 或 `\|mv\| > 512 px` 的采样记为**坏采样**；网格内矢量离散超过 `256 px` 记为**不一致**；异常网格将 MV 归零但保留最近深度 |
| 单元输出 | `VGA3` 模式下每格 16 字节（`vga3_codec.h`）：主层 `int16 mvx_q4`、`int16 mvy_q4`、`uint16 depth_u16`、2-bit 标志位 + 14-bit 亮度，外加深度断层轮廓处的**稀疏第二层背景采样**（记录该格内最远背景点的 `mvx`、`mvy`、`depth` 与有效掩码，每帧最多 4,096 格） |

构建线程将下一帧的 PM4 命令流录制到 8 槽环形缓冲中；发送线程轮询 GPU 完成标记、刷新对应槽位 CPU 缓存、统计坏网格数量并设置帧级标志：

| 标志位 | 数值 | 触发条件 |
|---|---|---|
| `FLAG_CUT` | `0x01` | 游戏超分器报告发生切镜 / 历史重置 |
| `FLAG_MV_INVALID` | `0x02` | 单帧坏网格达到 **16 个及以上**。仅作用于运动矢量，深度依然有效 |
| *（爆发统计）* | — | 单帧坏网格达到 **576 个及以上**（占 `57,600` 网格的 1%），计入连续爆发统计并触发 5 帧诊断快照抓取 |

导出器每 120 帧向 `/data/ps5-framegen-logs/ps5-mvexport.txt` 写入一行运行遥测，包括游戏/导出帧率、坏网格分桶（`1–15 / 16–575 / ≥576`）、最长爆发长度、切镜次数、UDP 带宽以及编码/发送耗时。

### 2. PC 接收端（内嵌 `AuxUdpReceiver.cpp` 与可选 `pc-bridge/`）

在 **Veyra v2.2.5** 中，UDP 分片重组、整帧 CRC32 校验与 `VGA3` / `VGA2` / `VGA1` 解码已**直接内嵌进 Veyra 进程**（`src/pipeline/AuxUdpReceiver.cpp` + `src/pipeline/aux_codec/Vga2Decoder.cpp`，内置链接 LZ4）。设置 `VEYRA_AUX_UDP_BIND` 后无需再启动外部 Python 桥接进程或共享内存邮箱，接收线程将解码后的帧通过进程内无锁环形队列直接交给 `AuxGuidance`。

对于旧版 **v2.2.4 / v2.2.3** 或独立排障（`-LegacyBridge`），`pc-bridge/bridge.py receive` 依然完整保留：监听 UDP `45941`（`SO_RCVBUF = 4 MiB`），校验源 IP 与 CRC32，调用原生 C17 `vga2_decode.dll`（缺失时自动回退至支持 `VGA3`/`VGA2` 的纯 Python 解码器）解压并写入 `Local\VeyraAuxV1` 共享内存邮箱，仅依赖 Python 标准库。

### 3. 干净 HDMI 时序同步（`AuxGuidance.cpp`）

干净 HDMI 画面里**没有任何帧号标记**，因此 PC 端必须基于画面内容将每一帧采集图像与对应的 PS5 原生数据精确配对。

**采集端提取：** 补丁扩展了 `CaptureCardSource.cpp` 与 `CaptureUploadFrame.h`。对每一帧 P010 或 NV12 采集帧，Veyra 直接在可缓存系统内存拷贝上以**行序流式 SIMD 累加**（`2560 × 1440` 下走 SSE2 `_mm_sad_epu8` `16 × 16` 盒式滤波快路径，中位数约 **`0.14 ms`** / P95 **`0.19 ms`**）计算 `160 × 90` 亮度缩略图。若画面存在可选光学帧标记则优先精确配对；PS5 干净 HDMI 画面不含任何标记，Veyra v2.2.5 将 **`VGA3` 携带的 `16 × 9` 亮度指纹 Rank-ZNCC 视觉同步**（`AuxLumaFingerprint.h`，带竞争候选校验与静止画面时序保持）与下方的运动重投影残差评分协同工作。

**候选匹配：** `AuxGuidance` 维护 16 槽（覆盖 `400 ms` 窗口）邮箱数据的私有副本，并对每个候选 PS5 帧打分：

```text
R0 = mean |Y_cur − Y_prev|                              （缩略图中心区域帧间均值差）
ρ  = mean |Y_cur − warp(Y_prev, candidate MV)| / max(R0, 1e-4)
```

`ρ` 越低，说明候选 PS5 帧的原生运动矢量越能精准解释相邻两帧 HDMI 采集画面的变化。

| 机制 | 实现逻辑（对应源码） |
|---|---|
| **SEARCH → LOCKED** | 冷启动需连续 3 对匹配成功，已学到延迟后仅需 2 对；冷启门槛 `ρ ≤ 0.75` 且领先次优候选至少 `0.08`，热重锁放宽至 `ρ ≤ 0.80` / 差值 `0.05`，并在匀速运动导致相邻候选平分时以 `learnedLeadMs ± 12 ms` 紧先验打破僵局（`VGA5.7.2`） |
| **学习链路提前量（QPC 微秒）** | 桥接器与 Veyra 均使用 `QueryPerformanceCounter` 微秒时间戳（`VGM2` 的 `receivedUs` 与 `captureUs`），消除 15.6 ms 系统时钟格点量化；按流维护 `learnedLeadMs` 指数滑动平均（`α = 0.10`，限幅 `0–350 ms`），实机稳定收敛在 **`30–35 ms`** |
| **±65 ms 热重锁窗口** | 学到链路延迟后，重锁搜索仅考察距离 `learnedLeadMs` ±65 ms 内的候选帧，既快又不易误锁 |
| **静止与切镜后按 `lead` 取数** | 已知 `learnedLeadMs` 且画面静止（`R0 < 0.004`）或刚发生切镜时，直接按最接近 `learnedLeadMs` 的有效候选锚定（不污染 `learnedLeadMs`）；若画面静止而候选运动矢量中位数 `≥ 2.0` 渲染像素则自动拒绝，防止静态 2D 菜单误吃运动 3D 数据 |
| **LOCKED 锁帧与 `lag` 滞后守门** | 沿预期下一帧连续递进；偏移 `±1/±2` 帧需要**连续 3 次明确胜出**（活跃运动 `R0 ≥ 0.015`、同方向、领先 ≥ `0.15`）才移相。运动中高残差但无明确更优候选时，按 `lead` 刷新新鲜深度并回退 MV，避免无限期冻结旧深度 |
| **COAST 与低运动保持** | 画面静止（`R0 < 0.004`）或低运动噪点期（`R0 < 0.015`）平稳保持，除非出现显著反超候选 |
| **断包保深度与低余量等包** | 针对网络断流/主机暂停单独设有 **8 帧 `absentMisses` 预算**，期间保深度（`depthHoldCount`、`seed=0`），超限后退回 `SEARCH`。在 `LOCKED`/`COAST` 且 UDP 活跃（`≤ 80 ms`）时支持短暂等包（默认 `3.5 ms`，当瞬时或学习 `leadMs < 12 ms` 时自动扩至 `7.5 ms`，可用 `VEYRA_AUX_WAIT_MS` 覆写），并仅在 UDP 帧号确实推进时允许有限重试（`VGA5.7.1`/`VGA5.7.2`） |
| **切镜处理** | `FLAG_CUT` 当帧重置 FG 历史（`seed=1`），随后借助已学习的 `lead` 在 1–2 帧内快速恢复原生引导 |

Veyra 每秒输出一条 `aux-sync` 状态日志，包含小数 `leadMs`、`learnedLeadMs`、活跃运动 `leadJitterMs`、`R0`、`rhoE`、`rhoBest`、`slips`、`matched`、`mvFallback`、`depthHoldCount`、`mode` 以及 `lag` 校验计数（`checked`、`clear`、`own`、`minus1`、`minus2`、`plus1`、`plus2`）。

### 4. 混合运动融合（`AuxFuse.h`）与懒执行 NVOF

HLSL 计算着色器将 `320 × 180` 网格还原并融合为工作分辨率的运动矢量（`RG16F`）与深度（`R32F`）：

- **内部平坦区**（周围 4 格运动差异 `≤ 0.75 px` 且深度差异 `≤ 8%`）：走边缘感知**双线性插值**，平滑无块状感。
- **物体边缘、轮廓、稀疏背景（`VGA3`）与 3 × 3 离散去孤点（`AuxClean`）**：以最近网格为起点，将周围 `3 × 3` 原生网格与**解析式 6-DOF 刚体背景运动**（`VEYRA_AUX_CAMERA_FUSE`）及 **`VGA3` 稀疏第二层背景候选**（`VEYRA_AUX_SPARSE_BG`）一起纳入 **9 点 RGB 时序重投影残差**与 **5 点十字抗噪色彩匹配**（稀疏背景严格限定在目标背景象限内采样），并降低遮挡新露出区域对中心前景格的偏置。在 FG 路径后接轻量二段计算着色器 `AuxClean`（补丁 `0029` 合成 4K 总增量中位 `+0.086 ms` / P95 `+0.21 ms`），清除 1–2 像素孤点与 1 像素毛刺，**全程仅复制完整离散 `(MV, depth)` 对、绝不跨边界混合**，同时完整保留 6 × 6 前景直角。在 `hybrid` 模式下且当帧运行了 NVOF 时，仅当 NVIDIA 光流相对原生候选达到严格改善门槛才接管运动矢量，且**深度始终取自选中的原生网格**。
- **懒执行 NVOF（`VEYRA_AUX_LAZY_NVOF=1`，v2.2.5 默认开启）**：当新鲜原生引导完整覆盖当前帧（已锁定、MV 健康且无下游强制依赖原始光流）时，Veyra **跳过该帧的 NVIDIA 光流计算**，同时保持实时 HUD 与边框保护有效——单帧可节省约 **`1.5–3.2 ms`** GPU 耗时（长程实测总跳过率 **73.5–84.6%**，平稳游玩段达 **88–89%**）。遇到 MV 爆发、切镜重置或断流时立即无感唤起 NVOF 并保留上游 NVOF 校准参数。
- **双向量 HUD 矛盾保护与 `HudLock` 预涂抹修复**：仅当**选中运动与最近粗格几何运动同时**超过 `1.5 px` 且双双与静止像素亮度矛盾时，逐像素历史置信度才递增（`+0.125`）；任一向量运动 `≥ 0.25 px` 且不满足双矛盾即按 `-0.016/帧` 衰减；超过 `0.5` 判定为界面叠层并赋予**零运动 + 最近深度**，既保护真实静态 HUD 又杜绝第三人称站立主角手臂被间歇误锁 `depth = 0`。v2.2.5 补丁同时修复了上游 `HudLock` 在 `hudAllEffects` 禁用 `HudLockCompose` 时仍执行 `preFgInpaint` 导致生成帧前景人物/手持物糊块的问题。
- **MV 爆发帧兜底**：当帧带有 `FLAG_MV_INVALID` 或未通过 PC 侧健康检查（`≥ 8` 格触顶 `±32767` 或 `≥ 1%` 格超 `512 px`）时，Veyra **保留原生深度与 FOV**，仅把运动矢量切回 NVOF，并在连续 10 对干净帧后再切回原生 MV（`mv-fallback … seed=0`）。NR 路径在回退期间仍保持内部区域深度的**双线性连续性**。

**双路消费者同时驱动：** `AuxGuidance::Input` 为两条管线分别维护独立输出资源：

| 消费管线 | 运动矢量 | 深度约定 | 额外参数 |
|---|---|---|---|
| **DLSS 帧生成（FG）** | 原生与混合融合（当前帧指向前一帧 `+(prev − curr)`，工作分辨率像素单位，`mvecScale = +1.0, +1.0`） | 转换为**正向深度 Normal-Z**（`saturate((1000/999.9)·(1 − 0.1·z/near))`，`0.1–1000 m`），显式设置 `minRelativeLinearDepthObjectSeparation = 40.0f` | 外部 FOV 写入 `cameraFOV` 与投影矩阵；CPU 6-DOF 刚体背景求解器（`AuxCameraMotion`，中位约 `0.16 ms`）每帧合成互逆行主序 `ClipToPrevClip` / `PrevClipToClip`（切镜、重置或重度遮挡自动回退单位阵）；仅 `raw` 模式置位 `motionVectorsDilated` |
| **DLSSNR 神经渲染（NR）** | 原生与 NVOF 融合（无色差保护路径） | **保留原生反向深度：`1.0 = 最近`、`0.0 = 最远`**，与 Veyra 的 `DLSSNR.DepthInverted = 1` 完全匹配 | HUD 区域自动锁定静止运动 + 最近深度（`1.0`） |

两路消费者共享双缓冲上传资源 `upload[parity]`，各自追踪 GPU 读取栅栏（`readThrough[parity]`）与描述符表，确保 CPU 绝不会覆写 GPU 仍在读取的数据。渲染线程获取邮箱互斥锁采用**零超时非阻塞尝试（`try-lock`）**，**绝不阻塞等待网络**；若槽位正忙则仅该帧回退至默认光流。

---

## 有线网口传输协议（VGA3 / VGA2）与网卡调优

### 数据包格式

每个 UDP 数据报均带有固定 **60 字节包头**：由 52 字节 `META`（`!4sBBHIIIQ6HffI`）与 8 字节 `PART`（`!IHH`）组成，所有字段均为大端序（Big-Endian）：

| 偏移 | 字节 | 字段 | 说明 |
|---:|---:|---|---|
| 0 | 4 | magic | `VGA3`（默认压缩 + 亮度指纹 + 稀疏背景）；`VGA2` 为旧版压缩格式；`VGA1` 为旧版未压缩格式 |
| 4 | 1 | version | `VGA3` 为 `3`，`VGA2` 为 `2`，`VGA1` 为 `1` |
| 5 | 1 | flags | `FLAG_CUT = 0x01`，`FLAG_MV_INVALID = 0x02`，`FLAG_HAS_LUMA_FP = 0x04`（`VGA3`），`FLAG_HAS_SPARSE_BG = 0x08`（`VGA3`） |
| 6 | 2 | header length | 固定 `60` |
| 8 | 4 | stream ID | 每次启动按 TSC 随机生成 |
| 12 | 4 | frame B | 当前帧号 |
| 16 | 4 | frame A | 前一帧号（`B − 1`） |
| 20 | 8 | source time | 导出器在翻转时刻读取的单调 TSC 微秒时间戳 |
| 28 | 4 | render W, H | 游戏内部渲染分辨率（如 `1984 × 1116`） |
| 32 | 4 | display W, H | **必须与 PC 采集分辨率严格一致**，默认 `2560 × 1440` |
| 36 | 4 | grid W, H | `320 × 180` |
| 40 | 4 | near plane | `float32` 近裁面（米，默认 `0.05`） |
| 44 | 4 | vertical FOV | `float32` 垂直视场角（弧度），取自游戏，缺省回退 `1.05` |
| 48 | 4 | payload length | 编码后载荷总字节数 |
| 52 | 4 | **CRC32** | 覆盖包头 `0–51` 字节 + **完整载荷** |
| 56 | 2 | chunk index | 当前分片序号 |
| 58 | 2 | chunk count | 总分片数 |

编码后的载荷按 **1,140 字节**分片，单个 UDP 数据报最大仅 **1,200 字节**，远低于 1,500 字节标准 MTU，从根源杜绝 IP 分片。

### `VGA3` 与 `VGA2` 载荷编码

```text
VGA3 载荷 := be16 section_mask · be16 sparse_count · be32 primary_bytes
             · luma_fp[144]           ; 16×9 uint8 量化超分前亮度指纹
             · primary_strips[0..5]   ; 每条带 32 行，行内 ZigZag 差分 + LZ4 压缩
             · [sparse_bg_block]      ; 可选 LZ4 压缩块（9 × sparse_count 字节，最多 4,096 格）：
                                      ;   差分编码网格索引（u16）+ 背景 mvx/mvy/depth + 掩码

VGA2 载荷 := strip[0] … strip[5]      ; 180 行 / 每条带 32 行 = 5 个完整条带 + 1 个 20 行尾条带
strip     := be32 raw_len · be32 comp_len · data
             comp_len == 0  → data 为原始未压缩 raw_len 字节
             comp_len  > 0  → data 为 LZ4 压缩块，解压后为 raw_len 字节
raw       := 6 个字节平面 [mx_lo | mx_hi | my_lo | my_hi | d_lo | d_hi]，每平面 rows×320 字节
             VGA3 行内采用 ZigZag 差分编码；VGA2 采用 XOR 差分编码（均在行首复位）
```

解码后的单个主层网格为 6 字节 `struct.Struct("<hhH")`：

| 字段 | 类型 | 含义 |
|---|---|---|
| `mvx` | `int16` | 从帧 B 到帧 A 的运动矢量，单位为 **渲染像素 × 16**（Q12.4），+X 向右 |
| `mvy` | `int16` | 同上，+Y 向下 |
| `depth` | `uint16` | `Reversed-Z × 65535`，`0` = 无穷远 |

内嵌在 Veyra v2.2.5 中的 `Vga2Decoder.cpp` 与独立 `vga2_decode.c` 均会在调用 `LZ4_decompress_safe` 前对每个 LZ4 块执行结构合法性校验，拒绝零偏移或越界回溯偏移，并要求全部条带恰好消耗完声明的载荷长度。

| 模式（`ps5-mv-udp.txt`） | 单帧网络体积 | 40 FPS 实测带宽 |
|---|---|---|
| `vga3`（**默认推荐**） | **约 `57–82 KB`** 实测均值（含 `16×9` 亮度指纹与稀疏背景） | **约 `18–26 Mbit/s`** |
| `vga2` | **约 `45–157 KB`**（随画面复杂度变化） | **约 `14–50 Mbit/s`** |
| `vga1` / `raw320` | `345,600 B`（`320 × 180 × 6`） | 约 `110.6 Mbit/s` |
| `raw160` | `86,400 B`（`160 × 90 × 6`） | 约 `27.6 Mbit/s` |

若直接传输未下采样的原始全分辨率 `RG16F` + `R32F` 缓冲，需要约 `9.4 Gbit/s` 带宽；在 PS5 端完成最近深度下采样 + `VGA2` 条带压缩，才使得普通千兆有线网口游刃有余。

### 分片重组与共享内存邮箱参数

| 参数 | 数值 |
|---|---|
| UDP 套接字 | 端口 `45941`，`SO_RCVBUF = 4 MiB`，精确源 IP 过滤 |
| 分片重组 | 最多同时缓存 4 个未完成帧，**`50 ms` 超时**；容忍乱序与重复分片，分片内容冲突或 CRC 校验失败直接整帧丢弃 |
| 共享内存邮箱 | `Local\VeyraAuxV1.Frames`（内存映射）+ `Local\VeyraAuxV1.Lock`（互斥量） |
| 槽位布局 | **16 个槽位**，按 `frame % 16` 索引；每槽含 64 字节 `VGM2` 头（带 QPC 微秒 `receivedUs`）+ `345,600` 字节载荷（单槽 `345,664 B`），旧版 `VGM1` 自动拒绝 |
| 有效保留期 | Veyra 忽略距离 PC 写入时间（`receivedUs`）超过 **`400 ms`**（`400,000 µs`）的旧条目 |
| 生产者写入 | 在互斥锁下（5 ms 等待上限）先写载荷、再写头信息 |
| 消费者读取 | 零超时 `try-lock`，仅拷贝发生更新的槽位后立即解锁 |

### PC ↔ PS5 网线直连配置

请用网线将 PS5 网口**直连**到 PC 的独立网卡（强烈不建议走 Wi-Fi 或经由高负载交换机，抖动和丢包会显著拉高同步失败率）。

**方案 A：Windows Internet 连接共享（ICS）。** 将 PC 原本上网的网卡共享给连接 PS5 的那张有线网卡，Windows 会自动为该网口分配 `192.168.137.1/24`。在 PS5 网络设置中手动配置固定 IP，防止地址变化：

| 设备 | IP 地址 | 子网掩码 | 网关 / DNS |
|---|---|---|---|
| PC（ICS 网口） | `192.168.137.1` | `255.255.255.0` | 无需填写 |
| PS5 | `192.168.137.220` | `255.255.255.0` | `192.168.137.1` |

**方案 B：独立静态私网段。** 两端在同一个 `/24` 私网段各设静态 IP（不设网关）。以上地址仅为示例，任何私有网段均可，只要保证 `ps5-mv-udp.txt`、启动脚本 `-PeerIp` 与防火墙规则三处一致即可。

放行 Windows 防火墙入站 UDP：

```powershell
New-NetFirewallRule -DisplayName 'ps5-pc-mvfg VGA2' -Direction Inbound -Protocol UDP `
  -LocalPort 45941 -RemoteAddress 192.168.137.220 -Action Allow
```

在 PS5 创建 `/data/ps5-mv-udp.txt` 指定 PC 目标地址。该文件每秒热重载一次，修改立即生效，删除即停止发送：

```text
# /data/ps5-mv-udp.txt  ——  <PC_IPv4> <端口> [vga58|vga56|vga5|vga4|vga3|vga2|vga1|raw160] [display_w display_h]
192.168.137.1 45941 vga58
```

**两端都使用 VGA5.8 构建**时可把模式改为 `vga58`。发送上限仍为 16,384 格，UDP 节流仍为 800 Mbps。能容纳全部非天空混合格时，先保留这些格子，剩余位置按运动差分配给天空背景格。启用时，UDP 启动日志会显示 `vga58=1`。累计计数 `sky_trunc` 记录这种截断的帧数，`sparse_trunc - sky_trunc` 是退回统一排序的帧数。

旧版 PC 请沿用 `vga56`。该模式保留 VGA5.7 的统一排序，即使截断也保持逐字节一致，FrameExt 第 5 字节（从 0 计）仍为零。旧接收端会拒收带天空截断标志的 `vga58` 帧。新版 PC 在两种模式下都默认开启 FG 轮廓保护，可在启动 Veyra 前设置 `VEYRA_AUX_RIM_DILATE=0` 关闭以便对比。

`display_w display_h` 默认为 `2560 1440`，**必须与 Veyra 实际看到的采集卡分辨率一致**；否则 Veyra 会记录 `mailbox capture extent mismatch` 并忽略外部引导。

### 实测网卡大坑与根治方案：Realtek EEE 与绿色以太网

在参考测试机上，**Realtek PCIe 2.5GbE/5GbE** 网卡在默认节能驱动参数下出现了约 **1.8% 的硬件级 `ReceivedPacketErrors`**，表现为 `bridge.py` 中持续上涨的 `expired`（残缺过期 UDP 帧）。更隐蔽的是，操作系统层 `netstat` 显示 UDP 接收错误为 **0**，丢包完全发生在网卡硬件层——根因是 **节能以太网（`*EEE`）与绿色以太网（`EnableGreenEthernet`）**在 40 Hz 脉冲式发包节奏下频繁进出低功耗状态并丢弃首包。

根治命令（管理员权限 PowerShell，请将网卡名称替换为实际直连 PS5 的网卡名）：

```powershell
$nic = 'Ethernet 2'
Get-NetAdapterAdvancedProperty -Name $nic | Format-Table DisplayName, RegistryKeyword, RegistryValue
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword '*EEE'                -RegistryValue 0
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword 'EnableGreenEthernet' -RegistryValue 0
Set-NetAdapterAdvancedProperty -Name $nic -RegistryKeyword '*ReceiveBuffers'     -RegistryValue 4096

# 验证：游玩期间硬件错误与丢包计数应始终保持为 0
Get-NetAdapterStatistics -Name $nic | Format-List ReceivedUnicastPackets, ReceivedPacketErrors, ReceivedDiscardedPackets
```

**实测效果：** 硬件接收错误从 1.8% 直接清零——**累计超过 `316 万` 个数据包中 `0` 错误 / `0` 丢弃**，端到端 UDP 投递率达 **`99.99%+`**（连续运行 20 分钟以上仅 0–1 帧过期）。不同驱动版本的关键字名称可能略有差异，请先查看 `Get-NetAdapterAdvancedProperty` 列表再对应设置。

---

## 全链路延迟拆解与实机性能数据

### 参考实测硬件平台

| 环节 | 实测配置 |
|---|---|
| 主机端 | **PS5 Slim**，GTA VI **40 FPS** 模式（VI-Patch），游戏原生内部渲染 **`1984 × 1116`**，**120 Hz HDR** 输出 |
| 采集卡 | **Elgato 4K Pro**，**`2560 × 1440 @ 120 Hz`** 原生 **`P010` HDR10 PQ**，`hardwareTonemap=0` |
| 引导链路 | PC ↔ PS5 网线直连，`VGA3`（或 `VGA2`）协议，UDP 端口 `45941` |
| PC 端 | **NVIDIA GeForce RTX 4090**，显示输出 **`3840 × 2160 @ 240 Hz` VRR HDR10** |

### 分阶段耗时与延迟拆解

| 阶段 | 实测数值 | 说明 |
|---|---:|---|
| 采集画面相对 UDP 的物理提前量（`learnedLeadMs`） | **`30–35 ms`** | 约 1.2–1.5 个 40 FPS 原生帧。HDMI 采集链路比网线 UDP 晚到，因此画面到达 PC 时对应的 PS5 原生数据早已在邮箱中等候（详见下方说明） |
| 采集回调 + CPU 亮度缩略图 | **`0.55–0.97 ms`** | 其中 `16 × 16` SSE2 亮度下采样仅占 **中位数 `0.14 ms` / P95 `0.19 ms`** |
| 原生 C17 `vga2_decode.dll` UDP 解码 | **`0.13–0.23 ms`** | 单帧 LZ4 解压 + XOR 反差分总耗时 |
| RTX 视频超分辨率（`1440p → 4K` / `6K → 4K`） | **`2.5–3.8 ms`** | |
| NVIDIA 光流（`hybrid` 边缘与 HUD 兜底） | **`1.0–2.0 ms`** | |
| DLSSNR 神经渲染 | 1440p **`3.4–4.0 ms`** · 4K **`6.5–7.2 ms`** | NR 内部处理分辨率 `2560 × 1440` vs. `3840 × 2160` |
| DLSS 3× 帧生成（`40 → 120 FPS`） | **`3.1–3.8 ms`** | |
| **整帧 GPU 就绪耗时（P95）** | **`9.7–10.1 ms`**（1440p NR）· **`13.0–13.6 ms`**（6K→4K 超分 + 4K NR） | 在 40 FPS 的 **`25.0 ms`** 预算内，两套预设均可在 RTX 4090 上稳跑 3× 不降档（`fgReduced=0`） |

> [!NOTE]
> **为什么以 `learnedLeadMs` 而非 DirectShow 日志里的 `capture-driver-age` 为准？**
> DirectShow 样本时间戳是从采集图参考时钟启动点起算的，因此 `capture-driver-age` 混入了流启动时刻的固定时钟偏移，**并不代表真实采集延迟**。而 `learnedLeadMs` 是用同一台 PC、同一个单调时钟直接相减测得（采集帧到达时刻 − 匹配的 PS5 数据写入邮箱时刻），真实反映 HDMI 相对网线的物理时间差。

### 显示端扫描延迟：全屏 vs. 窗口模式

| 呈现模式 | `presentToScanoutP50` |
|---|---:|
| 窗口模式（经由 DWM 合成） | **`9–12 ms`** |
| **全屏模式**（按 **`F`** 切换） | **`0.4–0.7 ms`** |

正式游玩务必按 **`F`** 进入全屏模式。窗口模式经过桌面窗口管理器（DWM）合成会额外引入一整帧甚至更高的排队延迟。

### 实机连续游玩稳定性（Veyra v2.2.5 + `VGA3` · 99 分钟连续实测，SR + NR + 3× FG 三项同开）

| 指标 | 实测结果 |
|---|---|
| 连续游玩时长与 `[ERROR]` 次数 | **99 分钟**（`21:48` → `23:27`），**`0` 条错误** |
| PS5 端 `VGA3` 导出 | **`256,920` 帧**（40.0 FPS 满速）· 均帧 **`81.7 KB`**（轻场景约 `57 KB`）· 编码 `901 µs` / 发送 `755 µs` · `udp_err=0`、`q_drops=0` |
| PC 内嵌 C++ UDP 接收 | **`12,681,362` 包 / `167,150` 帧** · `badCrc=0`、`droppedFragments=0`、`decodeErrors=0`、`overflow=0` |
| 视觉指纹与时序同步 | `fpHits=20,451`（Rank-ZNCC 正相关中位 **`0.927`**，峰值 **`0.992`**）；`aux-sync` 校验命中率 **`91.9%`**（`32,085 / 34,913`） |
| 懒执行 NVOF（Lazy NVOF）跳过率 | 跳过 **`140,797` 帧**（全程 **`73.5%`**，平稳游玩时段 **`88–89%`**） |
| 实际提交生成帧与相机拟合 | 提交 **`325,471`** 张生成帧 + `181,397` 张真帧（`343,089 / 343,114` 有效、`invalid=0`）；6-DOF 相机拟合误差 **`0.0705 px`** |
| 全屏 40 → 120 稳态（关闭全屏 4K 实验性动态 HUD 锁定） | **`gpuReadyP95Ms = 13.54 ms`**、**`fgReduced = 0`**、提交 **`120.00 FPS`**、DXGI 上屏 **`120.0 FPS` / 真实 1% Low `115–118 FPS`** |

*（此前 v2.2.4 + `VGA2` 9 分钟实测记录：529 秒内 0 错误 / 0 花屏，`LOCKED+COAST` 76.3%，提交 26,525 张生成帧、116–120 FPS，UDP 投递率 99.99%+。）*

---

## 完整配置指南

### PS5 端配置

**1. VI-Patch 设置：** 在 `vipatch.txt` 中开启 40 FPS / 120 Hz 模式：

```ini
60 FPS=0
40 FPS=1
120 Hz=1
```

> [!NOTE]
> 实机验证开启 `No Motion Blur=1` **并不能**消除 PS5 端约 **2.3%** 比例的运动矢量异常爆发帧。这些帧会在主机端自动打上 `FLAG_MV_INVALID` 标记，PC 端通过保深度 NVOF 回退（`mvFallback`、`seed=0`）平滑接管，无需为此修改游戏内画面选项。

**2. 目标地址配置：** 按 [网线直连配置](#pc--ps5-网线直连配置) 创建 `/data/ps5-mv-udp.txt`。

**3. 注入方式：** 按 [编译步骤](#a-编译-ps5-导出端依赖-swordpdfps5-mvfg) 编译后二选一：

| Payload 文件 | 用法说明 |
|---|---|
| `ps5-mvexport.elf` | **手动注入。** 发送至主机 ELF 加载器后最多等待 120 秒监测 GTA VI（`PPSA38500`）启动，待 VI-Patch 40 FPS 标记生效后自动打上 10 处 GPU 显存 `-1 GiB` 与 `1984 × 1116` 内部渲染补丁，待超分器初始化且场景稳定后完成注入；若游戏已在运行则直接热挂载 |
| `ps5-mvexport-auto.elf` | **常驻自动启动器。** 将 `ps5-mvexport.elf` 放到 `/data/ps5-lsfg/ps5-mvexport.elf`，运行一次自启程序后即常驻后台；每次新开游戏自动向本机 `127.0.0.1:9021` ELF 加载器发送导出器并监控健康状态。**v2.1.1：** 新增 PS5 待机/休眠保护（识别 `SSTOP`/`P_STOPPED` 暂停访问并在唤醒后等待 5 秒稳定，改用 PID + Title ID 判活避免待机后 `ki_start` 偏移触发重复注入） |

**单次防连续崩溃保护与雨丝误报防护（`v2.1.1`）：** 每次注入前自启程序会写入 `/data/ps5-mvexport-guard`，待导出器回报正常运行后自动删除；若游戏异常退出，残留保护文件会让**下一次启动自动跳过一次注入**（提示 `"MVExport skipped once"`）。同时 `v2.1.1` 将 `ps5-mvexport.elf` 的整帧 `FLAG_MV_INVALID` 阈值（`bad_thresh`）从 `0.028%`（`36` 格）提高至 **`0.5%`（`480 × 270` 下 `648` 格）**，避免暴雨天零星近镜雨丝（已在 `mvexport.comp` 单格清零保护）反复将整帧与小地图踢回 PC 纯光流（真正整帧坏帧阈值 `burst_thresh` 保持 `1.0%` / `1,296` 格不变）。

| 控制文件（PS5 `/data/`） | 作用 |
|---|---|
| `/data/ps5-mv-udp.txt` | 开启/关闭 UDP 推流与切换模式（`vga58` **v2.1.0 推荐**，两端均为 VGA5.8 / `vga56` 兼容旧版 PC / `vga5` / `vga4` / `vga3` / `vga2` / `vga1` / `raw160`），每秒自动重读 |
| `/data/ps5-mv-antilag` | **v1.1.0（默认关闭）：** 创建/写入 `1` 开启 PS5 端解析式输入节拍器（`Anti-Lag v3`，改编自上游 `Swordpdf/ps5-mvfg@13e23e11`）；写入 `0`/`off` 或删除即可热关闭，无需重启游戏 |
| `/data/ps5-mv-uidesc.txt` | **v1.1.0（可选）：** 手动指定 GTA VI `3840 × 2160 RGBA8` UI 图层的 8 词十六进制 `T#` 描述符（默认按直接内存 `13,056 MiB` 分界与渲染高度自动匹配标准版 PS5 `1116p`/`1440p` 或 PS5 Pro，并带 `>50%` 非零持续 `>2 s` 自动熔断保护） |
| `/data/ps5-mv-capture` | 触发保存 5 帧诊断 `MVEX` 快照（`/data/ps5-mvexport-NN-<seq>.bin`） |
| `/data/ps5-mvexport-stop` | 干净卸载全部 Hook（SetFlip、超分器、手柄 GOT）并退出导出器 |
| `/data/ps5-mvexport-auto-stop` | 停止并解除常驻自启程序 |
| `/data/ps5-mvexport-noauto` | 临时暂停自动注入 |

PS5 端日志统一输出至 `/data/ps5-framegen-logs/`（`ps5-mvexport.txt`、`ps5-mvexport-loader.txt`、`ps5-mvexport-auto.txt`）。

### 采集卡配置（Elgato 4K Pro）

- 采集格式选择 **`2560 × 1440 @ 120 Hz`** 原生 **`P010` HDR10 PQ**，且确保 **`hardwareTonemap=0`**（`16 × 16` SSE2 亮度缩略图快路径正针对 `2560 × 1440` 优化）。
- 将 PS5 系统输出分辨率设为 **`1440p`**，避免采集卡内部做实时缩放。

> [!WARNING]
> **Elgato 4K Pro 已知的 P010 DMA 错位花屏坑：**
> 在部分输入条件下，Elgato 4K Pro 的 P010 DMA 写指针容易丢失帧边界或行宽对齐。**典型症状：** 画面出现纯绿 2×2 四分屏或高饱和紫红偏色/右侧亮绿竖条，同时 Veyra 日志里的 `content-dedup` 会从正常 40 fps **精准翻倍跳成 80 fps**（`kept=80 / repeats=40`，因为跨帧错位把原本 3 帧重复的画面撕成了 2 帧不同）。
> **已验证规避措施（建议三项全开）：**
> 1. **将 PS5 输出分辨率固定为 `1440p`**，与采集卡 1:1 点对点匹配，避免采集卡内部缩放；
> 2. **关闭 PS5 系统设置里的 VRR**；
> 3. 在 Elgato Studio / 4K Capture Utility 中将 **`Input EDID Mode` 固定为 `Internal (1440p)`**。

### Veyra（PC 端）配置

**环境变量**（使用 `scripts/Launch-Veyra-PS5-Aux.ps1` 时会自动设置）：

| 变量名 | 可选值 | 作用 |
|---|---|---|
| `VEYRA_AUX_GUIDANCE` | `1` | 外部原生引导总开关；不设置时，打完补丁的 Veyra 行为与上游完全一致 |
| `VEYRA_AUX_UDP_BIND` / `VEYRA_AUX_UDP_PEER` | `<IP>:<端口>` / `<PS5_IP>` | **v2.2.5 内嵌 C++ UDP 接收器**：设置后（如 `0.0.0.0:45941` 与 `192.168.137.220`），Veyra 在进程内直接接收并解码 `VGA5`/`VGA4`/`VGA3`/`VGA2`/`VGA1`，无需启动外部 Python 桥接器 |
| `VEYRA_AUX_UI_MASK` | `1`（默认）/ `0` | **v1.1.0**：启用 `VGA4` 携带的 PS5 原生 `960 × 540 @ 2 bpp` 精确 UI 掩膜（对强/不透明 UI `class >= 2` 首帧即锁定零运动并写入 `hudHistory = 0.625` 桥接掉帧，其余区域完整保留 v1.0.0 启发式保护；设为 `0` 强制旁路供 A/B 对比） |
| `VEYRA_AUX_MODE` | **`hybrid`**（默认）、`native`、`raw` | `hybrid`：边缘在原生 MV、NVOF 与静止候选间融合；`native`：仅在原生 MV 与静止间选择；`raw`：纯最近网格展开，不做融合。其他未识别值默认按 `hybrid` 处理 |
| `VEYRA_AUX_NR` | `1`（默认）/ `0` | 是否同步向 DLSSNR 注入原生引导；设为 `0`（或加 `-DisableNrGuidance`）仅用于 FG |
| `VEYRA_AUX_LAZY_NVOF` | `1`（默认）/ `0` | **v2.2.5**：原生引导新鲜完整时按需跳过 NVIDIA 光流计算（设为 `0` 强制每帧运行 NVOF） |
| `VEYRA_AUX_LUMA_SYNC` | `1`（默认）/ `0` | **v2.2.5**：启用 `VGA3` `16 × 9` Rank-ZNCC 视觉亮度指纹同步（设为 `0` 仅用运动残差同步） |
| `VEYRA_AUX_CAMERA_FUSE` / `VEYRA_AUX_SPARSE_BG` | `1`（默认）/ `0` | **v2.2.5**：分别控制解析式 6-DOF 刚体背景边缘融合与 `VGA3` 稀疏第二层背景融合开关 |
| `VEYRA_AUX_DUMP` | *（默认不设置）* / `<路径>` | 可选诊断配对抓取（记录 QPC 采集时间戳、`160 × 90` 缩略图与邮箱快照；硬上限 2,400 帧 / 768 MiB；未设置时零开销）；可通过 `veyra_guidance_tests.exe --replay <路径>` 离线回放验证 |
| `VEYRA_DLSSG_CAMERA_MATRICES` | `1`（默认）/ `0` | 可选 A/B 开关，控制是否向 DLSS-G 注入 CPU 6-DOF `ClipToPrevClip` / `PrevClipToClip` 相机矩阵（`0` 强制退回单位阵）；其余调试覆写：`VEYRA_DLSSG_MVEC_LEGACY=1`、`VEYRA_DLSSG_DEPTH_SEP=<浮点数>`、`VEYRA_DISABLE_CAPTURE_CORRUPTION_GATE=1` |

**Veyra 界面设置：** 选择 Elgato 采集源的 **P010** 格式，开启**自动去重（content dedup）**，将帧生成运动来源设为**光流（Optical Flow）**，选择 **DLSS 帧生成 3×** 并开启 **DLSSNR**。外部引导仅在 FG 与 NR 处于基于光流的运动模式下挂载；挂载成功后日志会打印 `aux-guidance ready for P010/NV12 capture pairs fg=… nr=…`。

> [!TIP]
> **Veyra v2.2.5 HUD 保护性能建议：** 如需保护左下角小地图，建议仅保留**局部手绘区域保护框**，并将**HUD 自动锁定**、**动态 HUD 保护**、**游戏字幕防拖影**及**剔除所有效果**保持**关闭**。开启全屏 4K 动态 HUD 检测会额外增加约 `3–5 ms` 隐性 GPU 耗时，在复杂场景叠加 SR + NR + 3× FG 时容易触发保护性 `3× → 2×` 降档。

**推荐 `qml-preferences.v1.json` 调优项**（位于 Veyra 用户数据目录，请在关闭 Veyra 后修改）：

```json
{
  "edgeAegis": false,
  "fgBorderGuard": false,
  "presentation": { "vrr": true }
}
```

> [!TIP]
> **v2.0.0（`VGA5`）边缘神盾与画面边缘修补建议：** 接入 PS5 原生 MV 与 4×4 硬件深度掩码后，建议关闭**人物边缘防重影（`edgeAegis`）**——可省下约 `165 MiB` 显存并将偶发回退帧 `gpuFlowP95Ms` 从 ~`1.14 ms` 降至 ~`0.03 ms`（整帧 `gpuReadyP95Ms` 降低约 `1.3 ms`），且画面轮廓观感无损。日常游玩同样推荐关闭**画面边缘修补（`fgBorderGuard`）**；仅在经常高速甩视角（>200 px/帧）且在意屏幕左右边缘入画撕裂时按需开启（v2.0.0 已将高速边缘修补覆盖扩至横向 **384 px** / 纵向 **240 px**）。

进入画面后按 **`F`** 切换全屏（详见 [显示端扫描延迟](#显示端扫描延迟全屏-vs-窗口模式)）。

**已验证的两套 RTX 4090 推荐预设：**

| 项目 | **预设 A：1440p NR 甜点档** | **预设 B：6K→4K 超分 + 4K NR 高画质档** |
|---|---|---|
| AI 超分辨率 | RTX VSR `1440p → 4K` | RTX VSR `6K → 4K` |
| DLSSNR 内部处理分辨率 | `2560 × 1440`（`3.4–4.0 ms`） | `3840 × 2160`（`6.5–7.2 ms`） |
| 帧生成 | DLSS 3×（`40 → 120`） | DLSS 3×（`40 → 120`），`fgReduced=0` |
| 整帧 GPU 就绪（P95） | **`9.7–10.1 ms`** | **`13.0–13.6 ms`** |
| 相对 `25.0 ms` 预算余量 | 极其充裕，全程零降档 | 在 RTX 4090 上稳定可用 |
| 适用场景 | 追求最低 GPU 耗时与最大稳态余量 | RTX 4090 上追求极致清晰度与神经渲染细节 |

---

## 仓库结构、编译与安装步骤

```text
ps5-pc-mvfg/
├── LICENSE                           GPL-3.0 协议全文（本项目按 GPL-3.0-or-later 发布）
├── THIRD_PARTY_NOTICES.md            上游作者致谢与第三方组件许可清单
├── README.md · README.zh-CN.md       中英双语说明文档
├── docs/images/                      PS5 原生运动矢量与深度四分可视化实拍图（01–03）
├── ps5-mvexport/                     ── PS5 主机端源码 ──
│   ├── mvexport_mod.cpp              游戏内模块：Hook、环形缓冲、Anti-Lag v3、VGA4/VGA3/VGA2 编码、遥测
│   ├── antilag_mv.h                  解析式输入节拍器（Anti-Lag v3，VideoOut 显示时基与双分支防气泡）
│   ├── mvexport.comp                 Vulkan 计算着色器：320×180 最近深度 + 最远背景 + 坏矢量扫描
│   ├── mvexport_ui.comp              Vulkan 计算着色器：3840×2160 UI 层 → 960×540 @ 2 bpp 精确 UI 掩膜
│   ├── mvexport_ui.h                 主机/分辨率 UI 目标选表、GPU 可读显存段检查与异常自动熔断
│   ├── vga3_codec.h                  VGA4/VGA3 ZigZag 差分 + 16×9 亮度指纹 + 稀疏背景 + LZ4 UI 掩膜编码器
│   ├── test_vga3_codec.cpp           VGA4/VGA3 编解码宿主单元测试
│   ├── test_antilag_mv.cpp           Anti-Lag v3 宿主模拟与 UBSan 测试
│   ├── mvexport_loader.c             冷启 / 热挂加载器与游戏内存补丁
│   ├── ps5-mvexport-auto.c           常驻自启程序（带单次崩溃保护）
│   ├── build_mvexport.sh             → ps5-mvexport.elf（依赖 Swordpdf/ps5-mvfg）
│   ├── build_mvexport_auto.sh        → ps5-mvexport-auto.elf
│   └── lz4.c · lz4.h                 LZ4（BSD-2-Clause，Yann Collet）
├── pc-bridge/                        ── 独立 PC 桥接器（旧版/调试）与探针 ──
│   ├── bridge.py                     UDP 接收 → 重组 → VGA3/VGA2 解码 → 共享内存邮箱
│   ├── vga2_decode.c                 原生 C17 VGA2 条带编解码器
│   ├── build_vga2_dll.ps1            → vga2_decode.dll
│   ├── test_bridge.py                Python unittest 测试套件
│   ├── bench.py · demo.py            回环基准与自研场景 WARP 演示
│   ├── owned_capture.cpp             自研 D3D11 测试渲染器
│   ├── pc_check.cpp · fsr_check.h    D3D12 引导探针与可选 FSR 中点验证
│   └── Build-Probes.ps1 · Fetch-Fsr.ps1
├── veyra-patch/                      ── Veyra-NRVideo 补丁（主推 v2.2.5 + 保留 v2.2.4 / v2.2.3）──
│   ├── veyra-v2.2.5-aux-guidance.patch   基于 Likely7/Veyra-NRVideo v2.2.5 (4be50a1) 的合并补丁
│   ├── patches-v225/0001…0043-*.patch    v2.2.5 完整 43 提交 `git am` 补丁序列（推荐）
│   ├── veyra-v2.2.4-aux-guidance.patch   上一版 v2.2.4 (d4f731f) 合并补丁
│   ├── patches-v224/0001…0015-*.patch    上一版 v2.2.4 15 提交 `git am` 补丁序列
│   ├── veyra-v2.2.3-aux-guidance.patch   旧版 v2.2.3 (a5934c8) 合并补丁
│   ├── patches/0001…0010-*.patch         旧版 v2.2.3 10 提交 `git am` 补丁序列
│   ├── build-aux.ps1                      MSVC + CMake + Ninja 构建与 v2.2.5 运行期打包脚本
│   ├── include/veyra/pipeline/AuxGuidance.h          ┐
│   ├── include/veyra/pipeline/AuxCameraMotion.h      │
│   ├── include/veyra/pipeline/AuxUdpReceiver.h       │
│   ├── include/veyra/source/CaptureCorruptionGuard.h │
│   ├── src/pipeline/AuxGuidance.cpp                  │ v2.2.5 核心新增源码的独立查阅副本
│   ├── src/pipeline/AuxCameraMotion.cpp              │ （与补丁后代码完全一致）
│   ├── src/pipeline/AuxFuse.h                        │
│   ├── src/pipeline/AuxLumaFingerprint.h             │
│   ├── src/pipeline/AuxUdpReceiver.cpp               │
│   ├── src/pipeline/aux_codec/Vga2Decoder.{h,cpp}    │
│   ├── tests/integration/GuidanceProviderTests.cpp   │
│   ├── tests/integration/AuxUdpTests.cpp             │
│   ├── tests/integration/Aux*.h                      │
│   ├── tests/unit/CaptureCorruptionTests.cpp         │
│   └── tests/unit/DlssgCameraMotionTests.cpp         ┘
└── scripts/
    └── Launch-Veyra-PS5-Aux.ps1      以 v2.2.5 内嵌 UDP（或 `-LegacyBridge`）一键启动补丁版 Veyra
```

### (a) 编译 PS5 导出端（依赖 `Swordpdf/ps5-mvfg`）

由于导出器 C 源码通过 `../ps5-mvfg/native/...` 引用上游头文件，请将 `ps5-mvfg` 克隆到**本仓库根目录内**，并按上游 `BUILD.md` 准备好工具链（运行 `toolchain/setup.sh` 并按 `toolchain/env.sh` 要求配置 `PS5SX2`）。构建脚本运行于 Linux 或 MSYS2 **CLANG64** 环境，需要 `glslangValidator` 与 `python3`：

```bash
cd ps5-pc-mvfg
git clone https://github.com/Swordpdf/ps5-mvfg.git ps5-mvfg
(cd ps5-mvfg && ./toolchain/setup.sh)            # 随后按 ps5-mvfg/BUILD.md 配置 PS5SX2

bash ps5-mvexport/build_mvexport.sh              # → ps5-mvexport/ps5-mvexport.elf
bash ps5-mvexport/build_mvexport_auto.sh         # → ps5-mvexport/ps5-mvexport-auto.elf（附 SHA256）
```

`build_mvexport.sh` 依次完成：
1. 调用 `glslangValidator -V --target-env vulkan1.1` 将 `mvexport.comp` 编译为 SPIR-V 并嵌入为 `mvexport_spv.h`；
2. 使用 `prospero-clang18` 封装器（`-march=znver2`）编译导出模块、`lz4.c` 及 `ps5-mvfg` 运行时；
3. 通过 `ps5-native-tool link` 链接预编译 `ps5vk` 静态库；
4. 用 `ps5-payload-sdk` 的 `prospero-clang` 将模块打包进加载器生成最终 ELF。

如需指向其他路径的 `ps5-mvfg`，设置环境变量 `PS5_MVFG_DIR` 即可。本脚本已在 `ps5-mvfg` 提交 `ef0ed74`（基于 `main` `fe64b09` 的 v0.9 TEST）上验证通过。

### (b) 编译 PC 桥接器与原生解码库

需要 Python 3.10+（仅用标准库）以及面向 **MinGW 目标的 Clang**（如 LLVM-MinGW 或 MSYS2 CLANG64；脚本使用了 `-static` 与 `-Wl,--exclude-all-symbols`）：

```powershell
cd pc-bridge
.\build_vga2_dll.ps1                                   # 可选：-ClangPath C:\llvm-mingw\bin\clang.exe
python -m unittest -v test_bridge                       # 协议、重组、邮箱与 VGA2 一致性测试
python -B .\bridge.py receive --bind 0.0.0.0 --peer 192.168.137.220 --port 45941
```

`bridge.py` 会自动加载同目录下的 `vga2_decode.dll`；若未编译该 DLL，则自动退回纯 Python 解码器（结果一致但稍慢）。桥接日志里显示 `decoder=native-dll` 即表示原生解码库生效。

### (c) 为 Veyra-NRVideo 应用补丁并编译

**推荐基于 Veyra v2.2.5（`4be50a1`，新增内嵌无锁 C++ UDP 接收与 `VGA3`/`VGA2` 解码器、Rank-ZNCC `16 × 9` 视觉亮度指纹同步、带 HUD/边框保护的懒执行 NVOF、解析式 6-DOF 刚体背景与稀疏背景双层边缘融合及 `AuxClean` 3 × 3 离散去孤点/双向量 HUD 保护、行序流式 SIMD 缩略图、DXGI 扫描输出周期日志，以及修复上游 `HudLock` 在 `hudAllEffects` 启用时误涂抹前景人物的 Bug）：**

```bash
git clone https://github.com/Likely7/Veyra-NRVideo.git
cd Veyra-NRVideo
git checkout -b ps5-aux-v225 v2.2.5

# 方式一：保留完整 29 个提交历史（推荐，Git Bash）
git am ../ps5-pc-mvfg/veyra-patch/patches-v225/*.patch
# 方式二：一次性应用合并补丁
git apply ../ps5-pc-mvfg/veyra-patch/veyra-v2.2.5-aux-guidance.patch
```

*（仓库中同步保留了上一版 v2.2.4 `d4f731f` 的 `patches-v224/` 与旧版 v2.2.3 `a5934c8` 的 `patches/` 序列。）*

补丁会在 Veyra 根目录新增 `build-aux.ps1`，使用 Visual Studio 2022 Build Tools 中的 **MSVC 2022（toolset 14.44）+ Windows SDK 10.0.26100 + CMake + Ninja** 构建，开启 DLSS SR/FG、DLSSNR 与 NVOF 并关闭无关流媒体模块：

```powershell
# 在打完补丁的 Veyra-NRVideo 根目录执行（v2.2.5 便携版采用根目录 Veyra.exe + app\veyra_qml_ui.exe 布局）
.\build-aux.ps1 -DepsRoot ..\veyra-deps -OfficialRoot ..\veyra-official-v2.2.5 -RuntimeDir ..\veyra-aux-runtime-v225 -Stage
```

<details>
<summary><b><code>-DepsRoot</code> 下所需的构建依赖说明</b></summary>

配置前脚本会逐项检查：Qt `6.8.3\msvc2022_64`、含 `avfilter` 的 FFmpeg 开发包、OpenSSL、NVIDIA DLSS SDK（`nvsdk_ngx_s.lib`）、NVIDIA Optical Flow SDK `5.0.7`、AMD FidelityFX SDK `2.4.0`、`nv-codec-headers-13.0`、CUDA 驱动头文件、XeSS `3.0.2`、AMF SDK `1.5.3`、vcpkg `libass`（`x64-windows-static`）以及含 DirectML 的 ONNX Runtime。上述第三方 SDK **均不包含在本仓库中**。

`-Stage` 会从你在 `-OfficialRoot` 解压的**官方** `Veyra-2.2.5-NVIDIA-win64-portable` 发布包（仅从官方 Releases 下载并核对 `SHA256SUMS.txt`）复制运行环境，并对内含 FFmpeg 及供应商运行库核对官方 SHA-256 清单。核心编译产出目标包括：`veyra_qml_ui`、`veyra_guidance_tests`、`veyra_aux_udp_tests`、`veyra_dlssg_camera_tests`、`veyra_capture_corruption_tests`、`veyra_live_timing_tests`、`veyra_repair_fg_tests`、`veyra_runtime_probe`、`veyra_dlssg_unlock_probe`、`veyra_fg_harness`、`veyra_fsr_upscale_probe`、`veyra_frame_analyzer`。

</details>

### (d) 启动运行

```powershell
.\scripts\Launch-Veyra-PS5-Aux.ps1 -RuntimeDir ..\veyra-aux-runtime-v225 -PeerIp 192.168.137.220
```

| 参数 | 默认值 | 说明 |
|---|---|---|
| `-RuntimeDir` | `$env:VEYRA_RUNTIME_DIR` | 便携运行时根目录（含 v2.2.5 / v2.2.4 的 `Veyra.exe` 或 v2.2.3 的 `veyra_qml_ui.exe`） |
| `-BindIp` / `-Port` | `0.0.0.0` / `45941` | UDP 监听地址与端口（v2.2.5 写入 `VEYRA_AUX_UDP_BIND`，`-LegacyBridge` 时传给 `bridge.py`） |
| `-PeerIp` | `192.168.137.220` | PS5 精确 IP 地址（`VEYRA_AUX_UDP_PEER`），其余来源数据报一律丢弃 |
| `-AuxMode` | `hybrid` | 设置 `VEYRA_AUX_MODE`（`hybrid` / `native` / `raw`） |
| `-DisableNrGuidance` | 关 | 开启后设置 `VEYRA_AUX_NR=0`，仅引导 FG |
| `-LegacyBridge` | 关 | 切回外部 Python `pc-bridge/bridge.py` + 共享内存邮箱模式（适用于 v2.2.4 / v2.2.3 或独立排障） |
| `-BridgeDir` / `-LogDir` | `pc-bridge/` / `logs/` | 仅在开启 `-LegacyBridge` 时使用 |

在 **v2.2.5** 默认模式下，启动脚本会自动关闭占用同一 UDP 端口的旧版 `bridge.py receive` 进程，并通过 `VEYRA_AUX_UDP_BIND` / `VEYRA_AUX_UDP_PEER` 启用 Veyra 内嵌 C++ UDP 接收器；传入 `-LegacyBridge`（或设置 `VEYRA_AUX_LEGACY_BRIDGE=1`）时则自动管理外部 `bridge.py` 进程。两种模式下**启动先后顺序均不限**。

<details>
<summary><b>常见日志排障对照表</b></summary>

| 日志关键词 | 原因与处理 |
|---|---|
| bridge：`expired=` 持续增长 | 网线链路存在底层丢包；执行 [Realtek 网卡调优](#实测网卡大坑与根治方案realtek-eee-与绿色以太网) 并检查 `Get-NetAdapterStatistics` |
| bridge：`rejected=` 持续增长 | `-PeerIp` 填错、CRC 校验失败，或两端协议版本不匹配 |
| bridge：`decoder=python` | `bridge.py` 同目录下未找到 `vga2_decode.dll` |
| Veyra：`mailbox capture extent mismatch … wire=WxH capture=WxH` | `ps5-mv-udp.txt` 的 `display_w display_h` 与采集卡实际分辨率不一致 |
| Veyra：`mailbox map failed … requiredSlots=16` | 旧版桥接器仍占着更小槽位的共享内存，重启桥接器与 Veyra 即可 |
| Veyra：`auxiliary textures unavailable; using configured optical flow` | 外部引导纹理初始化失败，Veyra 已自动回退为纯光流模式 |
| Veyra：静止画面显示 `aux-sync state=SEARCH` | 正常现象，一转动视角即自动重新锁定（详见 [已知限制](#已知限制与如实说明)） |

</details>

---

## 开发工具、验证记录与测试套件

**实际使用的构建与测试工具：**

| 工具 | 用途 |
|---|---|
| `glslangValidator` | 将 `mvexport.comp` 编译为 Vulkan 1.1 SPIR-V |
| `prospero-clang`（`ps5-payload-sdk`）与 `prospero-clang18` 封装器、`ld.lld`、`llvm-objcopy`、`ps5-native-tool` | 编译 PS5 加载器、自启程序与游戏内模块（`ps5-mvfg` 工具链） |
| Clang（MinGW 目标，`-std=c17`） | 编译 `vga2_decode.dll` |
| MSVC 2022 + Windows SDK + CMake + Ninja | 编译补丁版 `Veyra-NRVideo` 与 `veyra_guidance_tests` |
| Python 3 `unittest` | 运行 `test_bridge.py` 以及生成 SPIR-V C 头文件 |
| PowerShell | 构建、打包、网卡调优与一键启动脚本 |

**实测验证结果：**

| 测试套件 | 覆盖范围 | 结果 |
|---|---|---|
| `GuidanceProviderTests` (`veyra_guidance_tests`) | 光学标记解码、亮度缩略图（行序 SIMD 快路径与通用路径、NV12/P010、翻转步长）、`VGM2` QPC 微秒精度与 `VGM1` 拒绝、同步状态机（Rank-ZNCC 视觉亮度指纹同步 + 竞争候选/静止时序守门、锁帧/滑行/静止与切镜按 `lead` 取数、`±12 ms` 热搜破平局、低余量 `7.5 ms` UDP 等包、3 次胜出 `lag` 滞后、学习延迟、断包容错）、配对抓取与 `--replay`、`raw`/`native`/`hybrid`/稀疏背景/解析式相机融合、`VGA4` UI 掩膜、`VGA5` 4×4 深度掩码 + `VGA5.4` TAA 抖动对齐 + `VGA5.5–5.7` 稀疏色提示与高速转圈回归、`AuxClean` 3×3 离散去孤点、相机拟合生命周期、NR 反向深度与 FG 正向深度、HUD 锁存、MV 爆发保深度 | RTX 4090 上 **`340 / 340`** 通过（v2.2.5 / VGA5.7.2） |
| `AuxUdpTests` (`veyra_aux_udp_tests`) | 内嵌 C++ UDP 接收器（`AuxUdpReceiver`）与 `Vga2Decoder`（`VGA3`/`VGA2`/`VGA1` 条带解码、ZigZag/XOR 反差分、`16×9` 亮度指纹与稀疏背景解包、源 IP 过滤、CRC/坏分片、乱序重组、无锁环形队列交接） | RTX 4090 上 **`8 / 8`** 通过（v2.2.5） |
| `RepairFgTests` (`sr3-aux-protected-vga3`) | RTX 4090 实卡同时开启 SR（`1080p→4K`）+ DLSSNR + DLSS-G 3× 与 VGA3 外部引导的端到端读回及帧池租约保护验证 | **全部通过**（`sr=12 nr=12 generated=20/20`） |
| `test_vga3_codec.cpp` | PS5 `VGA3` ZigZag 差分编码、`16×9` 亮度指纹量化、稀疏背景抽样与容量边界宿主单元测试 | **全部通过** |
| `DlssgCameraMotionTests`（`veyra_dlssg_camera_tests`） | CPU 6-DOF 刚体背景求解、多假设共识与严格 >50% 多数门槛、PTX 行主序 `ClipToPrevClip` / `PrevClipToClip` 重投影一致性、216 组混合深度/遮挡/噪声压测矩阵（0 误判）、切镜/重置/退化安全回退 | **`272 / 272`** 通过 |
| `CaptureCorruptionTests`（`veyra_capture_corruption_tests`） | P010 卷绕接缝、奇数字节偏移色度噪点、归零/暗部溢出色度超色域荧光绿检测、静止画面相位基线追踪、重配暂停窗口及 BT.709/BT.2020 合法绿色零误报保护 | **`87 / 87`** 通过 |
| `pc_check.cpp` | 复用与 Veyra 补丁完全一致的 `Input`、着色器与纹理，通过真实本机回环 UDP 与 D3D12 WARP 运行 | **`15 / 15`** 采集判定通过 + **`3` 组** GPU 回读（每组 4 像素坐标校验）通过 |
| `fsr_check.h` | 真实 AMD FSR 3.1.6 插帧提供方接收 UDP 引导（RGB10/PQ 输入） | **`11` 次**调度、**`9 / 9`** PQ 中点像素校验全部命中相邻帧中点 |
| `test_bridge.py` | 60 字节帧头、CRC32、乱序/重复/冲突分片、50 ms / 4 帧重组上限、16 槽回绕、400 ms 过期窗口、`VGA2` 原生库与纯 Python 一致性 | Python `unittest` 全部通过（无本地 `.bin` 快照时自动跳过 3 项快照用例） |

> [!NOTE]
> 探针工具（`pc_check.cpp`、`fsr_check.h`、`owned_capture.cpp`、`Build-Probes.ps1`、`Fetch-Fsr.ps1`）同样会随补丁落盘至 Veyra 源码树的 `tools/aux_guidance/` 目录；`Build-Probes.ps1` 按相对路径定位 Veyra 源码，请在补丁后的 Veyra 源码树内运行。

---

## 已知限制与如实说明

- **需要已越狱的 PS5 以及对应游戏/固件版本的精确 Hook 偏移。** 当前 `mvexport_mod.cpp`、`mvexport_loader.c` 与 `ps5-mvexport-auto.c` 中的地址仅在 **GTA VI（`PPSA38500`）40 FPS / 120 Hz HDR** 环境下实机验证；其他游戏或版本需重新适配偏移。
- **干净 HDMI 同步依赖画面运动。** 在完全静止的菜单或定格画面下，图像本身无法区分相邻帧，同步会自然退回 `SEARCH`（或保持 `COAST`），一旦转动视角会在数帧内重新锁定；期间 Veyra 会自动无缝回退至内置光流。
- **约 2.3% 的 PS5 帧会出现运动矢量爆发。** 系统会通过保深度 NVOF 回退（`mvFallback`、`seed=0`）平滑兜底，期间原生深度、FOV 与 FG 历史全部保留。
- **历史稳定性记录：** 在早期 Phase 2.0 调试期间出现过 1 次 NVIDIA 驱动重置（TDR）；在后续 Phase 2.5 与 Phase 2.6 的全部实机测试中均保持 **`0` TDR**。
- **延迟数据来自单一参考测试平台。** 表中数据为 GPU/管线耗时与显示扫描排队耗时，尚未进行高速相机端到端“按键到光子（Click-to-Photon）”实测。
- **Git 仓库保持纯源码；GitHub Releases 提供可选预编译发行包。** 本 Git 仓库内**不包含**任何 Sony / NVIDIA 专有 SDK、DLL 或提交入库的 `.elf` / `.exe` 二进制文件（详见 `.gitignore`）。GitHub Releases 提供 PS5 导出端 ELF（`GPL-3.0-or-later`）、面向官方 `Veyra-2.2.5-NVIDIA-win64-portable` 的 Windows 覆盖包（`veyra_qml_ui.exe` 遵循上游 `GPL-3.0-only` 并在上游 `NOTICE.md` 第 7 条附加许可下静态链接 NVIDIA NGX SDK 桩库，附 Apache-2.0 OpenSSL 3 运行库与完整许可声明）以及完整补丁包和 `SHA256SUMS.txt`，**绝不**二次分发任何 NVIDIA DLL/模型、官方 Qt/FFmpeg 运行库或 Sony 专有文件。另请注意：`build-aux.ps1` 与预编译覆盖包关闭了杜比视界（`VEYRA_ENABLE_LIBDOVI`）、PS Remote Play、Moonlight 与 Xbox 串流源；如需恢复官方原版功能，执行 `Apply-Overlay.ps1 -Rollback` 即可一键还原。
- 本项目与 Sony Interactive Entertainment、Rockstar Games、NVIDIA、Elgato 或各上游作者均无隶属或背书关系；所有商标归其各自所有者所有，请仅在您合法拥有的硬件与软件上使用。

---

## 开源许可

`ps5-pc-mvfg` 为自由软件，基于 **GNU General Public License v3.0 或更高版本（`GPL-3.0-or-later`）** 开源发布，详见 [`LICENSE`](LICENSE)。

完整的上游归属声明与内置第三方组件许可（LZ4，`BSD-2-Clause`）见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。各上游项目继续保留其原有许可协议：[ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg)（`GPL-3.0-or-later`）与 [Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo)（`GPL-3.0`）。
