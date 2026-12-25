# HMX 全推理空闲时间实测报告

## 1. 实验目的

测量一次完整推理过程中，HMX 从上电成功到最后一次 HMX kernel 结束的窗口内，实际执行 HMX kernel 的时间，以及其余时间的空闲占比。

本实验采用宽口径空闲定义：只要 HMX 没有执行 kernel，就计为空闲。因此，HVX 准备、DMA、VTCM 数据搬运、cache 操作、HMX 排队和加锁、FastRPC、CPU 构图、采样以及模型准备等时间均属于 idle。

实验回答的问题是：当前 llama.cpp Hexagon HTP 流水线中，HMX 的计算时间占整个推理窗口的比例是多少，主要非 HMX 时间有多大。

## 2. 实验平台与配置

- 仓库：`llama.cpp`
- 实验目录：`TurInf2/exp2`
- 设备：已通过 adb 连接的 Snapdragon Android 手机
- DSP 架构：Hexagon v81
- HTP 设备：`HTP0`
- 电源模式：`burst`
- 模型：`Llama-3.2-1B-Instruct-f16.gguf`
- 设备模型路径：`/data/local/tmp/llama.cpp/models/Llama-3.2-1B-Instruct-f16.gguf`
- 采样器：greedy
- 短文本：`Hello, my name is`
- 长文本：`TurInf2/exp2/longtest.txt`
- 计时器：DSP QTimer，19.2 MHz，单 tick 约 52.083 ns

## 3. 测量方法

### 3.1 时间边界

- 起点 `T0`：HMX `power_up` 请求成功返回后立即读取 QTimer。
- 每个 kernel 的起点 `s_i`：调用 `d->func(d->data)` 前。
- 每个 kernel 的终点 `e_i`：`d->func(d->data)` 返回后。
- 推理窗口终点 `Te`：最后一次 HMX kernel 返回时的 QTimer。

统计窗口包含上电后的模型准备时间。最后一次 HMX kernel 之后的 CPU sampler、文本输出和 context/model 释放不计入该窗口。

### 3.2 计算公式

```text
total_ticks = Te - T0
busy_ticks  = sum(e_i - s_i)
idle_ticks  = total_ticks - busy_ticks

total_us = total_ticks * 1e6 / 19.2e6
busy_us  = busy_ticks  * 1e6 / 19.2e6
idle_us  = idle_ticks  * 1e6 / 19.2e6

busy_ppm = busy_ticks / total_ticks * 1e6
idle_ppm = idle_ticks / total_ticks * 1e6
```

百分比为 PPM 除以 10000。例如，`idle_ppm=947957` 对应 `94.7957%`。

### 3.3 代码结构

实验代码集中在 `TurInf2/exp2`：

- `main.cpp`：使用 llama 公共 API 完成模型加载、prefill 和逐 token decode。
- `htp/hmx-queue.c`：在 HMX queue 的 kernel 调用边界计时并累计。
- `htp/hmx-power-hook.h`：在原生 HTP 上电路径中记录起点。
- `htp/inject.cmake`：补充原生 include 路径，并仅向副本 `main.c` 注入 power hook。
- `CMakeLists.txt`：通过 ExternalProject 构建实验版 DSP skel。
- `build.sh`：交叉编译和安装。
- `run.sh`：部署、运行、收集 DSP 日志、校验数据并生成 CSV。

原生 HTP 目录不被修改。构建时将原生 HTP 复制到 exp2 binary dir，只替换副本中的 `hmx-queue.c`。根目录仅增加一行 `add_subdirectory(TurInf2/exp2)` 作为构建入口。

### 3.4 统计实现与口径说明

busy 的累计在 `htp/hmx-queue.c` 的 `hmx_queue_process()` 中完成，每个 HMX kernel 用两次 QTimer 读数包住：

```c
start = HAP_perf_get_qtimer_count();
d->func(d->data);
stop  = HAP_perf_get_qtimer_count();
exp2_busy_ticks += stop - start;
```

