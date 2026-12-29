# exp4 实验报告: HMX 直接投票频率的粒度与生效延迟

日期: 2026-12-29
分支: `exp4`(基于同步后的 `origin/master`)

---

## 摘要

在 SM8845 / Hexagon v81(PLR110)上,通过 `HAP_power_set_HMX_v2` 的 `freq_mhz` 字段对 HMX 直接投频率,并读回 `HAP_power_get_hmx_core_clk_Freq`,得到:

1. **粒度**:投票值被**向上取整(ceil)到最近的离散档**。HMX 时钟只有 8 个可达档,投 500 MHz 实际读到 **576 MHz**,不是 506 MHz,也做不到几 MHz 的细粒度。
2. **生效延迟**:投票到读回跳变是**同步的,总延迟约 88~124 µs**(升频 ~120 µs,降频 ~88 µs),远小于 DCVS 闭环的 ~50ms 档位爬升。慢的是 DCVS 算法,不是硬件/固件投票地板。

---

## 1. 实验问题

1. `freq_mhz` 直接投票后,读回频率实际落在多少?投票对读回值的影响有多大、取整方向是什么、是否离散?
2. 从发出投票到频率生效(读回值跳变)的延迟有多高?升频与降频是否不对称?

测试与推理完全解耦:宿主只加载模型拉起 HTP session(触发 HMX 上电),不 decode,实验全部在 DSP 侧独立完成。

## 2. 环境与方法

| 项目 | 值 |
|---|---|
| 设备 | PLR110,SM8845,Hexagon v81,cDSP `nsp1000` |
| SDK | Hexagon SDK 6.4.0.1 |
| 宿主 | `Llama-3.2-1B-Instruct-f16.gguf`(-ngl 99),不 decode,睡 30s 后退出 |
| power mode | `burst`(core/bus 钉死、DCVS 关) |
| 上电策略 | **清零**:wrapper 在 HMX 上电时把 `set_clock` 清零,实验线程独占 HMX 时钟 |
| 投票 | `HAP_power_set_HMX_v2` + `freq_mhz`(`target_corner=0 / pick_default=FALSE / floor_freq_mhz=0 / perf_mode=HIGH`) |
| 读回 | `HAP_power_get_hmx_core_clk_Freq` |
| 时钟 | DSP `HAP_perf_get_qtimer_count`(19.2 MHz,52 ns/tick) |
| 结果通道 | DSP `FARF` -> logcat -> `analyze.py` -> CSV |

实现要点(不改原生代码,复刻 exp2 的源文件覆盖 + forced-include 钩子):

- `htp/hmx-power-hook.h`:对 `main.c` 注入 `#define HAP_power_set exp4_hap_power_set`。
- `htp/hmx-freq-exp.c`:wrapper 转发所有 `HAP_power_set` 调用;识别到 HMX 上电时把 `set_clock` 清零并启动实验线程(粒度扫描 + 延迟测量)。
- `main.cpp`:只加载模型拉起 session,不 decode。

## 3. 结果

### 3.1 粒度:投票值 -> 实际读回值

扫描 100..1900 MHz、步长 25 MHz,升序 + 降序各一遍。3 次独立运行结果完全一致:

```text
values=146 distinct_bins=8 monotonic=1 hysteresis=0
```

`monotonic=1`(读回随投票单调不减)且 `hysteresis=0`(升/降序落点一致),证明同一 client 重复投票是**替换**语义,不是"只升不降"的 max-hold。

**8 个可达离散档:**

| # | 读回频率 (MHz) |
|---|---:|
| 1 | 268.8 |
| 2 | 576.0 |
| 3 | **787.2** |
| 4 | 1036.8 |
| 5 | 1209.6 |
| 6 | 1440.0 |
| 7 | 1574.4 |
| 8 | 1843.2 |

其中 **787.2 MHz 是 exp1 用 `target_corner`(电压角)路径没测到的新档**——`freq_mhz` 直接投票能到达比电压角更细的档位。

