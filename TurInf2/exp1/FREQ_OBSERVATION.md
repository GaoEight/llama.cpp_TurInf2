# exp1 频率观测与频率控制能力记录

日期: 2026-12-23

本文记录在 TurInf2/exp1 中,围绕「推理过程中观测 NPU 各部件频率」所做的全部调查、实测与结论。
重点回答两个问题:

1. 之前每一轮关于频率的疑惑,结论是什么(带证据)。
2. 当前实验设备(v81 / SM8845)上的频率控制到底能做到什么程度。

---

## 1. 背景与目标

目标:在 llama.cpp 的 Hexagon HTP 后端上,观测推理过程中 NPU 各部件(HMX / HVX / Q6 / 总线)的频率随时间的变化,判断是否有优化空间。

关键前提:频率 API(`HAP_power_get` / `HAP_perf` / PMU)都定义在 SDK 的 `incs/` 里,属于 **DSP 侧**接口,只能在 DSP skel 进程(`libggml-htp-vNN.so`)里调用。推理主循环跑在 HLOS 上,必须通过 FastRPC 把采样数据回传 HLOS。

---

## 2. 实验环境与设备

| 项目 | 值 |
|---|---|
| 后端 | llama.cpp `ggml/src/ggml-hexagon`(FastRPC + dspqueue) |
| 实验目录 | `TurInf2/exp1` |
| SDK | Hexagon SDK 6.4.0.1(`third-party/HexagonSDK` 软链接) |
| 设备 1(第一台) | Xiaomi 13 Ultra,SM8550,Hexagon **v73**,cDSP |
| 设备 2(当前实验机) | OnePlus 一加 Ace 6T,型号 PLR110,SoC **SM8845**,board `canoe`,Android 17,Hexagon **v81**,cDSP 域 `nsp1000` |

---

## 3. 探针实现(最小可复用的 read_freq 通道)

为实测频率可读性,在 HTP 后端加了一个 FastRPC 方法 `read_freq`,一次读回 7 路频率及其错误码。改动 3 个文件:

| 文件 | 改动 |
|---|---|
| `ggml/src/ggml-hexagon/htp/htp_iface.idl` | 新增 `read_freq(...)` 方法(7 路 `rout int32 err_*` + `rout uint32 hz_*`) |
| `ggml/src/ggml-hexagon/htp/main.c` | 新增 `htp_iface_read_freq(...)` DSP 侧实现,内部循环调 `HAP_power_get` |
| `ggml/src/ggml-hexagon/ggml-hexagon.cpp` | session 启动后调一次 `read_freq` 并打印 `FREQ` 行 |

`read_freq` 读的 7 个量(固定顺序):

```
core / hmx / vapss / dma / hcp / streamer0 / streamer1
```

这 7 个对应 `HAP_power_get` 的查询枚举(`incs/HAP_power.h:582-593`),每个返回 `(err, hz)`。
这个 `read_freq` 方法本身就是后续「频率-时间」采样(每 opbatch 或采样线程)的回传通道,不是一次性废代码。

---

## 4. 逐条回答之前的疑惑(带证据)

### 4.1 频率 API 是分档位(离散)的,不是连续波形

`HAP_power_get` 读回的是 DCVS 决策后的离散频率档,呈「阶梯状」跳变,不是连续模拟量。频率与电压在 **corner(电压角)** 层面绑定:选更高的角 = 更高电压 + 更高频率。

### 4.2 Q6 核心频率是「分档位」的

实测确认。Q6 核心频率不开放「写任意 Hz」,而是通过投电压角(corner)来选档,每个角在芯片 clock plan 里对应一个离散频率。

v73 实测到的 Q6 核心档位(8 个 power mode 各自 target corner 命中的档):

