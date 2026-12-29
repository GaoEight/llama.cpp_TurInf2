# TurInf2/exp3: NPU 内部多资源执行时间线实验计划

状态：讨论稿，先确认测量口径，再实现代码。

## 1. 实验目的

在一次完整的 llama.cpp Hexagon HTP 推理中，记录 CPU、DSP operator、HVX worker、HMX、DMA 和 VTCM 的关键事件，生成一张可缩放的统一时间线图，回答以下问题：

1. HMX、HVX 和 DMA 是否存在实际执行区间重叠，重叠发生在哪些 op 和 tile 上？
2. HMX 从提交到执行、从执行结束到调用者返回之间分别等待了多久，谁在等待？
3. 一个 DSP opbatch/op 内，数据准备、worker 执行、HMX 计算、DMA 同步和结果返回如何衔接？
4. CPU 构图、DSP queue 提交和 CPU 等待 DSP 响应占据多少时间？
5. 加入完整 Trace 后，原始推理流水线被扰动了多少？

最终交付物是可复查的原始事件、统一时钟下的事件表、每 op/每资源摘要，以及可加载到 Perfetto 或 Chrome Trace Viewer 的流水线图。首版目标是还原软件可见的执行和等待关系，不把软件插桩区间解释为硬件 PMU active ratio。

## 2. 测量范围与阶段划分

首版固定以下配置，先消除无关变量：

- 单设备 `HTP0`、单 session、Hexagon v81；
- 与 exp1/exp2 相同的 `Llama-3.2-1B-Instruct-f16.gguf` 和 greedy sampler；
- `GGML_HEXAGON_POWER_MODE=burst`，固定模型、prompt、生成长度和 HVX 线程配置；
- 主用例使用长 prompt 加 16-token decode，确保 prefill 中有足够 HMX/HVX/DMA 活动；短 prompt 用作对照；
- 加载、prefill、decode 和导出分别标记为 `INIT`、`PREFILL`、`DECODE`、`EXPORT`。

主分析窗口分为 `PREFILL` 和 `DECODE`，不沿用 exp2 从上电到最后一次 HMX 的单一窗口。`INIT` 仍保留在时间线中，但单独汇总，避免一次性模型加载时间稀释推理期比例。`EXPORT` 只用于数据传输，不属于推理性能窗口。

prefill/decode 与 DSP op 的关联不依赖“一次 `llama_process` 等于一个 opbatch”的假设。Host 在每次 `llama_process` 前后写入 phase 事件，opbatch 用 `batch_seq` 关联 CPU 提交、DSP batch、DSP op 和后续资源事件。

## 3. 现有代码复用点

| 资源/能力 | 现有位置 | exp3 复用方式 |
|---|---|---|
| HMX QTimer 计时 | `TurInf2/exp2/htp/hmx-queue.c:101` | 复用 `HAP_perf_get_qtimer_count()` 和 64 位 tick 差 |
| HMX submit | `ggml/src/ggml-hexagon/htp/hmx-queue.h:71` | 在 descriptor 发布处记录提交事件 |
| HMX execute | `ggml/src/ggml-hexagon/htp/hmx-queue.c:99` | 在 `d->func(d->data)` 前后记录执行区间 |
| HMX wait | `ggml/src/ggml-hexagon/htp/hmx-queue.h:109` | 在 `done` 轮询前后记录实际等待者 |
| HVX worker | `ggml/src/ggml-hexagon/htp/work-queue.c:51`、`:98` | 包住 worker 和 main thread 的 `task->func`/`func` 调用 |
| 单线程 HVX 路径 | `ggml/src/ggml-hexagon/htp/work-queue.h:25` | 覆盖 `n <= 1` 的直接调用，避免漏事件 |
| DMA submit | `ggml/src/ggml-hexagon/htp/dma-queue.h:188`、`:225` | 在真实 descriptor `dmlink` 处记录；dummy descriptor 单独标类 |
| DMA observe/wait | `ggml/src/ggml-hexagon/htp/dma-queue.h:302`、`:327` | 区分首次已完成、轮询等待和 `pop_nowait` |
| VTCM 生命周期 | `ggml/src/ggml-hexagon/htp/main.c:290`、`:306`、`:314` | 记录 acquire、release callback 和 release |
| DSP op/batch | `ggml/src/ggml-hexagon/htp/main.c:1355`、`:1414` | 在 `proc_op_req` 和 `process_opbatch` 边界记录 |
| CPU graph/RPC | `ggml/src/ggml-hexagon/ggml-hexagon.cpp:2637`、`:2703`、`:6983` | 记录 graph compute、queue write/read 和 synchronize |
| Trace 回传 | `ggml/src/ggml-hexagon/htp/htp_iface.idl` 的 `read_freq_samples` | 复用“预分配 buffer + FastRPC 分块拉取”模式 |
| 推理与运行框架 | `TurInf2/exp2/main.cpp`、`build.sh`、`run.sh` | 复用公共 llama API、独立构建目录、结束标记和原始日志归档 |