**取整规则:ceil(向上取整到最近的档)**

实测映射(25 MHz 步长下的投票区间):

| 投票 freq_mhz (MHz) | 读回 (MHz) |
|---|---:|
| <= 268 | 268.8 |
| 269..576 | 576.0 |
| 577..787 | 787.2 |
| 788..1036 | 1036.8 |
| 1037..1209 | 1209.6 |
| 1210..1440 | 1440.0 |
| 1441..1574 | 1574.4 |
| >= 1575 | 1843.2(饱和到最高档) |

即:`actual = 最小的 >= vote 的 clock-plan 档`。投票超过最高档 1843.2 MHz 后饱和在 1843.2 MHz。

> 直接回答"投 500 到多少":500 落在 269..576 区间,向上取整到 **576 MHz**。粒度是 8 个离散 PLL 档(相邻间隔约 134~307 MHz),不是几 MHz 的连续细粒度。

### 3.2 生效延迟:投票 -> 读回跳变

用 300 MHz <-> 1700 MHz 来回跳(两档相距最远),每方向 30 次、共 3 轮,全部 `timeout=0`。单次 `HAP_power_get` 读回开销 `poll_cost_us=1 µs`,分辨率足够。

| 方向 | vote_us(调用内) | settle_us(返回后) | total_us(总) |
|---|---:|---:|---:|
| 升频 300->1700 | ~116-122 µs | ~2 µs | ~118-124 µs |
| 降频 1700->300 | ~85-91 µs | ~2 µs | ~86-95 µs |

三轮延迟中位数:

| 轮次 | 升频中位数 | 降频中位数 |
|---|---:|---:|
| run 1 | 120 µs | 88 µs |
| run 2 | 121 µs | 89 µs |
| run 3 | 120 µs | 88 µs |

结论:

1. **`freq_mhz` 是同步生效的**。`settle_us ~ 2 µs`(基本等于轮询循环检测到跳变的固有延迟),说明 `HAP_power_set` 返回时 HMX 时钟已经切好,与 `HAP_power.md` 对 `target_corner`"synchronously in the API context"的描述一致,`freq_mhz` 同样适用。
2. **总延迟约 88~124 µs**,几乎全部落在 `HAP_power_set` 调用本身(`vote_us`)。
3. **升频比降频慢约 32 µs**(120 vs 88 µs),符合"升频要先抬电压、降频先降频再降压"的预期。

## 4. 结论与意义

- **投票 -> 生效延迟是 ~100 µs 量级,不是 ms 量级。** 这直接修正了 exp1 里"core DCVS 爬一档 ~50ms"的观察:那 50ms 是 DCVS 闭环控制算法的策略慢(保守防震荡),不是硬件/固件投票的地板。
- **HMX 调频地板 = 8 档 + ~100 µs 切换。** 因此 HMX 一侧可以做到 token 级(几十 ms)甚至更细的定频调度,但可选频率只有 8 个离散档,不能连续。
- 实测推翻"投 500 -> 506 MHz"的猜想:实际是 ceil 到 576 MHz,粒度比想象粗得多。

## 5. 复现

```bash
HTP_ARCHS=v81 ./TurInf2/exp4/build.sh
./TurInf2/exp4/run.sh
python3 TurInf2/exp4/analyze.py TurInf2/exp4/results
```

`results/summary.csv` 汇总三轮;`results/*-sweep.csv` 与 `results/*-latency.csv` 保存逐点原始数据。

## 6. 限制与后续

- 结论只适用于本设备(v81 / SM8845)+ 固件组合。
- 测量的是"读回值跳变"的延迟 = 用户可观测到的生效延迟;`settle_us ~ 2µs` 说明读回几乎即时。
- 空载测量:HMX 空闲、无推理 kernel 并发。有负载时的延迟可能不同。
- 上电策略为"清零";**重投覆盖**对照、**有负载下的延迟**见 `PLAN.md` 第 12 节 TODO。
