# 调频粒度与 DCVS 控制的设计讨论

日期: 2026-12-24

本文记录关于「细粒度调频 / 能耗优化」的讨论:核心假设、调频机制的两个层次、DCVS 能否关闭、验证方法与实现概念。

---

## 1. 核心假设

NPU 推理 = 一串异构 kernel(matmul/HMX、HVX 向量、norm、softmax、rope ...)。
不同 kernel 的**频率敏感度**不同:

- **compute-bound kernel**(如 HMX matmul):耗时 ≈ 周期数 ÷ 频率,高频更快 → 该给高频。
- **memory-bound kernel**(访存主导的小 op):耗时卡在访存,频率再高也是干等 → 该给低频省电。

因此「全程一个固定频率」是次优的,应让不同阶段/不同 op 组合跑各自的合适频率,实现整体能耗优化。

已获得的旁证:free 模式 core 979 MHz vs balanced 1593 MHz(1.6 倍),性能却差 8.6 倍 → 说明 decode 性能几乎不取决于 core 频率,core 存在「降频不减速」的空间。

---

## 2. 调频机制的两个层次(关键区分)

| | 机制 | 速度 | 说明 |
|---|---|---|---|
| A. DCVS 自动调节 | `dcvs_enable=TRUE`,闭环控制器采样利用率逐档爬升 | **慢**(实测 ~0.5~1s 爬 1~2 档) | 策略故意保守,防震荡 |
| B. 直接投票 | `HAP_power_set` 直接投 `target_corner` | **未知,需实测** | 绕过 DCVS 算法,只剩固件+硬件地板 |

> 之前误把 A 的慢当作 B 的慢,结论下早了。**「投票 → 频率生效」的延迟从未实测过**,这是当前唯一缺的关键数字。

---

## 3. DCVS 为什么慢:卡在软件,不是硬件

`HAP_power_set` 路径:`应用 → SysMon 分发 → DCVS 决策 → MMPM 聚合 → 时钟/电压硬件`。

慢在中间的 **DCVS 决策(软件)**:

- DCVS 是闭环控制器:周期采样利用率(百 ms 级)→ 判定负载 → 爬一档 → 等下一周期 → 再爬。576→806→979 一档档磨,所以慢。
- 这是**策略慢**(保守防震荡),不是硬件切不动。

真正的硬件地板在最后两层:

- **MMPM 聚合(固件)**:多客户端投票聚合,固定开销,估计 ms 级。
- **电压/PLL(物理)**:升频要先抬电压(压摆率)+ 切 PLL,µs~ms 级。降频通常更快(先降频再降压)。

结论:**自动 DCVS 的慢主要是软件控制算法**;直接投票跳过它,剩下的就是固件+硬件地板,可能快得多。

---

## 4. DCVS 可以关闭吗?

**可以,而且 v73 就能关(自 v68 / SM8250 起)。**

- SDK:`HAP_power_set_DCVS_v3 is supported from SM8250 onwards`(SM8250 = v68)。
- payload 有 `set_dcvs_enable` + `dcvs_enable` 字段,`dcvs_enable = FALSE` 即关闭。
- llama.cpp 的 DCVS 投票段**没有按 arch 分支**(只有 HMX 有 `__HVX_ARCH__>=75` 分支),v73 与 v81 同一段代码。
- `BURST` 模式**现在就是关 DCVS 的**:`.dcvs_enable = FALSE` + 全角 MAX。

**关掉 = 定频。** DCVS 关后,clock 停在投票的 `target_corner` 档,不随负载爬降。所以「不同 power mode + DCVS 关」= 不同固定频率。

注意:目前只有 `burst` 是真关 DCVS;其它模式是「DCVS 开 + `target=max` + `sleep_disable=TRUE`」,效果也是钉死,但机制上 DCVS 还活着。若要手动调频,应显式关 DCVS,避免算法和我们的投票打架。

---

## 5. 为什么我们的工作有意义

正因为默认 DCVS 是**保守的百毫秒级闭环**,它:

1. 跟不上 token 级(~55ms)负载波动;
2. 爬降都留裕量,浪费能耗;
3. 只调 core,**HMX 是静态的**,完全不管。

我们要做的,本质是用**直接投票替换/覆盖这个慢算法**,自己做调度决策(按下一阶段 kernel 类型定频率),而不是等 DCVS 慢慢磨。这正是「细粒度调频」的价值。

---

## 6. 验证方法论(先测量,再谈实现)

### 6.1 第一步:测「直接投票延迟」(决定粒度上限)

- DSP 侧加一个 `set_freq(corner)` 投票(复用现有 FastRPC 通道)。
- 投一个明显不同的档(如 SVS2 → TURBO),紧跟着用 `HAP_power_get`(或 pcycles/qtimer)密集轮询打时间戳。
- 量出「投票 → 频率真正变化」的延迟。
- 顺带测**降频**(高→低)和**升频**(低→高)是否不对称(升频抬电压,通常更慢)。

判据:

| 延迟 | 结论 |
|---|---|
| ~几十 µs | per-kernel 调频都可行 |
| ~几 ms | per-token 可行 |
| ~几十 ms | 只能 per-phase |

这个测量同时回答「卡在固件还是软件」:若直接投票远快于 DCVS 爬升,证明慢的是软件、手动调度有意义。

### 6.2 第二步:量化 op 混合与频率敏感度

- 用现有 per-op profiling(`GGML_HEXAGON_PROFILE`)统计 decode 里各 op 类型的**时间占比**(MUL_MAT 占多少、norm/softmax 占多少)。→ 决定「可优化的 memory-bound 部分有多大」。
- 跑 2~3 个固定频率档,对每种 op 类型画「runtime vs 频率」曲线。→ 判断哪些 compute-bound、哪些 memory-bound。

---

## 7. 实现概念(验证通过后)

不是逐 kernel,而是「相位感知的频率调度」:

1. 在 **opbatch 边界**(≈ token 边界)投票频率;
2. 根据「下一批 op 的 mix」决定投高/低(下一批 matmul 占比高 → 高频,否则低频);
3. DSP 侧自己知道 opbatch 内容,可在 `process_opbatch` 开头投,避免额外 FastRPC 往返;
4. 显式**关 DCVS**,用直接投票做定频调度。

需先解决:频率生效延迟、下一批 op-mix 的预测、HMX 静态(细粒度只能调 core,但若 HMX/总线是瓶颈,调 core 省电不伤性能)。

---

## 8. 关键未知 / 风险

1. 直接投票延迟(未测)。
2. decode 里 matmul 时间占比(若占 ~90%,细粒度省电空间有限)。
3. 瓶颈到底是谁(core / HMX / 总线),决定「调哪个频率」有意义。
4. 升频的电压抬升开销,可能吃掉省电收益。

---

## 附:相关文档

- `FREQ_OBSERVATION.md`:频率可读性 + 架构门槛 + 控制能力。
- `EXPERIMENT_FREE_MODE.md`:free 模式实验(free/free2)结果。
- `CHANGES.md`:代码改动清单。