| Power Mode(角) | Q6 频率 |
|---|---|
| low_power_saver (SVS2) | 576.0 MHz |
| power_saver (SVS_PLUS) | 960.0 MHz |
| high_power_saver (NOM) | 1171.2 MHz |
| low_balanced (NOM_PLUS) | 1305.6 MHz |
| balanced (TURBO) | 1401.6 MHz |
| high_performance / burst (TURBO_PLUS / MAX) | 1478.4 MHz |

### 4.3 v73 上 HMX 频率读不到(共享时钟,无独立时钟计划)

v73 上 `HAP_power_get_hmx_core_clk_Freq` 返回 `-3`,8 个 power mode 全部一致。

`-3` 的解码来自 `incs/HAP_power.h` 的错误码枚举:

```c
typedef enum {
    HAP_POWER_ERR_UNKNOWN         = -1,
    HAP_POWER_ERR_INVALID_PARAM   = -2,
    HAP_POWER_ERR_UNSUPPORTED_API = -3
} HAP_power_error_codes;
```

即 `-3 = HAP_POWER_ERR_UNSUPPORTED_API`(API 不支持),不是「暂时没值」。

三重印证:

1. SDK 文档 `incs/HAP_power.md:81-82`:`HAP_power_hmx_payload_v2 is supported starting with v75`。
2. llama.cpp 源码 `htp/main.c:618`:`#if __HVX_ARCH__ >= 75` 才投 HMX 时钟(`HAP_power_set_HMX_v2`),`#else`(v73)只 `HAP_power_set_HMX` 上电。
3. 实测 v73 返回 `-3`。

结论:v73 上 HMX 无独立时钟,和 Q6 核心走同一时钟,「HMX 频率」这个量在 v73 上不存在独立值。

### 4.4 HMX 独立时钟的完整证据链(四条)

1. `incs/HAP_power.md:81-82`(文档明文):HMX v2 投票从 v75 起;v75+ 但无独立 HMX clock plan 的芯片,投角/频率仍返回 `AEE_EBADPARM`。
2. `incs/HAP_power.h:438-439` / `521-524`(头文件注释):「On chipsets without separate HMX clock, requests ... will return AEE_EBADPARM」。
3. llama.cpp `htp/main.c:618`(独立第三方实现的硬编码门槛):`>= v75` 才投 HMX 时钟。
4. 实测:v73 返回 `-3`,v81 返回 `err 0`(见 4.5)。

关键边界(SDK 自己写明,必须诚实区分):

- ✅ 能证明:v73 一定读不到 HMX 频率;v75 是最低门槛。
- ⚠️ 不能证明:任意 v75+ 芯片一定有独立 HMX clock plan(SDK 没列哪颗有、哪颗没有,只能买回来实测)。

### 4.5 v81 上 HMX 频率可读,且是独立时钟

当前实验机(v81 / SM8845)实测 `read_freq` 输出(burst 模式):

```
core=1862400000(err 0) hmx=1843200000(err 0) vapss=0(err -2147482251) dma=0(err -2147482251) hcp=0(err -2147482251) streamer0=0(err -3) streamer1=0(err -3)
```

结论:

- `hmx = 1843200000 (err 0)` = 1.8432 GHz,可读,且 **独立于 core**(core 1.8624 GHz)。
- 子核 vapss/dma/hcp 返回 `-2147482251`(=`0x80000575`,AEE 错误空间,来自底层 DCVS,非标准 HAP 错误码),streamer0/1 返回 `-3`(不支持)。

v81 实测 core + HMX 双档位表:

| Power Mode | Q6 core | HMX |
|---|---|---|
| low_power_saver | 576.0 MHz | 268.8 MHz |
| power_saver | 1248.0 MHz | 1036.8 MHz |
| high_power_saver | 1248.0 MHz | 1209.6 MHz |
| low_balanced | 1593.6 MHz | 1440.0 MHz |
| balanced | 1593.6 MHz | 1574.4 MHz |
| high_performance | 1862.4 MHz | 1843.2 MHz |
| sustained_high_performance | 1862.4 MHz | 1843.2 MHz |
| burst | 1862.4 MHz | 1843.2 MHz |

