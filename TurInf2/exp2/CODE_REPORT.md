# exp2 代码实现与问题修正报告

## 1. 文档目的

本文记录 HMX 空闲时间实验的代码结构、编译组合方式、关键实现、真机验证中遇到的问题及解决方法，作为后续 Hexagon/HTP 性能实验的参考。

实验结果和分析见 `REPORT.md`，实验设计见 `PLAN.md`，通用方法见 `EXPERIMENT_PRINCIPLES.md`。

## 2. 最终代码结构

```text
TurInf2/exp2/
├── PLAN.md
├── EXPERIMENT_PRINCIPLES.md
├── REPORT.md
├── CODE_REPORT.md
├── CMakeLists.txt
├── main.cpp
├── build.sh
├── run.sh
├── longtest.txt
├── results/
└── htp/
    ├── hmx-queue.c
    ├── hmx-power-hook.h
    └── inject.cmake
```

`results/`、`pkg-exp2/` 和构建目录属于本地生成内容，已加入 `.gitignore`。

原生 llama.cpp 只做了两处集成性修改：

1. 根目录 `CMakeLists.txt` 增加：

   ```cmake
   add_subdirectory(TurInf2/exp2)
   ```

2. `.gitignore` 增加 `/pkg-exp2/` 和 `/TurInf2/exp2/results/`。

原生 `ggml/src/ggml-hexagon` 下的 C/C++ 和 CMake 文件均未修改。

## 3. 总体实现思路

最终实现由三部分组成：

1. 使用 llama 公共 API 的独立推理程序；
2. 在 HMX queue 的 kernel 调用边界进行 QTimer 计时；
3. 在构建目录中生成 HTP 源码副本，通过 ExternalProject 构建实验 DSP 库。

执行链路如下：

```text
main.cpp 发起推理
    -> 原生 llama.cpp / ggml-hexagon
    -> HTP main.c 上电 HMX
    -> exp2 power hook 记录 T0
    -> HVX/DMA 准备
    -> exp2 hmx-queue.c 执行 HMX kernel
    -> 每次 kernel 前后读取 QTimer
    -> opbatch suspend 时输出累计摘要
    -> adb logcat 收集摘要
    -> run.sh 校验并生成 CSV
```

## 4. 各部分代码说明

### 4.1 独立推理程序 `main.cpp`

`main.cpp` 参考 `exp1/main.cpp`，使用公共 llama API 完成：

- 解析 `-m`、`-n`、`-ngl`、`-p` 参数；
- `llama_backend_init()` 初始化后端；
- 加载模型和 vocab；
- prompt tokenize；
- 创建 context 和 greedy sampler；
- 使用 `llama_batch_ext` 组织输入；
- 使用 `llama_process` 执行 prefill/decode；
- 输出生成文本、decode 速度和 `llama_perf_*` 数据；
- 正常结束时输出：

  ```text
  EXP2_INFERENCE_END status=0 prompt_tokens=... decoded_tokens=...
  ```

结束标记供 `run.sh` 区分完整推理和异常退出。

与 exp1 相比，还补充了 prompt tokenize 返回值检查、完整的 prompt 打印和明确的结束标记。HMX 统计不依赖新增 llama 公共 API。

### 4.2 HMX 计时 `htp/hmx-queue.c`

该文件以原生 `hmx-queue.c` 为基线，保留 queue、worker thread、futex、wakeup/suspend/kill 和 HMX lock 行为，只增加统计状态和计时。

主要状态：

```c
static uint64_t exp2_power_on_qtimer;
static uint64_t exp2_busy_ticks;
static uint64_t exp2_last_stop_qtimer;
static uint64_t exp2_hmx_calls;
```

核心计时位于 `hmx_queue_process()`：

```c
hmx_lock(q);
htp_trace_event_start(q->trace, HTP_TRACE_EVT_HMX_COMP, ir);
uint64_t start = HAP_perf_get_qtimer_count();
d->func(d->data);
uint64_t stop = HAP_perf_get_qtimer_count();
exp2_busy_ticks += stop - start;
exp2_last_stop_qtimer = stop;
exp2_hmx_calls++;
htp_trace_event_stop(q->trace, HTP_TRACE_EVT_HMX_COMP, ir);
```

