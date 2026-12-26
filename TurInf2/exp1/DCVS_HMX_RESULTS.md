# exp1 HMX DCVS 实时频率实验结果

日期: 2026-12-26

本文记录重新配置 HMX DCVS 范围后的推理频率观测结果。实验设计、测量边界和公式见 `PLAN_DCVS_HMX.md`。旧文档和旧数据未修改，新数据位于 `results/dcvs-hmx/`。

## 1. 实验配置

| 项目 | 值 |
|---|---|
| 设备 | PLR110，SM8845，Hexagon v81，cDSP `nsp1000` |
| 模型 | `Llama-3.2-1B-Instruct-f16.gguf` |
| prompt | `TurInf2/test_prompt/1.txt` 完整内容，1626 个输入 token |
| 推理参数 | `-ngl 99 -n 64`，greedy sampler |
| 采样 | DSP 侧线程，目标周期 1 ms，Core/HMX/QTimer/pcycles |
| 正式实验 | Balanced、Free、Free-HMX-DCVS 各 3 次，共 9 次 |
| 实现检查点 | commit `01a713e8e` |

新增的 `free-hmx-dcvs` 使用：

```c
.dcvs_enable       = TRUE,
.sleep_disable     = FALSE,
.hmx_pick_default  = FALSE,
.hmx_target_corner = HAP_DCVS_EXP_VCORNER_MIN_SVS,
.hmx_min_corner    = HAP_DCVS_EXP_VCORNER_MIN_SVS,
.hmx_max_corner    = HAP_DCVS_EXP_VCORNER_MAX,
.hmx_perf_mode     = HAP_CLK_PERF_HIGH,
```

Core 和 Bus 的 min/max/target 与旧 `free` 完全一致。HMX 请求通过已有的 `HAP_power_set_HMX_v2` 路径提交；请求失败会使 session 启动失败。9 次正式运行均进入预期 power mode，完成 64 tokens，并通过结束标记、CSV 写入标记、字段完整性、正频率和 QTimer 单调性检查。

## 2. 汇总结果

下表来自 `results/dcvs-hmx/aggregate.csv`。换档次数为单次运行相邻样本发生变化的次数，中位数基于 3 次运行。

| Power mode | Core 观测档位 (MHz) | Core 换档中位数 | HMX 观测档位 (MHz) | HMX 换档 | Decode t/s 中位数 | t/s 范围 |
|---|---|---:|---:|---:|---:|---:|
| `balanced` | 1593.6 | 0 | 1574.4 | 0 | 13.59 | 13.58-13.68 |
| `free` | 576 / 806.4 / 979.2 / 1248 / 1382.4 / 1593.6 / 1708.8 | 132 | 576 | 0 | 1.93 | 1.93-1.94 |
| `free-hmx-dcvs` | 576 / 806.4 / 979.2 / 1248 / 1382.4 / 1593.6 / 1708.8 | 138 | 268.8 | 0 | 1.85 | 1.85-1.87 |

逐次 decode 结果：

| Power mode | Run 1 | Run 2 | Run 3 |
|---|---:|---:|---:|
| `balanced` | 13.68 t/s | 13.58 t/s | 13.59 t/s |
| `free` | 1.94 t/s | 1.93 t/s | 1.93 t/s |
| `free-hmx-dcvs` | 1.85 t/s | 1.85 t/s | 1.87 t/s |

采样窗口从 HTP session 启动到推理结束后的 CSV 回读，包含模型加载、prefill 和 decode。每次正式运行约 7149-8959 个样本，逐次样本数、QTimer 时长、Core 活跃比例和原始文件映射见 `results/dcvs-hmx/summary.csv`。

## 3. 频率状态结论

### 3.1 Core 的实时 DCVS 已确认

两种 Free 配置在每次完整推理中都覆盖 7 个 Core 档位，并发生 130 次以上换档。Balanced 则始终固定于 1593.6 MHz。该对照直接证明当前采样链路能观察到实时 DCVS，Core 的频率变化不是启动时一次读数造成的假象。

### 3.2 明确配置 HMX DCVS 范围后，HMX 读回频率仍固定

新配置不再使用 `pick_default`，而是提交 `MIN_SVS..MAX` 的 HMX DCVS 范围和 `MIN_SVS` 目标角。三次运行的 HMX 全部样本均为 268.8 MHz，换档次数均为 0。旧 Free 的 HMX 同样固定，为 576 MHz。

因此，本次设备、固件和投票组合下，实验现象是：

> Core 由 DCVS 实时换档；HMX 请求成功，但 HMX 读回频率保持在目标低档，未观察到自动换档。

这修正了旧实验的机制描述：HMX 定频现象在显式提供 DCVS min/max 范围后依然存在。结果仅说明本次平台与配置没有产生可观测的 HMX 动态调频，不扩展为所有 Qualcomm 平台均不支持 HMX DCVS。

### 3.3 性能差异不能单独归因于 HMX

`free-hmx-dcvs` 的 HMX 为 268.8 MHz，旧 Free 为 576 MHz，但 decode 中位数仅从 1.93 变为 1.85 t/s。两种配置的 Core/Bus 投票相同，且 Bus 仍从 SVS2 起步。Balanced 同时提高 Core、HMX 和 Bus 配置，因此其约 13.59 t/s 的结果不能用于分离单个频率域的贡献。

本实验没有 Bus 当前频率读数，不据此断言 Bus 是唯一瓶颈。

## 4. 代码与复现

实现复用现有后端 power profile 和频率采样通道：

- `ggml/src/ggml-hexagon/htp/htp-ops.h`：新增 `HTP_POWER_MODE_FREE_HMX_DCVS`。
- `ggml/src/ggml-hexagon/ggml-hexagon.cpp`：注册 `free-hmx-dcvs` 名称。
- `ggml/src/ggml-hexagon/htp/main.c`：新增 HMX DCVS profile，旧 `free` 保持不变。
- `TurInf2/exp1/main.cpp`：新增 `EXP1_INFERENCE_END status=0` 成功标记。
- `TurInf2/exp1/run-dcvs.sh`：固定 prompt、部署、重复运行、失败检查并拉取每轮 CSV。
- `TurInf2/exp1/analyze_dcvs.py`：生成逐次 `summary.csv` 和重复实验 `aggregate.csv`。

复现命令：

```bash
./TurInf2/exp1/build.sh
MODES='balanced free free-hmx-dcvs' REPEAT=3 ./TurInf2/exp1/run-dcvs.sh '' 64
python3 TurInf2/exp1/analyze_dcvs.py TurInf2/exp1/results/dcvs-hmx
```

设备上默认使用 `/data/local/tmp/llama.cpp/models/Llama-3.2-1B-Instruct-f16.gguf`。如需指定主机模型，将其路径作为 `run-dcvs.sh` 第一个参数。`ADB_SERIAL`、`RESULT_DIR`、`PROMPT_FILE` 等可通过环境变量覆盖。

## 5. 数据完整性与限制

- 4-token 冒烟测试单独保存在 `results/dcvs-hmx/smoke/`，未计入正式统计。
- 每轮原始推理日志、DSP logcat 和频率 CSV 均保留，不使用后处理结果覆盖原始数据。
- `core_busy_ratio` 只表示 Q6 Core 的周期活跃比例，不能解释为 HMX 利用率。
- 当前结果回答了“显式 HMX DCVS 范围下是否观察到实时换档”；HMX 主动频率调度仍需单独设计投票更新实验。
