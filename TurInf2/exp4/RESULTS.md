# exp4 HMX 直接投票频率的粒度与生效延迟结果

日期: 2026-12-29

实验设计与测量口径见 `PLAN.md`。本结果来自 3 次独立运行,原始日志与 CSV 在 `results/`。

## 1. 环境

| 项目 | 值 |
|---|---|
| 设备 | PLR110,SM8845,Hexagon v81,cDSP `nsp1000` |
| 宿主 | 加载 `Llama-3.2-1B-Instruct-f16.gguf`(-ngl 99),不 decode |
| power mode | `burst`(core/bus 钉死、DCVS 关) |
| 上电策略 | 清零:wrapper 在 HMX 上电时把 `set_clock` 清零,实验线程独占 HMX 时钟 |
| 投票方式 | `HAP_power_set_HMX_v2` 的 `freq_mhz`,每次 `target_corner=0 / pick_default=FALSE / floor_freq_mhz=0` |
| 读回 | `HAP_power_get_hmx_core_clk_Freq` |

## 2. 粒度:投票值 -> 实际读回值

扫描 100..1900 MHz、步长 25 MHz,升序 + 降序各一遍。3 次运行结果完全一致:

```text
values=146 distinct_bins=8 monotonic=1 hysteresis=0
```

`monotonic=1`(读回值随投票单调不减)且 `hysteresis=0`(升/降序落点完全一致),说明同一 client 重复投票是「替换」语义,不是「只升不降」的 max-hold。

### 2.1 可达离散档(8 档)

| 读回频率 (MHz) |
|---:|
| 268.8 |
| 576.0 |
| 787.2 |
| 1036.8 |
| 1209.6 |
| 1440.0 |
| 1574.4 |
| 1843.2 |

其中 **787.2 MHz 是 exp1 用 `target_corner` 路径没测到的新档**。`freq_mhz` 直接投票能到达比电压角投票更细的档位。

### 2.2 取整规则:向上取整(ceil)到最近的档

实测映射(投票区间 -> 读回档):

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

这回答了「投 500 实际到多少」:500 会被向上取整到 **576 MHz**,不是 506。粒度不是几 MHz 的细粒度,而是这 8 个离散 PLL 档(相邻档间隔约 134~307 MHz)。

## 3. 生效延迟:投票 -> 读回跳变

延迟测量用 300 MHz <-> 1700 MHz 来回跳(两档相距最远),每方向 30 次,全部 `timeout=0`。单次 `HAP_power_get` 读回开销 `poll_cost_us=1 us`,分辨率足够。

| 方向 | vote_us(调用内) | settle_us(返回后) | total_us(总) | 总中位数 | 总范围 |
|---|---:|---:|---:|---:|---:|
| 升频 300->1700 | ~116-122 | ~2 | ~118-124 | 120 us | 118-124 us |
| 降频 1700->300 | ~85-91 | ~2 | ~86-95 | 88 us | 86-95 us |

三次运行的中位数:升频 120 / 121 / 120 us,降频 88 / 89 / 88 us,极稳定。

结论:

1. **`freq_mhz` 是同步生效的**。`settle_us ~ 2 us`(基本等于 0,是轮询循环检测到跳变的固有延迟),说明 `HAP_power_set` 返回时 HMX 时钟已经切好,与 `HAP_power.md` 对 `target_corner`「synchronously in the API context」的描述一致,`freq_mhz` 同样适用。
2. **总延迟约 88~124 us**,几乎全部落在 `HAP_power_set` 调用本身(`vote_us`)。
3. **升频比降频慢约 32 us**(120 vs 88 us),符合「升频要先抬电压、降频先降频再降压」的预期。

## 4. 对调频粒度的意义

- 「投票 -> 生效」延迟是 **~100 us 量级,不是 ms 量级**。这直接修正了 exp1 里「core DCVS 爬一档 ~50ms」的观察:那 50ms 是 DCVS 闭环控制算法的策略慢,不是硬件/固件投票的地板。
- HMX 的硬件地板只有 8 个离散档(ceil 取整),且切换约 100 us。因此 HMX 一侧**可以做到 token 级(几十 ms)甚至更细的定频调度**,但可选频率只有 8 档,不能连续。

## 5. 数据与复现

```bash
HTP_ARCHS=v81 ./TurInf2/exp4/build.sh
./TurInf2/exp4/run.sh
python3 TurInf2/exp4/analyze.py TurInf2/exp4/results
```

`results/summary.csv` 汇总三次运行;`results/*-sweep.csv` 与 `results/*-latency.csv` 保存逐点原始数据。

## 6. 限制

- 结论只适用于本设备(v81 / SM8845)+ 固件组合。
- 测量的是「读回值发生跳变」的延迟,等于用户可观测到的生效延迟;若硬件切钟早于读回更新,本实验测不到,但 `settle_us ~ 2us` 说明读回几乎即时。
- 空载测量:HXM 空闲、无推理 kernel 并发。有负载时的延迟可能不同(列入 PLAN.md 待办)。
- 上电策略为「清零」;「重投覆盖」对照见 PLAN.md TODO。