这个边界使以下时间自然进入 idle，而不需要分别插桩：

- HVX 准备与后处理；
- DMA 和 VTCM 操作；
- HMX queue 等待和 lock；
- CPU、FastRPC 和 token 之间的间隔；
- 上电后的模型准备。

每次 `HMX_QUEUE_SUSPEND` 输出累计摘要，包含：

- 上电和最后停止的 QTimer；
- busy ticks；
- total/busy/idle 微秒；
- busy/idle PPM；
- HMX 调用次数；
- overflow 标志。

摘要跨 opbatch 累计，不在每批开始时清零。最后一次有效摘要覆盖从 HMX 上电到最后一次 HMX kernel 的完整窗口。

当前实现针对 `GGML_HEXAGON_DEVICES=HTP0` 的单 queue 场景。多 session 实验需要把全局状态移入 queue 实例，避免不同 session 相互覆盖。

### 4.3 上电钩子 `htp/hmx-power-hook.h`

钩子声明 wrapper，并用宏替换原生 `main.c` 中的 `HAP_power_set`：

```c
int exp2_hap_power_set(void * ctx, HAP_power_request_t * request);
#define HAP_power_set exp2_hap_power_set
```

wrapper 实现在 `hmx-queue.c` 中：

1. 先调用真实 `HAP_power_set`；
2. 检查请求是否为 HMX power-up；
3. 检查返回码是否成功；
4. 记录 QTimer 并初始化统计状态。

v75 及以上检查 `HAP_power_set_HMX_v2`，更早架构检查 `HAP_power_set_HMX`。

因此，起点与真实上电路径一致，不需要复制原生约 1600 行的 `main.c`。

### 4.4 构建注入 `htp/inject.cmake`

该文件完成两件事：

```cmake
include_directories(
    ${EXP2_REPO_ROOT}/ggml/include
    ${EXP2_REPO_ROOT}/ggml/src
    ${EXP2_REPO_ROOT}/ggml/src/ggml-hexagon)
set_property(SOURCE main.c APPEND PROPERTY COMPILE_OPTIONS -include ${EXP2_HMX_POWER_HOOK})
```

第一件事修复 HTP 副本的 include 路径，第二件事只对副本 `main.c` 强制包含 power hook。

强制包含没有应用到所有 DSP 文件，避免 `hmx-queue.c` 中的真实 `HAP_power_set` 调用也被宏替换成 wrapper，形成递归。

### 4.5 独立构建 `CMakeLists.txt`

原生 HTP 使用 `ExternalProject_Add`，主 CMake 中不存在可以直接修改的 `ggml-htp-vXX` library target。因此，最初设想的“获取 target 后替换 SOURCES”不能直接应用。

最终实现：

1. 在 `${CMAKE_CURRENT_BINARY_DIR}/htp-source` 生成原生 HTP 副本；
2. 用 exp2 的 `hmx-queue.c` 覆盖副本同名文件；
3. 为每个 DSP arch 创建 `htp-exp2-${V}` ExternalProject；
4. 复用原生 toolchain、IDL、SWIV 和 install 规则；
5. 通过 `CMAKE_PROJECT_INCLUDE` 加载 `inject.cmake`；
6. 将实验 skel 安装到 `pkg-exp2`。

增加增量同步步骤：

```cmake
ExternalProject_Add_Step(htp-exp2-${V} sync-exp2
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${CMAKE_CURRENT_SOURCE_DIR}/htp/hmx-queue.c
        ${EXP2_HTP_SOURCE_DIR}/hmx-queue.c
    DEPENDERS build)
```

这样只修改 exp2 queue 源码后重新构建，也会更新构建副本。

### 4.6 构建脚本 `build.sh`

脚本沿用 exp1 的 Docker 和 Snapdragon preset，使用独立目录：

```text
BUILD_DIR=build-snapdragon-exp2
INSTALL_DIR=pkg-exp2
```

默认构建 v73/v75/v79/v81，可通过 `HTP_ARCHS=v81` 缩短迭代时间。

### 4.7 运行脚本 `run.sh`

脚本负责：

