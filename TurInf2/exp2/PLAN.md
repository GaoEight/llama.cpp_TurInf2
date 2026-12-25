# TurInf2/exp2: HMX 全推理空闲时间实测计划

## 1. 实验目的

测量一次完整模型推理中，HMX 从上电成功到最后一次 HMX 计算结束这段时间里，真正执行 HMX kernel 的时间占比，以及其余时间的空闲占比。

这里的“空闲”采用宽口径：只要 HMX 没有执行 kernel，就计为空闲。因此以下时间全部属于空闲：

- HVX 量化、反量化、数据准备和结果处理；
- DMA、VTCM 数据搬运、cache 操作；
- HMX 排队、lock/unlock、worker 调度；
- Android/CPU 构图、采样、FastRPC 调用和 token 之间的间隔。

实验要回答的不是“HMX kernel 内部效率”，而是“现有流水线给了 HMX 多少可压缩的非计算时间”。

## 2. 代码现状与复用点

- `ggml/src/ggml-hexagon/htp/main.c:638-677` 完成 HMX 上电。
- `ggml/src/ggml-hexagon/htp/hmx-queue.c:48-52` 中 `d->func(d->data)` 是实际 HMX kernel 执行边界；其前后已有 cycle trace。
- `HAP_perf_get_qtimer_count()` 提供 19.2 MHz、跨 DSP sleep 仍连续的统一时间轴，比 pcycles 更适合测量忙闲墙钟时间。
- `TurInf2/exp1` 已有独立 `main.cpp`、构建、安装和 adb 运行框架，可复用其 llama 公共 API 推理方式。
- 原生根目录 `CMakeLists.txt:252` 已引入 `exp1`，`exp2` 可用同样方式接入。

## 3. 总体方案

采用“独立实验程序 + DSP 源文件编译时覆盖 + HAP_power_set 编译时钩子”。新增实现全部放在 `TurInf2/exp2`，原生 llama.cpp 只增加一行 `add_subdirectory(TurInf2/exp2)`，不直接修改 Hexagon 的 C/C++ 源文件。

使用 DSP QTimer 统一计时，避免 Android wall clock 与 DSP cycle counter 跨时钟换算和变频误差。每个 HMX kernel 只在函数调用边界读取两次 QTimer，并累计 busy ticks；上电和每个 opbatch 结束只增加少量记录/日志，不启用逐事件文本日志。

### 3.1 时间与公式

- `T0`：`HAP_power_set()` 成功完成 HMX `power_up` 后立即读取的 QTimer。
- 第 i 个 HMX kernel：在进入 `d->func` 前读取 `s_i`，返回后读取 `e_i`，`busy_i = e_i - s_i`。
- `Te`：最后一次 HMX kernel 返回时的 QTimer。
- `total_ticks = Te - T0`。
- `busy_ticks = sum(e_i - s_i)`。
- `idle_ticks = total_ticks - busy_ticks`。
- `idle_ratio = idle_ticks / total_ticks`；微秒值为 `ticks * 1e6 / 19.2e6`。

这保证 HVX 准备和所有 HMX 外部等待都进入 idle。计时点放在 `hmx_lock()` 之后，HMX lock 本身按定义也计入 idle。

主统计窗口在最后一个 HMX kernel 完成时闭合，因为此刻模型在 HTP 上的计算已经完成。程序另外保留 exp1 式端到端耗时和 llama perf 输出，用于对照；最终采样、文本输出和资源释放不混入 HMX 统计窗口。

## 4. 拟新增文件

```text
TurInf2/exp2/
├── PLAN.md
├── CMakeLists.txt
├── main.cpp
├── build.sh
├── run.sh
└── htp/
    ├── hmx-queue.c
    ├── hmx-power-hook.h
    └── inject.cmake
```

实验实现采用以上目录结构；`results/` 和 `pkg-exp2/` 为本地生成内容，不纳入版本控制。

## 5. 各部分设计

### 5.1 独立推理程序 `main.cpp`

参考 `exp1/main.cpp` 自建完整推理流程：

