# exp1 HMX DCVS 实时频率实验计划

日期: 2026-12-26

## 1. 实验问题

在 Core/Bus 的 DCVS 已开启且 HMX 使用独立时钟的 v81 设备上，为 HMX 设置明确的 DCVS corner 范围后，推理期间的 HMX 读回频率是否随时间变化？

本实验重新验证 HMX DCVS，不沿用旧 Free 实验中由 `target_corner=MIN_SVS` 或 `pick_default=TRUE` 得到的静态投票结论。

## 2. 对照配置

| 配置 | Core/Bus | HMX | 用途 |
|---|---|---|---|
| `balanced` | DCVS 开，目标角为最高档，禁止 sleep | min=max=target | 高频固定基线 |
| `free` | DCVS 开，目标角为 SVS2，允许 sleep | `pick_default=TRUE` | 旧 Free 静态投票对照 |
| `free-hmx-dcvs` | 与 `free` 相同 | target=MIN_SVS，min=MIN_SVS，max=MAX | 新 HMX DCVS 实验 |

新增配置复用现有 `htp_power_profile` 和 `HAP_power_set_HMX_v2` 路径，只在 session 启动时增加一组投票参数。`pick_default=FALSE`，避免走默认 HMX 时钟选择路径。

## 3. 测量边界与公式

- 测量对象：`HAP_power_get_clk_Freq` 和 `HAP_power_get_hmx_core_clk_Freq` 的读回值。
- 起点：HTP session 完成启动投票并创建频率采样线程。
- 终点：推理完成后的首次 CSV 回读，回读前停止采样线程。
- 窗口包含模型加载、prefill 和 decode；报告不将整段窗口解释为纯 decode。
- 时间戳统一使用 DSP QTimer，原始值和微秒换算值同时保留。

每个样本保存：

```text
qtimer_us,core_hz,hmx_hz,pcycles,qtimer
```

派生指标：

```text
duration_us = last_qtimer_us - first_qtimer_us
core_changes = Core 频率相对前一个有效样本发生变化的次数
hmx_changes  = HMX 频率相对前一个有效样本发生变化的次数
busy_ratio   = sum(delta_pcycles) / sum(delta_qtimer_seconds * core_hz)
```

`busy_ratio` 是 Q6 Core 周期活跃比例，不代表 HMX 利用率。性能数据取自同次运行日志中的 decode token 数和耗时。

## 4. 实验输入与重复次数

- 设备：adb 连接的 PLR110，Hexagon v81。
- 模型：`Llama-3.2-1B-Instruct-f16.gguf`。
- prompt：`TurInf2/test_prompt/1.txt` 的完整内容。
- 生成参数：`-ngl 99 -n 64`，greedy sampler。
- 每种配置正式运行至少 3 次；先以新配置做短链路冒烟验证。
- 所有运行使用相同模型、prompt、生成长度和构建产物。

## 5. 代码与数据组织

- 后端仅新增 `HTP_POWER_MODE_FREE_HMX_DCVS` 及对应 profile，旧 `free` 配置保持不变。
- `main.cpp` 增加成功结束标记，供运行脚本排除提前退出。
- `run-dcvs.sh` 负责部署、环境变量、重复运行、日志检查、CSV 拉取和失败处理。
- `analyze_dcvs.py` 使用 Python 标准库汇总每份原始 CSV，输出 `summary.csv`。
- 新数据写入 `results/dcvs-hmx/`，不覆盖旧日志和 CSV。
- 实验结果和结论写入独立文档 `DCVS_HMX_RESULTS.md`。

## 6. 验证与失败条件

每次运行必须满足：

1. adb 推理进程返回 0，且日志含 `EXP1_INFERENCE_END status=0`。
2. 日志含本次频率 CSV 写入记录，adb 拉取成功。
3. CSV 至少包含两个有效样本，QTimer 严格递增。
4. Core/HMX 读数均大于 0，且没有缺失字段。
5. 汇总中的样本数、时长、换档次数和 decode 性能可回溯到同一次原始日志与 CSV。

若新配置投票失败、采样失败或推理提前退出，本次运行不计入正式结果。

## 7. 已知限制

- 总线没有当前频率读回接口，因此不能仅凭本实验把性能差异归因于总线。
- 采样线程和频率 API 会引入观测开销，所有配置保持相同采样方式。
- HMX 是否换档由设备固件和聚合投票共同决定；结论只适用于本次设备与配置。
- `HAP_power_get` 读回的是离散档，分析关注落点、驻留分布和换档时刻，不假设连续调频。
