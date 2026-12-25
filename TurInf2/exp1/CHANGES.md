# 代码改动说明(NPU 频率观测)

日期: 2026-12-24

本文说明为实现「推理过程中观测 NPU 频率」对 llama.cpp 代码所做的全部改动。

---

## 1. 总览

目标:在 Hexagon HTP 后端上观测推理过程中 Q6 核心 + HMX 的频率随时间变化,以及 `pcycles/qtimer` 推导的利用率。

关键架构事实:`HAP_power_get` / `HAP_perf` 是 DSP 侧接口,采样只能在 DSP skel(`libggml-htp-vNN.so`)里做,数据经 FastRPC 回传 HLOS。

实现分两层:

1. **DSP 侧(采样)**:加了一条 1ms 低优先级采样线程,把 `core_hz / hmx_hz / pcycles / qtimer` 写进 ring buffer。
2. **HLOS 侧(回传 + 落盘)**:加 `read_freq_samples` FastRPC 方法分块拉取,落成 CSV。

另外还加了一个一次性的 `read_freq` 方法(读 7 路频率 + 错误码),用于早期探测频率可读性。

---

## 2. 改动文件清单

### 2.1 `ggml/src/ggml-hexagon/htp/htp_iface.idl`

FastRPC 接口定义,新增两个方法 + 一个结构体:

- `read_freq(...)`:一次读回 7 路频率(core/hmx/vapss/dma/hcp/streamer0/streamer1)各自的值 + 错误码,`rout` 标量。用于探测可读性。
- `struct htp_freq_chunk { uint32 n; uint32 data[3072]; }`:分块回传用的扁平数组(每样本 6 个 uint32:`qtimer_lo, qtimer_hi, pcycles_lo, pcycles_hi, core_hz, hmx_hz`)。
- `read_freq_samples(in uint32 start, in uint32 count, rout htp_freq_chunk chunk)`:分块拉取采样数据。

> 注:QAIC 不支持方法参数里的固定数组 `samples[3072]`,所以用 struct 包装(和现有 `in htp_iface_pmu_conf` 同一种模式)。

### 2.2 `ggml/src/ggml-hexagon/htp/htp-ctx.h`

- 新增 `struct htp_freq_sample { uint64 qtimer; uint64 pcycles; uint32 core_hz; uint32 hmx_hz; }`。
- 新增 `#define HTP_FREQ_SAMPLE_CAP 65536`(ring buffer 容量,约 65s@1ms)。
- `struct htp_context` 新增 5 个字段:`freq_thread / freq_stack / freq_buf / freq_written / freq_sampling`。

### 2.3 `ggml/src/ggml-hexagon/htp/main.c`

DSP 侧实现,新增:

- `htp_read_freq(type, hz)`:封装 `HAP_power_get`,返回错误码 + 频率值。
- `htp_iface_read_freq(...)`:实现 `read_freq`(读 7 路)。
- `htp_freq_thread(...)`:采样线程主体,1ms 循环读 `qtimer/pcycles/core_hz/hmx_hz` 写 ring buffer,低优先级(`main_prio + 5`)。
- `htp_iface_read_freq_samples(...)`:实现 `read_freq_samples`,先停采样线程再分块回传。
- 修改 `htp_iface_start`:分配 `freq_buf` / `freq_stack`(memalign),创建采样线程。
- 修改 `htp_iface_stop`:join 采样线程,释放 `freq_buf` / `freq_stack`。

### 2.4 `ggml/src/ggml-hexagon/ggml-hexagon.cpp`

HLOS 侧实现,新增:

- 静态变量 `opt_freq_sample`(开关)、`opt_freq_csv`(CSV 路径)、`ggml_hexagon_freq_dumped`(一次性标志)。
- 环境变量解析:`GGML_HEXAGON_FREQ_SAMPLE=1` 开启采样,`GGML_HEXAGON_FREQ_CSV=<path>` 指定输出路径(默认 `/data/local/tmp/llama.cpp/freq_samples.csv`)。
- session 启动后调 `read_freq` 打印一次 `FREQ` 行。
- `ggml_hexagon_dump_freq_csv(handle)`:分块调 `read_freq_samples`,把数据写成 CSV(列:`qtimer_us,core_hz,hmx_hz,pcycles,qtimer`)。
- 在 buffer 释放回调 `ggml_backend_hexagon_buffer_free_buffer` 里触发 CSV 落盘(保证在 `llama_free` 时执行,因为 session 析构 `release()` 在 `llama_backend_free` 前不一定被调用)。

### 2.5 `TurInf2/exp1/main.cpp`

- 末尾新增 `llama_backend_free()`,确保后端正常清理。

---

## 3. 新增的文档 / 脚本

- `TurInf2/exp1/PLAN.md`:exp1 初始实验计划。
- `TurInf2/exp1/PLAN_FREQ_SAMPLING.md`:频率-时间采样方案(路线 A/B)。
- `TurInf2/exp1/FREQ_OBSERVATION.md`:频率可读性 + 架构门槛 + 控制能力记录。
- `TurInf2/exp1/build.sh` / `run.sh`:交叉编译 + 部署运行脚本。
- `TurInf2/exp1/results/`:实验日志 + CSV(未纳入 git)。

---

## 4. 实验结论(截至 balanced 模式)

| 指标 | 值 |
|---|---|
| core 频率 | 1.5936 GHz 全程恒定 |
| hmx 频率 | 1.5744 GHz 全程恒定 |
| 模型加载段(0~2.3s) | 利用率 ~1.5% |
| 推理段(2.3~6.0s) | 利用率 ~93% |
| 整体利用率 | 58.3% |

频率恒定原因:后端 power profile 默认 `sleep_disable=TRUE` + `core_target_corner=max_corner` + HMX 全钉死。
详见 `FREQ_OBSERVATION.md` 第 4 节。
