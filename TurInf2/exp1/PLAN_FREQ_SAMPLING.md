# PLAN: 频率-时间采样(推理过程 core + HMX 频率 + 利用率观测)

日期: 2026-12-23
前置文档: [FREQ_OBSERVATION.md](./FREQ_OBSERVATION.md)(已完成的频率可读性调查)

## 1. 目标

在 llama.cpp Hexagon HTP 后端上,对推理过程做频率-时间采样,产出:

1. **Q6 核心频率**随时间变化(离散档,阶梯曲线)。
2. **HMX 频率**随时间变化(v81 上独立时钟,离散档)。
3. **利用率/空闲占比**曲线(由 `pcycles` / `qtimer` 推导,回答「NPU 有多少时间真在干活 vs 在降频/睡眠」)。

最终交付物:一份 CSV 原始数据 + 一张「频率-时间 + 利用率-时间」折线图。

## 2. 现状与复用点

| 已有设施 | 位置 | 复用方式 |
|---|---|---|
| `read_freq` FastRPC 方法 | `htp_iface.idl` + `main.c` + `ggml-hexagon.cpp` | 作为采样读取通道,直接复用/扩展 |
| 每 opbatch 计时 | `main.c` `process_opbatch`(`profile_start/stop`)+ `htp_opbatch_rsp`(`usecs`/`cycles_start`/`cycles_stop`) | 路线 B 直接在此挂采样点 |
| 周期/时间 API | `incs/HAP_perf.h`:`HAP_perf_get_pcycles`(时钟门控时停跳)、`HAP_perf_get_qtimer_count`(19.2MHz 不停跳)、`HAP_perf_qtimer_count_to_us` | 利用率信号来源 |
| power mode 投票 | `main.c` `htp_iface_start` + `GGML_HEXAGON_POWER_MODE` | 对照实验的变量 |
| 推理主循环 | `TurInf2/exp1/main.cpp`(`llama_process` 逐 token) | 时间轴锚点 |

关键架构事实(见 FREQ_OBSERVATION.md):

- `HAP_power_get` / `HAP_perf` 是 **DSP 侧** API,采样动作只能在 `htp/main.c` 里做,数据经 FastRPC 回传 HLOS。
- 当前设备 v81:core、HMX 两路频率可读(独立、离散档);总线无读回;HVX 无独立频率。
- 频率读回是**离散档**,曲线呈阶梯状,不是连续波形。

## 3. 采样内容定义

每个采样点记录以下量:

| 量 | 接口 | 含义 |
|---|---|---|
| `core_hz` | `HAP_power_get_clk_Freq` | Q6 核心当前频率(DCVS 档) |
| `hmx_hz` | `HAP_power_get_hmx_core_clk_Freq` | HMX 当前频率(独立档) |
| `pcycles` | `HAP_perf_get_pcycles` | 核心周期计数,时钟门控时停跳 |
| `qtimer` | `HAP_perf_get_qtimer_count` | 19.2MHz 全局时钟,不停跳 |
| `t_us` | `HAP_perf_qtimer_count_to_us(qtimer)` | 微秒时间戳 |

由 `pcycles` / `qtimer` 在任意窗口上推导:

```
wall_sec       = qtimer_delta / 19.2e6
avg_core_freq  = pcycles_delta / wall_sec          # 该窗口内实际平均核心频率
utilization    = avg_core_freq / core_hz           # 核心忙碌占比(0..1)
```

> 含义:`pcycles` 随时钟门控停跳、`qtimer` 不停。两者增速差 = DSP 睡了多久。
> `utilization` 低 = 该窗口内大量时间在低功耗/空闲,这是「有没有优化空间」的直接信号。
> HMX 的「忙/闲」无法由 core `pcycles` 得到,需 PMU HMX 事件(见第 8 节扩展),首版不强制。

## 4. 两条路线对比