`d->func` 是真正的 HMX kernel（matmul 的 `core_dot_chunk_fp16` 等），是一段同步的内联 HMX 汇编指令。因此 busy 是 worker 线程执行 HMX kernel 代码的墙钟时间，是 HMX busy 的代理量，不是 HMX 硬件 PMU 的 active cycle 比例。

`start` 之前的 `hmx_lock` 与 `htp_trace_event_start`、`stop` 之后的 `htp_trace_event_stop` 都不计入 busy。HVX 反量化、DMA、VTCM 搬运、加锁、FastRPC、CPU 构图和采样等也都落在 start/stop 之外，按宽口径计入 idle。

`T0` 记录在 `exp2_hap_power_set()` 中，即 `HAP_power_set(HMX_v2, power_up)` 成功返回后，位于模型加载/构图阶段的 HTP 初始化路径。四个计数器跨 opbatch 累加且不清零，汇总在 `hmx_queue_suspend` 时通过 `exp2_hmx_summary()` 输出，因此最后一条 summary 覆盖从上电到最后一个 HMX kernel 的完整窗口。

## 4. 数据有效性检查

每次正式测量均满足：

- 推理正常结束，存在 `EXP2_INFERENCE_END status=0`；
- HMX 调用次数大于 0；
- `overflow=0`；
- QTimer 和 busy tick 原始值被保存；
- `total = busy + idle`（微秒取整误差在允许范围内）；
- busy 和 idle 占比之和为 100%。

此外，使用原生 `GGML_HEXAGON_PROFILE=3` 的 `HMX_COMP` trace 对小样本进行了交叉检查。trace 中每次 HMX 调用的 cycle 数量与 QTimer 得到的 kernel 时间量级一致。

## 5. 实验结果

### 5.1 短文本，生成 16 tokens

三次运行均使用相同的短 prompt。

| 运行 | decoded tokens | HMX calls | total (s) | busy (ms) | idle (s) | busy 占比 | idle 占比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | 16 | 932 | 2.417282 | 2.316 | 2.414965 | 0.0958% | 99.9042% |
| 2 | 16 | 932 | 2.019730 | 2.320 | 2.017410 | 0.1148% | 99.8852% |
| 3 | 16 | 932 | 2.423359 | 2.330 | 2.421029 | 0.0961% | 99.9039% |

中位数：total 约 2.417 s，busy 约 2.320 ms，idle 占比约 99.9039%。

### 5.2 相同短文本，生成 32 tokens

| 运行 | decoded tokens | HMX calls | total (s) | busy (ms) | idle (s) | busy 占比 | idle 占比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 | 32 | 932 | 2.434303 | 2.326 | 2.431976 | 0.0955% | 99.9045% |
| 2 | 32 | 932 | 1.987165 | 2.320 | 1.984844 | 0.1167% | 99.8833% |
| 3 | 32 | 932 | 1.966042 | 2.319 | 1.963722 | 0.1179% | 99.8821% |

中位数：total 约 1.987 s，busy 约 2.320 ms，idle 占比约 99.8833%。

### 5.3 长文本，生成 16 tokens

长文本包含 1627 个 prompt tokens，成功生成 16 个 tokens。

| prompt tokens | decoded tokens | HMX calls | total (s) | busy (ms) | idle (s) | busy 占比 | idle 占比 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1627 | 16 | 43592 | 3.906070 | 203.284 | 3.702786 | 5.2043% | **94.7957%** |

原始记录：

```text
power_on_qtimer=3155463676896
last_stop_qtimer=3155538673457
busy_ticks=3903063
total_us=3906070
busy_us=203284
idle_us=3702786
busy_ppm=52043
idle_ppm=947957
calls=43592
overflow=0
```

结果文件：`results/hmx-20261225-182545.csv`。

该次运行的 llama 性能数据还显示：prompt eval 约 2432.73 tokens/s，decode 约 18.74 tokens/s。

## 6. 结果分析

### 6.1 短 prompt 下，HMX 几乎整个窗口都处于本实验定义的 idle 状态

16/32-token 短文本实验中，HMX busy 仅约 2.32 ms，而总窗口约 2 秒，idle 占比约 99.88% 到 99.90%。