- 检查 adb 和模型参数；
- 推送 `pkg-exp2`；
- 复用手机已有模型，或按需推送新模型；
- 固定 `GGML_HEXAGON_DEVICES=HTP0`；
- 支持 `POWER_MODE` 和 `PROFILE` 环境变量；
- 保存应用日志和指定时间之后的 logcat；
- 检查推理结束标记；
- 提取最后一条 `EXP2_HMX_SUMMARY`；
- 检查必要字段、调用次数、overflow 和基本时间不变量；
- 输出包含原始 tick 和微秒/PPM 的 CSV。

失败时返回非零状态，不会把缺失数据写成正常的 0。

## 5. 实验中遇到的问题与解决方法

### 5.1 HTP 副本找不到 `ggml-common.h`

**现象：**

第一次 v81 构建时，大量 DSP 文件报：

```text
fatal error: 'ggml-common.h' file not found
```

**原因：**

原生 HTP CMake 使用相对当前源码目录的 include 路径。复制到 exp2 binary dir 后，目录层级改变，原相对路径不再指向 ggml。

**解决：**

在 `inject.cmake` 中显式加入原生绝对路径，不移动原生代码，也不修改原生 HTP CMake。

**经验：**

源码副本构建需要检查所有隐含的相对路径，包括 include、toolchain、生成脚本、资源文件和安装路径。能显式传入 repo root 时，不要继续依赖副本碰巧具有相同层级。

### 5.2 推理成功但没有 `EXP2_HMX_SUMMARY`

**现象：**

手机已成功生成 8 tokens，但运行脚本找不到统计摘要。

**排查：**

- 对比手机与构建产物的 SHA-256，确认手机加载的是实验库；
- 检查二进制字符串，确认 `EXP2_HMX_POWER_ON` 和 `EXP2_HMX_SUMMARY` 已进入 skel；
- 检查 logcat，发现原生 `FARF(ALWAYS)` 的上电日志也没有出现。

**原因：**

当前设备的 DSP 日志配置没有输出这些 `FARF(ALWAYS)` 消息，问题位于日志传输路径，不是推理或计时函数未编译。

**解决：**

实验摘要改用设备已经能够输出的 `FARF(ERROR)` 通道。这里的 ERROR 是日志级别，不表示统计失败，结果仍以 `overflow` 和脚本校验为准。

**经验：**

DSP 侧埋点编译成功不等于数据能回传。首次实验应先用一条初始化日志验证完整回传链路，再增加高频统计。正式热路径仍不应逐 kernel 打日志。

### 5.3 修改实验源码后构建显示 `ninja: no work to do`

**现象：**

调整日志级别后，ExternalProject 构建没有重新编译 queue，手机仍运行旧实现。

**原因：**

最初只在 CMake configure 阶段复制 `hmx-queue.c`。直接执行 build 不会重新运行 configure，构建副本保持旧内容。

**解决：**

增加 `sync-exp2` build step，每次构建前 `copy_if_different`。

**经验：**

ExternalProject 的源码覆盖必须同时考虑 configure-time 和 incremental build。复制动作应成为显式构建依赖，不能只依赖开发者记得重新配置。

### 5.4 短任务 busy 只有约 19 µs

**现象：**

2-token 初步测试出现：

```text
calls=384
busy_us=19
total_us=2457300
```

**排查：**

没有直接修改公式或丢弃数据，而是启用原生 `GGML_HEXAGON_PROFILE=3`，检查 `HMX_COMP` 的 start/stop cycles。

原生 trace 中，每次调用确实只有几十到一千多个 cycles，与 QTimer 累计的时间量级一致。

**结论：**

该数据在当前 kernel 调用边界下合理。HMX kernel 很短，大量时间处于 HMX 之外。后续正式短文本实验使用更稳定的 16/32-token 数据。

**经验：**

异常小的硬件时间需要用独立计时器或 profiler 交叉验证。不能因为它“不符合直觉”就认定计时错误，也不能未经检查直接作为结论发布。

### 5.5 千分比将 busy 显示为 0

**现象：**

短任务 busy 占比小于千分之一，整数 `busy_permille` 输出 0。

**解决：**