正式 Trace 运行关闭原生 `GGML_HEXAGON_PROFILE` cycle trace 和 exp1 的 1 ms 频率采样线程。两者只在独立交叉检查运行中开启，避免多个观测机制叠加扰动。

## 4. 总体设计

采用四层结构：

```text
资源插桩点
    -> 无锁 per-lane 事件写入
    -> 推理结束后冻结并分块导出
    -> Host 合并、校钟、校验
    -> events.csv + summary.csv + trace.json
```

核心原则：

- DSP 内所有事件只使用 QTimer，不混用 pcycles；
- 热路径只读时钟、写固定字段和递增索引，不打印日志、不写文件、不动态分配；
- 每个 DSP 执行线程/HMX queue/DSP main 使用独立 lane，正常写路径不加全局锁；
- buffer 满后停止写入并累计 `dropped`，不覆盖旧事件；任何 drop 都使正式时间线无效；
- `op_id` 和 `task_id` 在提交点写入内部 descriptor 并随任务传递，不靠时间戳猜测归属；
- Host 和 DSP 分别保存原始时钟，只有离线分析阶段进行时钟映射；
- 先验证事件完整性和不变量，再解释并行、等待和瓶颈。

## 5. 事件模型与元数据

### 5.1 固定事件结构

首版采用 24 字节事件：

```c
struct trace_event {
    uint64_t timestamp;
    uint32_t op_id;
    uint32_t tile_id;
    uint16_t resource_id;
    uint16_t event_type;
    uint32_t task_id;
};
```

约束：

- DSP 的 `timestamp` 是 QTimer tick；CPU 的 `timestamp` 是 `CLOCK_MONOTONIC_RAW` 纳秒，文件头明确 `clock_id`；
- `resource_id` 同时编码资源类型和实例，例如 `DSP_MAIN`、`HVX0..HVXn`、`HMX0`、`DMA0..DMAn`、`VTCM0`、`CPU0`；
- `event_type` 区分 `SUBMIT`、`BEGIN`、`END`、`WAIT_BEGIN`、`WAIT_END`、`DONE_OBSERVED`、`RELEASE_REQUEST`、`NOWAIT_RETIRE` 等；
- `op_id` 是 run 内唯一 ID，另存 `op_id -> batch_seq/op_index/opcode/phase` 元数据；
- `task_id` 是资源任务在 run 内的唯一 ID，submit、execute、wait 和 completion observation 通过它配对；
- `tile_id` 优先使用 HMX job/tile 或 DMA descriptor 索引；无法获得时使用 `UINT32_MAX`，不填造出来的 0；
- 对 `op_id`、`task_id` 的 32 位回绕做显式检查；文件包含格式版本、事件大小、QTimer 频率和配置哈希。

### 5.2 每 op 元数据

事件结构保持固定大小，op 名称和批次信息放入独立元数据表：

```text
op_id,batch_seq,op_index,opcode,phase,n_threads,status
```

Host phase 事件与 CPU `batch_seq` 提交事件用于确定 phase。DSP 只保存 `op_id` 和 `batch_seq` 的映射，不在 worker 热路径复制字符串或 tensor 名称。

### 5.3 预分配与容量

- 初始建议总容量为 1,048,576 条事件，约 24 MiB，实际值由 smoke test 的事件数再调整；
- 按 lane 预分配切片，每 lane 保存 `capacity/written/dropped`；容量和切片布局写入文件头；
- 不为“保存完整运行”而在热路径扩容；
- 长 prompt 首先做容量标定，正式运行的容量应覆盖已观察事件数并留有余量；
- 导出前停止记录，确认 Host 已 `flush_sync`，DSP queue 和 worker 已静止，再分块读取；
- `htp_iface_stop` 前完成导出，避免 `main.c:827` 释放 `htp_context` 后访问 Trace buffer。