| | 路线 B(每 opbatch 采一次) | 路线 A(1ms 级 DSP 采样线程) |
|---|---|---|
| 粒度 | 每 opbatch 1~2 个点(≈ 每个 decode token 一个点 + prompt 一个点) | 固定 1ms 一个点 |
| 分辨率 | 能看清「是否钉死 / token 间是否降档」 | 能看清 DVFS 斜坡、token 内部、空闲间隙的细部 |
| 改动量 | 小:只加 `htp_opbatch_rsp` 字段 + 挂两个采样点 | 中:加采样线程 + ring buffer + 新 IDL 拉取方法 |
| 时间轴对齐 | 天然和推理批次对齐(seq / wall-clock) | 纯 qtimer 时间轴,需另行对齐 HLOS |
| 风险 | 低 | 中(线程生命周期、buffer 容量) |

**推荐:先路线 B,端到端最快打通一张图;若分辨率不够,再升级路线 A。**

## 5. 路线 B 详细设计(推荐先做)

### 5.1 DSP 侧(`htp/main.c`)

在 `process_opbatch` 里,批首和批尾各采一次:

```c
// 批首(在 profile_start(HTP_PROF_BASIC, &batch_prof) 附近)
uint32_t f_core0 = hmx_read_clk(HAP_power_get_clk_Freq);
uint32_t f_hmx0  = hmx_read_clk(HAP_power_get_hmx_core_clk_Freq);
uint64_t pc0 = HAP_perf_get_pcycles();
uint64_t qt0 = HAP_perf_get_qtimer_count();

/* ... 执行整个 opbatch ... */

// 批尾(在 profile_stop(HTP_PROF_BASIC, &batch_prof) 附近)
uint32_t f_core1 = ...; uint32_t f_hmx1 = ...;
uint64_t pc1 = ...; uint64_t qt1 = ...;
```

把结果填入 `htp_opbatch_rsp`(结构体定义在 `htp/htp-ops.h`,HLOS/DSP 共享,加字段两侧都要重编)。

### 5.2 结构体扩展(`htp/htp-ops.h`)

```c
struct htp_opbatch_rsp {
    // ... 现有字段:seq / cycles_start / cycles_stop / status / usecs / n_traces[...]
    uint32_t core_hz_start;   uint32_t core_hz_stop;
    uint32_t hmx_hz_start;    uint32_t hmx_hz_stop;
    uint64_t pcycles_start;   uint64_t pcycles_stop;
    uint64_t qtimer_start;    uint64_t qtimer_stop;
};
```

### 5.3 HLOS 侧(`ggml-hexagon.cpp`)

opbatch 完成回读 `htp_opbatch_rsp` 的地方(现有 `ggml_hexagon_dump_batch_prof` 路径)追加:

- 用 HLOS wall-clock(`ggml_time_us`)打一个 `t_wall_us` 时间戳;
- 把 `(seq, t_wall_us, core_hz_start/stop, hmx_hz_start/stop, pcycles_start/stop, qtimer_start/stop)` 追加进一份 CSV(追加写,或内存累计后一次落盘)。

### 5.4 控制开关

新增环境变量 `GGML_HEXAGON_FREQ_SAMPLE=1`(或复用现有 `GGML_HEXAGON_PROFILE`),开启时才采样 + 落 CSV,默认关闭,不扰动正常推理。

## 6. 路线 A 详细设计(分辨率升级)

### 6.1 DSP 侧采样线程

在 `htp_iface_start` 里创建一条低优先级线程(复用现有 `qurt_thread` 机制),循环:

```c
while (!atomic_load(&ctx->killed)) {
    uint64_t qt = HAP_perf_get_qtimer_count();
    sample.freq_core = read_core_freq();
    sample.freq_hmx  = read_hmx_freq();
    sample.pcycles   = HAP_perf_get_pcycles();
    sample.qtimer    = qt;
    ringbuf_push(&ctx->freq_ring, &sample);   // 预分配,容量按最大推理时长 / 1ms 算
    HAP_timer_sleep(1000);                     // 1ms
}
```