独立时钟的直接证据:`power_saver` 与 `high_power_saver` 两行 **core 完全一样(1248 MHz),但 HMX 一个是 1036.8、一个是 1209.6**。HMX 不跟 core 走。

### 4.6 「能投 MHz」 vs 「分档位」的关系(关键澄清)

SDK 确实有「直接投 MHz」的接口,但这和「分档位」不矛盾:

- `HAP_power_set_HMX_v2` 提供三种互斥投法(`incs/HAP_power.h:442-469`):
  1. `pick_default` — 跟随 Q6 核心时钟;
  2. `target_corner` — 按电压角投(前面档位表用的就是这条);
  3. `freq_mhz` / `floor_freq_mhz` — **直接填 MHz 数值**。

- 但「能投 MHz」≠「硬件能跑到任意连续频率」。`freq_mhz` 是**投票**,不是写时钟寄存器;底层 DCVS/MMPM 会把它解析到 clock plan 里最接近的离散档(硬件 PLL 只有有限分频点)。

- SDK 头文件对 `freq_mhz` 的原文(`incs/HAP_power.h:462-469`):
  > `Frequency request in MHz. freq_mhz requests across clients will be accumulated. For freq_mhz > 0, target_corner and pick_default should be set to 0.`
  > `floor_freq_mhz`: `Maximum between the aggregated freq_mhz and floor_freq_mhz will be considered as the final frequency request.`

- 之前那张「双档位表」只测了 `target_corner` 投票这条路径,没测 `freq_mhz` 路径,所以它只反映「角 → 档位」,不代表「只能投档位」。

- `freq_mhz` 字段**没有** `freq_match`(VAPSS/streamer 才有 AT_LEAST/AT_MOST/CLOSEST/EXACT),头文件未写明取整方式。**「投 1500 MHz 是精确落值还是就近取档」这个问题,SDK 没写死,需实测**(见第 7 节待办)。

### 4.7 SDK 里所有频率/时钟相关的架构门槛(买机器用)

| 能力 | 门槛 | 出处 |
|---|---|---|
| HMX 上电(仅开关) | Lahaina(v68)起 | `HAP_power.h:145` |
| HMX 独立时钟(投票 v2 + 读回) | **v75 起** | `HAP_power.md:81` + 实测 |
| CENG 总线独立时钟 | **v75 起**,且芯片需支持 | `HAP_power.md:83` |
| DCVS v3(core/bus 分开投票) | SM8250(v68)起 | `HAP_power.md:79` |
| Protected bus corners(>TURBO_PLUS 总线角) | **v79 起** | `HAP_dcvs.h:170` |
| DDR 性能模式 | **v79 起** | `HAP_dcvs.h:208` |
| 角内 HIGH/LOW 频率档(perf_mode) | 无显式门槛,取决于具体 clock plan | `HAP_dcvs.h:239` |
| VAPSS 拆分(DMA/HCP 独立时钟) | Hana 起 | `HAP_power.h:124` |
| CPU L3 时钟投票 | 仅部分 CDSP(SDM845/710/SM8150...) | `HAP_power.md:508` |

### 4.8 架构版本 → 芯片代际映射(SDK walkthrough 表)

来源:`utils/scripts/common_la_walkthrough.py` 的 `supported_targets`。

| Hexagon cDSP | SDK codename | 芯片代际 |
|---|---|---|
| v68 | lahaina / kodiak | 骁龙 888 |
| v69 | waipio | 骁龙 8 Gen 1 |
| v73 | kailua / netrani | 骁龙 8 Gen 2 |
| v75 | lanai | 8 Gen 3 / 8s Gen 3 这代 |
| v79 | pakala / niobe | 8 Gen 3 / 8s Gen 3 |
| v81 | seraph / molokai / kaanapali | 骁龙 8 Elite |
| v85 | (工具/rtos 已有) | 最新一代 |