## 6. 各资源插桩与语义

### 6.1 HMX

记录三类区间：

1. `SUBMIT`：确认 queue 可写后、descriptor 对 consumer 可见之前的时间点；
2. `EXEC_BEGIN/EXEC_END`：`hmx_lock()` 后 `d->func(d->data)` 的调用边界；
3. `WAIT_BEGIN/WAIT_END`：调用者发现 descriptor 未完成并进入轮询，到轮询返回的边界，等待事件记在真实等待者所在 lane。

派生量：

```text
hmx_queue_delay = exec_begin - submit
hmx_exec_span   = exec_end - exec_begin
hmx_caller_wait = wait_end - wait_begin
hmx_post_completion_wait = max(0, wait_end - exec_end)
```

`hmx_exec_span` 是 HMX 计算代码的墙钟执行区间，与 exp2 busy 口径一致，但不是 HMX PMU active。`hmx_caller_wait` 可以包含 HMX 已结束但调用者尚未观察到 `done` 的时间，不能全部算作 HMX busy。queue 信号 `WAKEUP/SUSPEND/KILL` 与真实 kernel 分开记录或过滤。

### 6.2 HVX worker

在以下三处使用同一 task ID：

- `work_queue_run_async()` 在 `seqn` 发布前记录 submit，再发布 task；
- worker thread 调用 `task->func(n, i, task->data)` 前后；
- main thread 调用 `func(n, 0, data)` 前后；
- `work_queue_run()` 的 `n <= 1` 直接执行路径也必须覆盖。

每个 worker 得到 `worker_span = end - begin`。该区间可能同时包含 HVX 指令、Q6 标量代码、DMA submit/wait 和 HMX wait，因此名称使用 `HVX_WORKER_SPAN`，不直接命名为硬件 `HVX_BUSY`。

分别计算：

```text
hvx_thread_sum = sum(worker_span_i)
hvx_union      = union(worker_span_i)
hvx_parallelism = hvx_thread_sum / hvx_union
```

`hvx_thread_sum` 会随线程数增加，`hvx_union` 才表示所有线程实际覆盖的墙钟区间。全局资源汇总和每 task 汇总都保存这两个原始量。

### 6.3 DMA

`dma_ring_push_single_1d/2d()` 在真实 descriptor 链接时记录 `SUBMIT`。`size == 0` 或 `nrows == 0` 的 dummy descriptor 单独标记，不计入真实搬运量。

完成语义分三种：

- `dma_ring_pop()` 首次检查时已经 `done`：记录 `DONE_OBSERVED`，实际完成时间早于或等于观察点；
- 首次检查未完成：记录 `WAIT_BEGIN`，观察到 `done` 后记录 `WAIT_END/DONE_OBSERVED`，实际完成位于两次观察之间；
- `dma_ring_pop_nowait()`：只记录 `NOWAIT_RETIRE`，不生成完成事件，也不假设搬运已完成。

首版只报告：

```text
dma_submit_to_observed = done_observed - submit
dma_wait_span          = wait_end - wait_begin       # 仅实际发生等待时
```

`dma_submit_to_observed` 是完成时间上界对应的间隔，可能包含完成后的延迟，不能命名为 `DMA_BUSY`。首版不在每次 `dmpoll()` 中写事件；如果后续必须缩小完成时间区间，再单独评估“记录最后一次未完成轮询时间”的扰动。

### 6.4 VTCM

记录 session 级 `vtcm_alloc/free` 和推理期资源生命周期：

- `ACQUIRE_BEGIN/ACQUIRE_END`：包住 `HAP_compute_res_acquire_cached()`；
- `RELEASE_REQUEST`：`vtcm_release_callback()` 被调用的时刻；
- `RELEASE_BEGIN/RELEASE_END`：包住 `HAP_compute_res_release_cached()`；
- `vtcm_valid` 覆盖区间作为 VTCM 资源持有 lane。