ring buffer 放在 `htp_context` 统一块里(和 `work_queue` / `dma_queue` 一样 `memalign` 出来)。

### 6.2 IDL 拉取方法

新增 `read_freq_samples(rout uint32 n_written, rout uint32 head, rout uint32 tail)` 之类的最小接口,HLOS 定期或结束时拉取;或者把 ring buffer 映射到共享内存直接读。首版建议走 FastRPC 拉取(改动集中、不涉及 mmap 布局)。

### 6.3 注意

- `HAP_power_get` 是系统调用,有开销,采样间隔 ≥ 1ms 较安全(见 SDK `observe_frequency.md`)。
- 采样线程优先级要低于计算线程,避免扰动被观测的计算。

## 7. 数据落地(CSV)与画图

### 7.1 CSV schema

路线 B(每 opbatch 一行):

```
seq,t_wall_us,t_qtimer_us,core_hz_start,core_hz_stop,hmx_hz_start,hmx_hz_stop,pcycles_start,pcycles_stop,qtimer_start,qtimer_stop
```

路线 A(每 1ms 一行):

```
t_qtimer_us,core_hz,hmx_hz,pcycles,qtimer
```

后处理统一算出 `utilization`(见第 3 节公式)。

### 7.2 折线图

- X 轴:时间(ms)。路线 B 用 `t_wall_us`(对齐 `llama_perf` 时间线);路线 A 用 `t_qtimer_us`。
- 左 Y 轴:频率(MHz),画 `core_hz`、`hmx_hz` 两条阶梯线。
- 右 Y 轴:利用率(%),画 `utilization` 一条线。
- 可选:叠加上 `llama_process` 的 token 边界(路线 B 的 seq 天然对齐),标注 prompt 阶段 vs 逐 token 生成阶段。

> 画图时遵循 dataviz skill 的规范(配色、双轴、可读性)。

## 8. 实现步骤

1. 路线 B:扩展 `htp_opbatch_rsp`(加 8 个字段)→ `process_opbatch` 挂批首/批尾采样 → HLOS 追加 CSV + 开关变量。
2. 交叉编译(v81 skel + `libggml-hexagon.so` + demo),推到设备。
3. 跑 3 个对照 power mode(`power_saver` / `balanced` / `burst`),各采集一轮 CSV。
4. Python 脚本解析 CSV → 画折线图,核对「阶梯状频率 + 利用率」是否符合预期。
5. 若分辨率不足,升级路线 A(采样线程 + ring buffer + `read_freq_samples`)。
6. (扩展)HMX 忙/闲:复用现有 `GGML_HEXAGON_PROFILE=2` 的 PMU HMX 事件计数,与频率曲线叠图。

## 9. 风险与注意点

- **频率读回是离散档**:曲线必然阶梯状,别期望连续;阶梯的「跳变时刻」才是信息点。
- **`HAP_power_get` 开销**:路线 A 采样间隔别 <1ms,否则扰动被观测计算。
- **采样线程与计算线程优先级**:采样线程必须低优先级。
- **opbatch 与 token 的对应关系**:一个 `llama_process`(decode)通常对应 1 个 opbatch,但 prompt 阶段和融合/多 opbatch 情况要验证对齐是否一一对应。
- **CSV 落盘时机**:HLOS 侧追加写,注意 flush;避免推理热路径里同步 IO 影响计时(可先内存累计,结束一次落盘)。
- **BURST 模式默认钉死频率**:要看「变化」必须用 DCVS 开启的 power mode(balanced/power_saver),这是对照实验的前提。

## 10. 验收标准

- 设备上跑通,产出一份 CSV。
- 折线图能看到:core、HMX 两条阶梯频率线 + 利用率曲线,且时间轴与 token 生成对齐。
- 在 `power_saver` 下能观察到频率档低于 `burst`、且 token 之间/空闲期有降档或利用率下降。
- 能据此初步判断「HMX 是否大部分时间满频 / 是否存在可优化的空闲窗口」。
