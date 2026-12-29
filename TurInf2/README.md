# TurInf2 实验集说明

这个目录下是一组围绕 llama.cpp 的 Hexagon HTP 后端、在骁龙 **v81 / SM8845(设备 PLR110)** 上开展的性能与功耗实验。每个 `expN` 是独立目录,自带实验计划、代码、构建脚本和结果,互不干扰。

共同约定见 `EXPERIMENT_PRINCIPLES.md`(实验方法论)和 `test_prompt/`(共享 prompt)。共同基础设施:独立构建 target、独立 `build-*/` / `pkg-*/` 目录、adb 部署、原始日志归档 + CSV 汇总。

## 进度总览

| 目录 | 实验主题 | 状态 |
|---|---|---|
| exp1 | NPU 推理 Demo + 频率观测/控制 | 【完成】已合入 master |
| exp2 | HMX 全推理空闲时间 | 【完成】已合入 master |
| exp3 | NPU 内部多资源执行时间线 | 【进行中】能跑,校验未完成 |
| exp4 | HMX 直接投票的粒度与生效延迟 | 【完成】本地 commit,未 push |
| exp5 | 固定 HMX Corner 对 Prefill 的影响 | 【未开始】仅计划 |

---

## exp1:NPU 推理 Demo + 频率观测与控制

**做了什么**: 从零搭建最小可跑的 llama3.2 推理 Demo(权重卸载到 HTP),并围绕频率做了一整套探针与实验。

- `read_freq` FastRPC 探针: 一次读回 core / hmx / vapss / dma / hcp / streamer 七路频率 + 错误码。
- 1ms DSP 频率采样线程 + ring buffer + CSV 回传(路线 A)。
- DCVS 对照实验: `balanced` / `free` / `free-hmx-dcvs`。
- 大量文档: `FREQ_OBSERVATION.md`、`DESIGN_DVFS.md`、`DCVS_HMX_RESULTS.md`、`EXPERIMENT_FREE_MODE.md` 等。

**关键结论**:

- v81 上 HMX 有独立时钟,`HAP_power_get_hmx_core_clk_Freq` 可读、独立于 core(v73 不支持)。
- HMX `target_corner` 档位表: 268.8 / 576 / 1036.8 / 1209.6 / 1440 / 1574.4 / 1843.2 MHz。
- core 的 DCVS 是实时换档的(一次推理覆盖 7 档、换档 130+ 次);HMX 在显式 DCVS 范围下仍保持定频,不自动换档。
- 澄清了"能投 MHz"与"分档位"的关系: `freq_mhz` 是投票不是写寄存器,底层解析到离散档。

**进度**: 完成,结果已合入 master(PR #2)。

---

## exp2:HMX 全推理空闲时间

**做了什么**: 用"源文件覆盖 + forced-include 钩子"的方式(不改原生代码),在 `hmx-queue.c` 的 `d->func(d->data)` 边界计时,累计 HMX 从上电到最后一次 kernel 的 busy / idle 时间。

**关键结论**: 宽口径空闲定义下(只要没跑 HMX kernel 就算 idle),一次推理中 HMX busy 只有约 2.3 ms(总时长约 2.4 s),**空闲占比约 99.9%**。说明现有流水线把绝大部分时间花在了 HVX 准备、DMA、排队、FastRPC、CPU 构图等非 HMX kernel 环节上。

**进度**: 完成,结果已合入 master(PR #2)。

---

## exp3:NPU 内部多资源执行时间线

**目的**: 在一次推理里记录 CPU、DSP op、HVX worker、HMX、DMA、VTCM 的事件,生成统一时间线,回答"谁和谁重叠、谁在等谁、trace 扰动多大"。

**做了什么**:

- 对 `main.c` / `work-queue.c` / `dma-queue.c` / `hmx-queue.c` / host 侧多处插桩。
- 新增 trace 回传 RPC + host stub(`patch-host.py` 生成 patch 后的 host 源码)。
- `BUILD_NOTES.md` 记录了首次编译通过的 5 个集成问题及修复(qaic 路径、include 优先级、IDL 类型不匹配等)。

**输出**: 代码已编译通过;真机 smoke test 跑过 2 次(full trace、16-token decode,`EXP3_INFERENCE_END status=0`),trace 写到设备 `/data/local/tmp/llama.cpp/exp3-trace`。

**进度(进行中)**: 能编译、能跑、能产生 trace,但 `BUILD_NOTES.md` 第 6 节列出的验证项(事件容量、`dropped==0`、`id_overflow==0`、校钟误差、扰动幅度)尚未完成,时间线图 / 汇总 / Perfetto 导出还没产出。当前在 `exp3` 分支(3 个 commit),未提交的改动在 stash。

---

## exp4:HMX 直接投票的粒度与生效延迟

**目的**: 测 `HAP_power_set_HMX_v2` 的 `freq_mhz` 直接投票到底能落到多少频率(粒度),以及从投票到生效的延迟。

**做了什么**: 与推理完全解耦 —— 宿主只加载模型拉起 session(不 decode),实验全部在 DSP 侧一个自包含线程里完成:粒度扫描(100..1900 MHz,升序 + 降序)+ 延迟紧轮询测量。

**关键结论**:

- **粒度**: `freq_mhz` 投票被向上取整(ceil)到最近的离散档,只有 8 档(268.8 / 576 / 787.2 / 1036.8 / 1209.6 / 1440 / 1574.4 / 1843.2 MHz)。**投 500 → 实际 576 MHz**,不是 506。其中 787.2 MHz 是 exp1 电压角路径没测到的新档。
- **延迟**: 投票到生效是**同步的**,总延迟约 **88~124 µs**(升频 ~120 µs,降频 ~88 µs),`settle_us ~ 2 µs`。慢的是 DCVS 闭环算法(~50ms),不是硬件投票地板。

**进度**: 完成,3 轮结果一致。本地 2 个 commit(`976d059f8`、`819957c4b`),未 push。报告见 `REPORT.md` / `RESULTS.md`。待办(见 PLAN.md 第 12 节):"重投覆盖"上电策略对照、有负载下的延迟。

---

## exp5:固定 HMX Corner 对真实 Prefill 延迟的影响

**目的**: 一次运行固定一个 HMX corner,测该次完整 Prefill 的 HMX 实际频率、HMX calls、HMX busy、Prefill 墙钟时间,以及 `Prefill - HMX Busy` 的 non-HMX 时间,判断 HMX 降频对真实 Prefill 延迟的影响。

**做了什么**: 目前只有一份详细的 `PLAN.md`(设计了 corner 枚举/去重、编译期注入 corner、双路频率读回交叉检查、统计边界与校验口径),尚未写代码。

**进度(未开始)**: 仅计划,未实现、未构建、未运行。