`vtcm_seq_alloc()` 和 `VTCM_LAYOUT_ALLOC` 主要是静态 scratch 布局/指针推进，没有一一对应的运行时释放。首版不把它们包装成虚假的 buffer acquire/release，也不据此计算 VTCM busy。具体 double buffer/tile 的依赖先通过 `op_id + task_id + tile_id` 展示，后续确有需要时再对 matmul pipeline 的显式 buffer slot 做专项插桩。

### 6.5 DSP operator 和 opbatch

- `BATCH_BEGIN/BATCH_END`：包住 `process_opbatch()` 的主要执行区间；
- `OP_BEGIN/OP_END`：包住 `proc_op_req()`，包含 tensor 准备、cache 处理、barrier 和 `execute_op()`；
- `EXEC_BEGIN/EXEC_END`：包住 `execute_op()`，用于区分 op 前置准备和实际算子调用；
- 每个 op 记录 `batch_seq`、批内 `op_index`、`opcode` 和最终 `status`。

这样既能显示 DSP 算子边界，也能解释 HVX/HMX/DMA 事件属于哪个 op。DSP main 上相邻 op 的间隙单独保留，不用所有资源时长的总和去填补。

### 6.6 CPU graph、RPC 与 synchronize

Host 侧记录：

- `GRAPH_BEGIN/GRAPH_END`：`ggml_backend_hexagon_graph_compute()` 的入口和出口；
- `RPC_WRITE_BEGIN/RPC_WRITE_END`：`flush_batch()` 中 `dspqueue_write()` 前后，并关联 `batch_seq`；
- `RPC_READ_BEGIN/RPC_READ_END`：`flush_pending()` 中 `dspqueue_read()` 前后；
- `SYNC_BEGIN/SYNC_END`：`ggml_backend_hexagon_synchronize()` 的边界；
- `PHASE_BEGIN/PHASE_END`：实验 `main.cpp` 每次 `llama_process()` 的 prefill/decode 边界。

`RPC_READ` 包含响应等待、poll 和读取开销，不能直接称为 FastRPC 纯传输时间。graph compute 中的 CPU 构图时间和真正等待 DSP 的时间分别展示。

## 7. CPU 与 DSP 时钟校准

DSP 内部跨资源差值全部直接使用 QTimer，不需要 CPU 校钟。只有 CPU 与 DSP 联合时间线使用校准。

新增私有实验 RPC，在推理测量窗口外采集校准样本：

```text
cpu_before = CLOCK_MONOTONIC_RAW
DSP 读取 qtimer 并立即返回
cpu_after  = CLOCK_MONOTONIC_RAW
样本 = (cpu_before, dsp_qtimer, cpu_after)
```

方案：

1. 推理前、推理后各采集 32 组以上样本，校准 RPC 不计入推理事件窗口；
2. 以 `cpu_mid = (cpu_before + cpu_after) / 2` 为初始对应点，RTT 的一半是单次映射的不确定度上界；
3. 优先使用低 RTT 样本拟合 `cpu_ns = a * qtimer_ticks + b`，同时保存原始样本、选中样本、斜率、截距和残差；
4. 用推理前后样本检查时钟漂移，输出 `calib_rtt_us`、`calib_residual_us` 和最终 `calib_error_us`；
5. 所有跨 CPU/DSP 的因果判断附带该误差；误差大于所讨论间隔时标记为 `uncertain`，不强行排列先后；
6. 不根据设备名称假设 DSP QTimer 与 Android CPU clock 是同一振荡器。

## 8. 构建与代码组织

建议目录：

```text
TurInf2/exp3/
├── PLAN.md
├── CMakeLists.txt
├── main.cpp
├── build.sh
├── run.sh
├── analyze.py
├── trace/
│   ├── exp3-trace.h
│   ├── exp3-trace.c
│   ├── exp3-host-trace.h
│   └── exp3-host-trace.cpp
├── htp/
│   ├── htp_iface.idl
│   ├── htp-ctx.h
│   ├── hmx-queue.c
│   ├── hmx-queue.h
│   ├── work-queue.c
│   ├── work-queue.h
│   ├── dma-queue.h
│   ├── main.c
│   └── inject.cmake
└── results/
```

实现约束：