这并不表示 HMX kernel 没有有效工作，而是表示 kernel 本身非常短，绝大部分窗口位于模型准备、HVX、DMA、调度、CPU 和其他非 HMX 阶段。

### 6.2 增加 decode 长度没有增加 HMX 调用

相同短 prompt 下，16 和 32-token 运行均为：

```text
calls = 932
busy  ≈ 2.32 ms
```

因此，这组配置中的 HMX 工作主要来自 prefill。后续单 token decode 没有继续增加 HMX 调用，增加的 decode 工作由其他执行单元或路径承担。

这也解释了为什么 16 和 32-token 的 busy 基本相同，而 total 和 idle 会随运行波动。

### 6.3 长 prompt 显著提高 HMX 工作量与占比

长文本将 prompt 从短文本的数个 tokens 增加到 1627 tokens 后：

- HMX calls 从 932 增加到 43592；
- busy 从约 2.32 ms 增加到 203.284 ms；
- busy 占比从约 0.1% 增加到 5.2043%；
- idle 占比从约 99.9% 降到 94.7957%。

这说明 prefill 规模是当前配置下 HMX 工作量的主要驱动因素。即使在长文本场景中，按本实验口径仍有约 94.8% 的窗口未执行 HMX kernel。

### 6.4 优化方向

数据优先指向 HMX kernel 之外的流水线，而不是单纯继续加速 HMX kernel：

- 减少模型准备阶段在上电窗口内占据的时间；
- 优化 HVX 数据准备和结果处理；
- 优化 DMA/VTCM 搬运及同步；
- 提高 HMX 与 HVX、DMA 的有效重叠；
- 检查 decode 路径没有使用 HMX 是否符合预期，以及是否存在适合 offload 到 HMX 的工作。

这些是后续实验方向，本次数据尚未分解每一类 idle 的具体贡献。

### 6.5 排除加载时间后的占比修正

上文的 busy 占比把一次性加载和构图时间也计入分母，因此数值被压低。改用 llama 侧的 `prompt eval time`（prefill）和 `eval time`（decode）作为分母，可以得到更接近推理本体的两个占比。

先说明 llama 的 `load time` 语义：它不是纯读权重时间，而是在第一次 synchronize（即 prefill 结束）时被重算为"模型加载开始到 prefill 结束"，因此包含模型加载、图构建和整个 prefill。所以不能直接"总窗口减 load time"，否则会把 prefill 一起减掉，正确做法是直接用 `prompt eval` 和 `eval` 两个独立量。

busy 全部来自 prefill 的两条证据：16 与 32-token decode 的 calls 完全相同（都是 932），busy 基本不变（约 2.32 ms）；6 次短运行的 load time 在 2146 到 2631 ms 之间波动，而 busy 恒定在 2.32 ms 附近。说明 busy 只随 prefill 变化，与加载和 decode 无关。

| run | decoded tokens | prefill (ms) | decode (ms) | HMX busy (ms) | busy/prefill | busy/(prefill+decode) |
|---|---:|---:|---:|---:|---:|---:|
| 182423 | 16 | 65.29 | 736.14 | 2.316 | 3.55% | 0.29% |
| 182429 | 16 | 68.78 | 732.45 | 2.320 | 3.37% | 0.29% |
| 182506 | 16 | 65.49 | 743.20 | 2.330 | 3.56% | 0.29% |
| 182512 | 32 | 65.61 | 1511.23 | 2.326 | 3.55% | 0.15% |
| 182519 | 32 | 63.49 | 1487.30 | 2.320 | 3.65% | 0.15% |
| 182525 | 32 | 64.93 | 1499.35 | 2.319 | 3.57% | 0.15% |
| 182545 (long) | 16 | 668.79 | 800.45 | 203.284 | 30.40% | 13.84% |

修正后的图景：

- 纯 prefill 阶段，短文本 HMX busy 约 3.5%，空转约 96.5%；长文本升到约 30.4%，空转约 69.6%。
- prefill 加 decode 阶段，短文本降到 0.15% 到 0.29%，长文本降到约 13.8%。decode 不跑 HMX，只增大分母。