- 比例改为 PPM；
- CSV 保存 `power_on_qtimer`、`last_stop_qtimer` 和 `busy_ticks`；
- 有效性检查改为 `busy_ticks > 0`，不依赖微秒取整后的 `busy_us > 0`。

**经验：**

显示精度与测量精度是两件事。原始值必须保留，百分比和微秒只是可重新计算的派生量。有效性判断应优先使用原始计数。

### 5.6 16/32-token 的 HMX 数据完全相同

**现象：**

相同短 prompt 下，16 和 32-token 都是 `calls=932`，busy 约 2.32 ms。

**分析：**

这不是统计没有累计，而是该配置中的 HMX 工作主要来自 prefill。增加单 token decode 没有增加 HMX 调用。

长文本将 prompt 增加到 1627 tokens 后，calls 增加到 43592，busy 增加到 203.284 ms，进一步支持这一判断。

**经验：**

实验变量应同时覆盖 prefill 长度和 decode 长度。只增加 decode tokens，无法回答 prefill 对 HMX 利用率的影响。

### 5.7 本地安装包清理权限不足

**现象：**

Docker 创建的 `pkg-exp2` 部分文件由容器内用户所有，宿主机直接删除时报权限不足。

**处理：**

没有使用额外提权操作。`pkg-exp2` 已加入 `.gitignore`，不影响代码提交和实验结果。

**经验：**

实验构建目录和安装目录应从第一版就加入 ignore。容器构建还要考虑产物所有者、清理方式和宿主机可写性。

## 6. 验证过程

最终完成了以下验证：

1. v73/v75/v79/v81 实验 DSP skel 全部编译成功；
2. Android 主程序成功链接并安装；
3. 手机确认加载实验版 v81 skel；
4. 短 prompt 的 16/32-token 各运行三次，均生成有效 CSV；
5. `longtest.txt` 的 1627-token prompt 和 16-token decode 成功；
6. 所有正式结果 `calls > 0`、`overflow=0`，时间不变量成立；
7. 原生 cycle trace 与 QTimer 的小样本量级一致；
8. `bash -n` 和 `git diff --check` 通过。

## 7. 当前实现的限制

- 统计状态是单 session 全局变量，多 HTP session 需要改为 queue 实例状态；
- HTP 源码副本与原生实现存在同步成本，上游 queue 改动后需要复核；
- 原生和 exp2 ExternalProject 都会构建，完整构建存在额外时间开销；
- 摘要依赖设备可用的 DSP logcat 通道，其他设备可能需要重新确认日志级别；
- busy 是 `d->func` 覆盖时间，不是 PMU 硬件 active ratio；
- 总窗口从上电成功开始，包含模型准备，但不包含最后一次 HMX 之后的 sampler 和资源释放；
- 微秒转换使用整数乘法，当前秒级推理安全；如果扩展到超长常驻 session，应改用先除后余或 128 位中间值，进一步放宽溢出边界。

## 8. 后续实验复用建议

### 8.1 可以直接复用

- 独立 `main.cpp` 推理框架；
- `build.sh` 的 Docker/preset 流程；
- ExternalProject 副本构建与增量同步；
- 单文件 forced include 钩子；
- `run.sh` 的日志、结束标记、字段校验和 CSV 模式；
- QTimer 原始值加派生单位的数据格式；
- 多 DSP arch 编译和真机小样本交叉验证流程。

### 8.2 每个实验必须重新判断

- start/end 的语义；
- busy/idle 的边界；
- 使用 QTimer、pcycles 还是 PMU；
- 是否包含模型加载、采样和资源释放；
- 单 session 假设是否成立；
- 日志和缓冲区开销是否影响结论；
- prefill、decode、batch size 和 power mode 是否覆盖完整。

### 8.3 推荐迭代顺序

```text
先写统计口径
-> 验证初始化日志能回传
-> 打通最小计时和 CSV
-> 检查不变量
-> 用独立 profiler 交叉检查
-> 做短任务重复实验
-> 再扩展长文本、phase 分解和多配置对照
```

这套流程能把问题区分为构建、执行、回传、解析和统计语义五类，避免在真机实验阶段同时排查多个层面。