- 原生仓库只增加 `add_subdirectory(TurInf2/exp3)` 和必要 ignore 项；
- 使用独立 `build-snapdragon-exp3`、`pkg-exp3` 和可执行文件名；
- DSP 沿用 exp2 的 ExternalProject 源码副本与增量同步方式，只替换需要插桩的文件；
- Host `ggml-hexagon.cpp` 不在实验目录长期维护 8000 多行副本；优先在构建目录生成副本，通过明确锚点注入少量 trace 调用，锚点不匹配时构建失败；
- Host/DSP 的实验 IDL 必须来自同一份接口定义并一起重建，不能混用原生 stub 与实验 skel；
- 不修改公共 llama API，Trace 控制接口仅存在于实验私有 Host/DSP 代码；
- C/C++ 使用 `snake_case`、4 空格缩进，文件名使用 kebab-case；代码与注释使用 ASCII，注释只解释非显然约束；
- `results/`、`pkg-exp3/` 和构建产物不纳入版本控制。

## 9. 输出格式

每次运行保留：

```text
results/trace-<timestamp>/
├── config.txt
├── inference.log
├── dsp.log
├── cpu-events.bin
├── dsp-events.bin
├── calibration.csv
├── op-metadata.csv
├── events.csv
├── resource-summary.csv
├── op-summary.csv
└── trace.json
```

`events.csv` 至少包含：

```text
run_id,phase,batch_seq,op_id,op_index,opcode,task_id,tile_id,resource,instance,event_type,raw_timestamp,qtimer_us,cpu_ns,calib_error_us
```

原始事件只追加归档，不用转换结果覆盖。`trace.json` 使用 Chrome Trace Event 格式：执行区间用 complete event，submit 用 instant event，并用 flow/args 中的 `task_id` 表示 `submit -> execute -> wait/done` 关系。显示 lane 包括 `CPU`、`DSP`、`HVX[i]`、`HMX`、`DMA[i]` 和 `VTCM`。

资源摘要同时保存原始 tick、微秒和派生量，至少包括事件数、区间数、线程累计时间、区间并集、等待时间、drop 数和校准误差。只有原始事件和不变量检查通过后才生成图。

## 10. 分析方法与不变量

### 10.1 基本公式

```text
span_i       = end_i - begin_i
resource_sum = sum(span_i)
resource_union = union(span_i)
overlap(A, B) = sum(intersection(union(A), union(B)))
parallelism  = resource_sum / resource_union
```

对 HMX/HVX/DMA 的重叠，使用各类资源的区间并集求交，不能把不同资源的时长直接相加。DMA 的 `submit -> done_observed` 不参与硬件 busy 或真实并行度计算，只作为请求-观察间隔单独展示。

### 10.2 数据不变量

- QTimer 在同一 lane 单调，所有 `END >= BEGIN`；
- `op_id/task_id` 配对完整，未知 ID 使用显式 sentinel；
- HMX 真实任务满足 `SUBMIT <= EXEC_BEGIN <= EXEC_END`，有等待时还能关联到正确等待者；
- DSP op 嵌套在对应 batch 内，HVX/HMX/DMA 事件能回溯到 op；
- `hvx_thread_sum >= hvx_union`，每 task 的并集不大于该 task 从最早开始到最晚结束的区间；
- `dropped == 0`，事件数、op 数和 batch 数与导出元数据一致；
- `NOWAIT_RETIRE` 不被错误配对为 DMA 完成；
- decode 没有 HMX 是合法结果，只要该阶段存在其他有效 DSP/HVX 事件；不得为通过检查而伪造 HMX 调用；
- CPU/DSP 联合事件包含校准误差，超误差范围的先后关系不被过度解释。

## 11. 实施顺序

### 阶段 A：最小 Trace 闭环

1. 定义共享事件 ABI、资源/事件枚举和 per-lane buffer；
2. 只加入 DSP batch/op 与 HMX submit/execute/wait；
3. 打通 freeze、FastRPC 分块导出、Host 二进制落盘和 CSV 转换；
4. 用短 prompt 验证完整回传、ID 配对和容量，再做长 prompt 容量标定。

验收：能画出一张只有 DSP/HMX 的可信时间线，且 exp2 的 HMX busy 与本次 `EXEC` 总和时间量级一致。

### 阶段 B：HVX 与 DMA