- 使用 `llama_model_load_from_file`、`llama_init_from_model`、`llama_batch_ext`、`llama_process` 和 greedy sampler；
- 支持 `-m`、`-n`、`-ngl`、`-p`，默认 offload 到 HTP；
- prompt prefill 和逐 token decode 均纳入同一 HMX session；
- 保留生成文本、decode tokens/s 和 `llama_perf_*` 输出；
- 程序结束输出清晰的 `EXP2_INFERENCE_END` 标记，供运行脚本确认日志完整。

不依赖原生 simple 示例，也不向公共 llama API 增加实验接口。

### 5.2 HMX 队列计时 `htp/hmx-queue.c`

以当前原生 `hmx-queue.c` 为实现基线，在 exp2 内维护独立副本，保持队列、线程、futex 和 signal 行为不变，只增加：

- 全局/单 session 的 `power_on_qtimer`、`busy_ticks`、`last_stop_qtimer`、`hmx_call_count`；
- 在 `d->func(d->data)` 前后读取 QTimer 并累加；
- 收到 `HMX_QUEUE_SUSPEND` 时输出一条紧凑的累计统计；
- 统计包括原始 QTimer、`busy_ticks`、`total_us`、`busy_us`、`idle_us`、`busy_ppm`、`idle_ppm`、`calls`、`overflow`；
- 日志使用固定机器可解析前缀，例如 `EXP2_HMX_SUMMARY`，由 `run.sh` 取最后一条有效记录生成最终结果。

当前实验固定 `GGML_HEXAGON_DEVICES=HTP0`，单 HMX queue，因此首版使用文件内状态即可。若以后支持多 session，再把统计状态放入 queue 实例，避免多设备串数据。

核心计时逻辑示意：

```c
hmx_lock(q);

uint64_t start = HAP_perf_get_qtimer_count();
d->func(d->data);
uint64_t stop = HAP_perf_get_qtimer_count();

busy_ticks += stop - start;
last_stop_qtimer = stop;
hmx_call_count++;
```

### 5.3 上电时间钩子 `htp/hmx-power-hook.h`

仅通过编译器的 forced include 注入原生 `main.c`，把其中的 `HAP_power_set` 调用路由到 exp2 wrapper：

```c
int exp2_hap_power_set(void * ctx, HAP_power_request_t * request);
#define HAP_power_set exp2_hap_power_set
```

wrapper 在 `hmx-queue.c` 中实现，先调用真实 `HAP_power_set`，仅当请求类型为 `HAP_power_set_HMX_v2` 或 `HAP_power_set_HMX`、`power_up == TRUE` 且返回成功时记录 `T0`。这样测量起点与真实上电路径一致，同时无需复制 1600 行原生 `main.c`。

forced include 只应用于 DSP `main.c`，不会影响 Android 主机端或其他 backend。该钩子依赖当前 `HAP_power_set` 函数名和请求结构，构建及设备 smoke test 必须覆盖目标 DSP 架构。

### 5.4 独立构建文件 `CMakeLists.txt`

包含两部分：

- 创建并安装 `llama3-hmx-idle-demo`，链接 `llama` 和线程库，使用 C++17；
- 原生 HTP 使用 `ExternalProject_Add` 独立配置，主构建中没有可直接修改的 `ggml-htp-${DSP_VERSION}` target；
- 在 `exp2` 的 binary dir 中复制原生 HTP 源码，只将副本中的 `hmx-queue.c` 替换为实验实现；
- 为每个 DSP arch 创建 `htp-exp2-${DSP_VERSION}` ExternalProject，沿用原生 toolchain、IDL、SWIV 和安装规则；
- 通过 `CMAKE_PROJECT_INCLUDE` 仅对副本的 `main.c` 添加 `-include ${...}/hmx-power-hook.h`；
- 实验 skel 输出到 exp2 独立目录，再安装到 `pkg-exp2`，不修改原生源码目录。

源文件复制或 ExternalProject 配置失败时 CMake 直接报错，避免构建出没有统计数据的实验包。

根目录 `CMakeLists.txt` 只需在 `LLAMA_BUILD_EXAMPLES` 分支中增加：

```cmake
add_subdirectory(TurInf2/exp2)
```

### 5.5 构建与运行脚本

参考 exp1：