短 prompt 的 prefill 中 HMX 占比低，是因为 6 个 token 的 kernel 太小，per-op 的 FastRPC、图执行、HVX 和 DMA 固定开销把 HMX 稀释掉了；长 prompt 里 matmul 变大，HMX 份额才体现出来。

### 6.6 潜在问题：加载时间进入统计窗口

本实验的 `total` 从 HMX 上电（模型加载阶段）起算，把一次性加载和构图时间全部计入 idle。在单次会话下，加载时间占窗口的绝大部分，因此 idle 占比被推到 99.9% 这个极端值。

这个口径在多轮对话或长驻 session 下会失去意义：加载时间只发生一次，会话越长被摊得越薄，同样的 HMX 利用率会得到越来越低的 idle 占比。也就是说，99.9% 不是 HMX 在推理期的真实空转率，而是"加载时间被算进去"造成的数值膨胀，不具备跨场景可比性。

更合理的口径是把 `T0` 锚在第一个 HMX kernel（或 prefill 开始），或者把加载时间单独列为一个 bucket，与推理期占比分开报告。

## 7. 实验中修正的问题

1. **副本 include 路径失效**：复制 HTP 后找不到 `ggml-common.h`，通过显式加入原生 ggml include 路径修复。
2. **DSP 摘要无法读取**：设备未输出实验使用的 `FARF(ALWAYS)` 消息，改用当前设备可传输的 `FARF(ERROR)` 通道；该日志级别不代表实验失败。
3. **实验源码未随增量构建同步**：增加 `sync-exp2` step，每次构建前执行 `copy_if_different`。
4. **比例显示精度不足**：千分比会将短任务 busy 显示为 0，改成 PPM，并保存原始 QTimer 和 tick。
5. **极小 busy 数据核查**：早期 2-token 测试出现约 19 µs busy，通过原生 cycle trace 确认其数量级合理，因此未将其误判为计时错误。

## 8. 测量限制

- busy 是 `d->func` 调用覆盖时间，不是 PMU 定义的硬件内部 active cycle 比例。
- 起点位于上电请求成功返回后，不包含 `HAP_power_set` 内部已经发生的时间。
- 总窗口包含上电后的模型准备时间，比较不同模型或模型加载方式时必须保持这一口径。
- 每个 kernel 的两次 QTimer 读取和累加存在少量观测开销。
- 16/32-token 各进行了三次短文本重复实验；长文本目前为一次成功测量，后续可增加重复运行以评估波动。
- 本次实验固定 HTP0、burst 和指定模型，结果不能直接推广到其他设备、电源模式、模型和 prompt 分布。

## 9. 复现方法

构建：

```bash
TurInf2/exp2/build.sh
```

短文本 16-token：

```bash
TurInf2/exp2/run.sh "" 16 "Hello, my name is"
```

短文本 32-token：

```bash
TurInf2/exp2/run.sh "" 32 "Hello, my name is"
```

长文本：

```bash
PROMPT=$(<TurInf2/exp2/longtest.txt)
TurInf2/exp2/run.sh "" 16 "$PROMPT"
```

每次运行输出原始应用日志、DSP 日志和一份 CSV。脚本在推理失败、摘要缺失、调用数为零或计数溢出时返回失败，不生成正常结果。

## 10. 结论

在当前 v81、burst、Llama-3.2-1B-Instruct-f16 配置下：

- 短 prompt 推理中，HMX kernel 时间只有约 2.32 ms，空闲占比约 99.9%；
- 增加单 token decode 数量没有增加 HMX 调用，HMX 工作主要来自 prefill；
- 1627-token 长 prompt 将 HMX busy 提高到 203.284 ms，但 idle 仍占 94.7957%；
- 当前主要优化空间位于 HMX kernel 之外的模型准备、HVX、DMA、同步和调度路径。

排除一次性加载时间后，按 prefill 与 decode 两个推理阶段单独看：

- 纯 prefill 阶段，短文本 HMX busy 约 3.5%，长文本约 30.4%；
- prefill 加 decode 阶段，短文本约 0.15% 到 0.29%，长文本约 13.8%；
- 上文的 99.9% 主要由"加载时间计入统计窗口"造成，不代表推理期 HMX 的真实空转率。