1. 给 work queue task 和 HMX/DMA descriptor 传递 `op_id/task_id`；
2. 覆盖多线程、main thread 和单线程 HVX 路径；
3. 加入 DMA submit、wait、done observation 和 nowait 语义；
4. 输出线程累计/并集以及 HMX-HVX 重叠，不计算虚假的 DMA busy。

验收：事件归属正确，HVX 公式成立，DMA 三种完成路径均有覆盖或明确标记未触发。

### 阶段 C：VTCM、CPU 与统一图

1. 加入 VTCM acquire/release/callback；
2. 加入 CPU graph、queue write/read、synchronize 和 phase 事件；
3. 实现推理前后校钟、漂移检查和误差输出；
4. 生成 `op-summary.csv`、`resource-summary.csv` 和 `trace.json`。

验收：能从一个 CPU graph 追到 DSP opbatch、op、HVX task、HMX tile 和 DMA observation。

### 阶段 D：扰动对照与正式实验

对同一模型、prompt、decode 长度和 power mode 做交错运行：

1. `baseline`：同一代码版本，完整 Trace 编译关闭，原生 profile 和频率采样关闭；
2. `hmx-only`：仅 DSP/HMX 事件，检查轻量模式开销；
3. `full`：全部资源事件；
4. 每个变体至少 3 次，采用 `baseline -> full -> full -> baseline` 等交错顺序降低温度和时间漂移影响；
5. 短 prompt 做对照，长 prompt 做主时间线。

初版建议门槛：full 相对 baseline 的 prefill/decode 端到端中位延迟增幅不超过 5%，并报告每次原始值、范围和 `llama_perf` 数据。若超过 5%，先减少事件点、降低写路径开销或缩短窗口，再采正式数据；超限运行只用于开销诊断，不用于精细并行度结论。

另做一次独立 `GGML_HEXAGON_PROFILE=3` 小样本，核对 HMX_COMP、DMA 事件数量和主要趋势，不与 full Trace 同时开启。

## 12. 预期实验结论形式

最终报告应能按 op 和阶段给出：

- DSP op 的执行区间和批内间隙；
- HVX 每线程执行、线程累计和区间并集；
- HMX submit、queue delay、execute 和 caller wait；
- DMA submit、首次完成观察、实际等待和 nowait 退休；
- HMX 与 HVX worker 的重叠区间；
- VTCM 获取、持有、释放请求和实际释放；
- CPU graph/RPC 与 DSP batch 的对应关系及校钟误差；
- Trace 开关前后的 prefill/decode 延迟变化。

结论必须区分“观察到的并行/等待”与“推测的硬件行为”。例如，HVX 与 HMX 时间区间重叠可以证明两条软件执行路径重叠，但不能仅凭这一点证明 HVX 单元每个 cycle 都在做向量运算。

## 13. 已知限制

- HMX execute、HVX worker 和 DSP op 都是软件可见区间，不是硬件 PMU active；
- DMA 没有直接硬件完成时间戳，首版只有观察点和等待上界；
- CPU/DSP 时钟拟合存在 RTT 和漂移误差；
- Trace 写内存本身会改变 cache、调度和流水线，必须服从扰动对照结果；
- 首版只支持单 HTP0、单 session；多 session 需要独立 run/session ID 和 buffer 所有权；
- VTCM scratch 多数是算子内静态布局，首版不恢复每个内部 buffer 的完整生命周期；
- opbatch 异步执行，phase、graph、batch、op 必须通过 ID 关联，不能假设一一对应；
- 结果仅适用于所测 v81、模型、prompt、burst 和线程配置。

## 14. 实施前需要确认的决策

建议先采用以下默认值，讨论后可修改：

1. 主用例：长 prompt + 16-token decode，短 prompt 做对照；
2. 扰动门槛：full Trace 的 prefill/decode 中位延迟增幅 5%；
3. 初始事件容量：1,048,576 条，smoke 后按实测调整；
4. VTCM 首版只覆盖资源 acquire/release，不展开每个 scratch buffer；
5. DMA 首版只报告 submit、等待和完成观察上界，不增加逐 poll 时间戳；
6. CPU 使用构建时最小锚点注入，DSP 沿用 exp2 的副本构建方式；
7. 首版图使用 Chrome Trace Event JSON，避免引入新的可视化依赖。