- `build.sh` 使用现有 Snapdragon Docker、preset 和 Hexagon SDK，独立默认 `BUILD_DIR=build-snapdragon-exp2`、`INSTALL_DIR=pkg-exp2`；
- `run.sh` 推送 `pkg-exp2` 和模型，设置 `GGML_HEXAGON_DEVICES=HTP0`，运行实验程序并保存原始日志；
- 运行后提取最后一条完整 `EXP2_HMX_SUMMARY`；
- 在 `results/` 生成原始 `.log` 和一行式 `.csv`，字段包含模型、生成 token 数、power mode、total/busy/idle us、busy/idle ratio、HMX calls 和程序结束标记；
- 若未检测到上电时间、HMX 调用或最终摘要，脚本失败，不输出伪造的 0 值结果。

首版不新增第三方依赖；CSV 汇总可用 shell/awk 完成。

## 6. 输出示例

预期机器可读摘要类似：

```text
EXP2_HMX_SUMMARY power_on_qtimer=1000000 last_stop_qtimer=25000000 busy_ticks=8064000 total_us=1250000 busy_us=420000 idle_us=830000 busy_ppm=336000 idle_ppm=664000 calls=12345 overflow=0
```

含义：从上电到 HTP 计算结束共 1.25 秒，HMX kernel 执行 0.42 秒，其余 0.83 秒均为本实验定义下的空闲。

## 7. 验证方法

1. 配置并完整构建 Snapdragon Android 与指定 HTP DSP arch，确认实际链接的是 exp2 的 `hmx-queue.c`，且实验 executable、DSP skel 和安装包均生成。
2. 在设备上用同一模型和 prompt 跑 smoke test，确认生成结果正常，日志中有非零 `hmx_call_count` 和最终 `EXP2_INFERENCE_END`。
3. 校验不变量：`total > 0`、`busy > 0`、`idle = total - busy`、`0 <= busy <= total`、两个比例之和为 1（允许显示舍入误差）。
4. 将短 prompt/短 decode 与长 decode 对比，确认累计 total、busy 和 call count 随推理增长，且摘要确实跨 opbatch 累计而非每批清零。
5. 运行一次现有 `GGML_HEXAGON_PROFILE=3` trace 小样本，抽查 HMX_COMP 区间数与 exp2 调用数一致；不要求两种计时数值完全相等，因为 trace 使用 cycles 且本身有额外开销。
6. 同一配置重复至少 3 次，报告中位数及波动范围，不只看单次比例。后续可比较 prefill 与 decode、不同 power mode，但首轮先验证口径和计数正确。

## 8. 需要讨论的统计边界

### 8.1 上电起点

当前建议把“上电开始”定义为 HMX power-up 请求成功返回后的第一条 QTimer。它不包含电源请求内部已经发生的硬件唤醒延迟。

如果必须覆盖 `HAP_power_set()` 调用本身，可以把 `T0` 移到调用前；但这样会把上电 API 的执行时间也计入 total 和 idle。

### 8.2 推理结束点

当前建议把“整个推理结束”定义为最后一次 HMX kernel 返回，即 HTP 计算结束。最后的 CPU sampler、printf、context/model free 不属于 HMX 推理窗口。

如果希望统计到最后一个 token 采样完成，则需要额外打通一次 DSP 统计读取通道，在 `main.cpp` 最后采样后主动读取 `Te`，而不是使用最后一次 HMX stop。这个方案会涉及 FastRPC IDL 和 host 侧 glue，改动更大。

### 8.3 busy 的语义

HMX busy 是 `d->func` 调用覆盖时间，也就是本实验可精确插桩的 kernel 执行窗口；不是硬件内部每个 pipeline cycle 的 PMU active ratio。

### 8.4 观测开销

单次 QTimer 读取和累加有轻微观测开销，并且调用边界外的少量计时指令会落入 idle。通过每 kernel 仅两次读取、正常关闭 verbose trace、重复测量控制扰动。

19.2 MHz QTimer 单个 tick 约 52.083 ns，使用 64 位 tick 差，不使用原生 trace 的 32 位 cycle 值做长推理累计。

### 8.5 源文件覆盖的维护成本

源文件覆盖使 exp2 与原生后端隔离，但 `hmx-queue.c` 是基于当前版本的实验副本；上游队列逻辑变化时需要同步复核。这是为了满足“不改原生代码”而接受的最小维护成本。