> 注:v75/v79/v81 对应的具体营销型号不完全确定,SDK 只给 codename;下单前用「机型 → 平台 → cDSP 版本」再核对。

---

## 5. 当前设备(v81 / SM8845)频率控制到底能做到什么

### 5.1 可读回的频率

| 部件 | 可读? | 实测 |
|---|---|---|
| Q6 核心时钟 | ✅ | 576 ~ 1862.4 MHz,err 0 |
| HMX(矩阵/NPU)时钟 | ✅ | 268.8 ~ 1843.2 MHz,err 0,独立 |
| VAPSS / DMA / HCP | ⚠️ | 返回 `0x80000575`(权限/不支持) |
| streamer0 / streamer1 | ❌ | 返回 `-3`(不支持) |
| 总线(bus)时钟 | ❌ | 无读回接口,只有 `HAP_power_get_max_bus_bw`(能力上限,非当前值) |
| HVX | ❌ | 无独立频率(只有开/关,频率跟随核心) |

### 5.2 可投票控制的频率

| 部件 | 投票方式 | 接口 |
|---|---|---|
| Q6 核心 | 电压角(DCVS v3 core_params) | `HAP_power_set_DCVS_v3` |
| HMX | 电压角 / 直接 MHz / 跟随核心 | `HAP_power_set_HMX_v2`(`target_corner` / `freq_mhz` / `pick_default`) |
| 总线 | 电压角(DCVS v3 bus_params);>TURBO_PLUS 需 v79+ | `HAP_power_set_DCVS_v3` + `HAP_set_dcvs_v3_protected_bus_corners` |
| DDR | 性能模式(v79+) | `HAP_set_ddr_perf_mode` |
| HVX | 上电/下电(频率跟随核心) | `HAP_power_set_HVX` |

### 5.3 离散档位(clock plan)

所有投票最终都解析到离散频率档,不可能连续。

- Q6 核心实测档位(至少):576 / 1248 / 1593.6 / 1862.4 MHz。
- HMX 实测档位(至少):268.8 / 1036.8 / 1209.6 / 1440 / 1574.4 / 1843.2 MHz。
- 中间可能还有未命中的档(本次只测了 8 个 power mode 的 target corner),完整档位表更密。

### 5.4 结论一句话

在这台 v81 设备上,**能读回 Q6 核心 + HMX 两路独立频率(离散档),能投票控制 Q6 核心(角)、HMX(角/MHz/跟随)、总线(角)、DDR(性能模式)**;HVX 无独立频率,总线无读回,子核(vapss/dma/hcp/streamer)读不回。

对你最初实验目标的意义:v81 上「HMX 频率-时间」和「Q6 核心频率-时间」两条曲线都可以做;HMX 独立频率这一路在 v73 上是死路,在 v81 上是通的。

### 5.5 频率域部件地图(Core = Q6 标量核 + HVX,绑定同一时钟)

行文里「Core」指 `HAP_power_get_clk_Freq` 读回的那一路,严格说它是 **Q6 标量核(scalar core)** 的时钟,而 **HVX(向量单元)没有独立频率域,和 Q6 core 绑在同一颗钟上**。

SDK `power_interfaces.md` 第 7 节原文:HVX 只支持开关,不支持调频(频率跟随核心)。

> 用户 `总结.md` 还引了一句 Qualcomm 文档:"A DCVS_V3 configuration controls both the QDSP6 core voltage corner and the HVX clock corner — the two are programmed together by the same struct and cannot be voted independently." 即 core 与 HVX 的 corner 由同一个 struct 一起编程、无法独立投票。该句在 SDK `incs/` 里搜不到原文,来源待确认。

所以 DSP 子系统实际是**三个频率域**:

| 频率域 | 组成 | 读回 |
|---|---|---|
| 域 1 | Q6 标量核 + HVX(绑定) | ✅ `HAP_power_get_clk_Freq` |
| 域 2 | HMX 矩阵单元(v75+ 独立) | ✅ `HAP_power_get_hmx_core_clk_Freq` |
| 域 3 | 总线/DDR | ❌ 无读回,只能投票 |

这解释了 free 模式里「core 利用率 20%」:那 20% 是 Q6+HVX 的忙碌占比,它们在等 HMX 出 matmul 结果,所以大部分时间空转——HMX 和总线是另外两个独立旋钮,当时被一起压到了最低。

### 5.6 DCVS 调节粒度(约 50ms 量级)

core 的 DCVS 爬升一档约需 **50ms 量级**(用户从 free2 采样数据观察,`总结.md` 记为 ~50ms;精确的「投票→生效」延迟还需专项测量)。这远大于单个 kernel 的 ms 级执行时间,所以「逐 kernel 调频」物理上不可行,可行粒度是 per-token(~55ms)或 per-phase。

### 5.7 HMX 在 v73 上是「共用 Q6 时钟」,不是「跟随」

v73(无独立 HMX 时钟域)上,HMX 不是「有一个独立钟去跟随 Q6」,而是**根本没有独立钟,和 Q6 标量核共用同一时钟域**,所以 HMX 频率天然等于 Q6 核心频率。

证据见 4.3/4.4:SDK 只在「with separate HMX clock」时才描述「按 Q6 core 档选默认 HMX 时钟」;「without separate HMX clock」的芯片投/读 HMX 频率都被拒(`AEE_EBADPARM` / `-3`)。由「无独立 HMX 时钟」+「HMX 只能挂 Q6 这颗钟」推出,是唯一自洽解释(严格说仍是推断,SDK 无一句「v73 HMX = Q6 频率」的明文)。

---

## 6. 实测原始数据

v81 探针输出(burst):

```
ggml-hex: HTP0 FREQ core=1862400000(err 0) hmx=1843200000(err 0) vapss=0(err -2147482251) dma=0(err -2147482251) hcp=0(err -2147482251) streamer0=0(err -3) streamer1=0(err -3)
```

v73 探针输出(burst):

```
ggml-hex: HTP0 FREQ core=1478400000(err 0) hmx=0(err -3) vapss=0(err 0) dma=0(err 0) hcp=0(err 0) streamer0=0(err 0) streamer1=0(err 0)
```

错误码解码:

| 值 | 含义 |
|---|---|
| 0 | 成功 |
| -1 | `HAP_POWER_ERR_UNKNOWN` |
| -2 | `HAP_POWER_ERR_INVALID_PARAM` |
| -3 | `HAP_POWER_ERR_UNSUPPORTED_API` |
| -2147482251 (`0x80000575`) | AEE 错误空间(AEE_EOFFSET `0x80000400` + `0x175`),底层 DCVS 返回,非标准 HAP 错误码 |

---

## 7. 待办 / 下一步

1. **freq_mhz 直接投 MHz 的实测**:加一个 `vote_hmx_freq(freq_mhz)` 探针,投几个介于已知档位之间的值(如 1100 / 1500 / 1700 MHz),读回实际落点,确认是精确落值还是就近取档。这是唯一能把「能否直接投 HMX 频率」讲死的方式。
2. **频率-时间采样**:把 `read_freq` 扩展成「每 opbatch 采一次(路线 B)」或「1ms 级 DSP 采样线程(路线 A)」,产出 core + HMX 频率随时间变化 + `pcycles/qtimer` 利用率曲线。
3. **对照实验**:`power_saver` / `balanced` / `high_performance` / `burst` 几档做对照,看频率变化与性能(t/s)的权衡。

---

## 附:本次改动的代码文件

- `ggml/src/ggml-hexagon/htp/htp_iface.idl`(新增 `read_freq`)
- `ggml/src/ggml-hexagon/htp/main.c`(新增 `htp_iface_read_freq` 实现)
- `ggml/src/ggml-hexagon/ggml-hexagon.cpp`(session 启动后调 `read_freq` 并打印)
