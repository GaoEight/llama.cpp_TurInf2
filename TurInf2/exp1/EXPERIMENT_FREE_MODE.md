# 实验:free 模式(DVFS 解锁)与 NPU 频率控制

日期: 2026-12-24

本文记录「free 模式」实验:解开后端的频率钉死配置,观察 Q6 core / HMX 频率能否随负载动态调节,以及频率对推理性能的影响。

---

## 1. 背景与目标

前一次 balanced 模式实验发现频率全程恒定(core 1.5936 GHz、hmx 1.5744 GHz),原因是后端 power profile 默认:

1. `sleep_disable = TRUE`(禁止低功耗/睡眠态)
2. `core_target_corner = max_corner`(目标角投到最高)
3. HMX `min = max = target`(彻底钉死)

本实验新增一个 `free` power mode,解开这三点,验证:

- core 是否有动态 DVFS,能否随负载爬升;
- HMX 是否有独立 DVFS;
- 频率放开后对推理性能(t/s)的影响,从而判断「优化空间」。

---

## 2. 实验环境

| 项目 | 值 |
|---|---|
| 设备 | OnePlus 一加 Ace 6T,SoC SM8845,Hexagon v81,cDSP |
| 模型 | Llama-3.2-1B-Instruct-f16(1B) |
| 采样 | 路线 A:DSP 侧 1ms 采样线程(`GGML_HEXAGON_FREQ_SAMPLE=1`) |
| 推理参数 | `-ngl 99 -n 64 -p "Hello, my name is"` |

---

## 3. free 模式实现

### 3.1 新增 power mode

- `htp/htp-ops.h`:枚举新增 `HTP_POWER_MODE_FREE = 8`。
- `ggml-hexagon.cpp`:`htp_power_mode_names[]` 新增 `{ "free", HTP_POWER_MODE_FREE }`。
- `htp/main.c`:`htp_power_profiles[]` 新增 free 配置项。

### 3.2 free 模式的配置语义

```c
[HTP_POWER_MODE_FREE] = {
    .dcvs_enable        = TRUE,
    .bus_min_corner     = SVS2,  .bus_max_corner = TURBO_PLUS,  .bus_target_corner  = SVS2,
    .core_min_corner    = SVS2,  .core_max_corner = TURBO_PLUS,  .core_target_corner = SVS2,
    .sleep_disable      = FALSE,            // 关键:允许低功耗
    .hmx_...            = 0,                // 见下
    .hmx_pick_default   = TRUE / (第一版为 FALSE + target=MIN_SVS),
};
```

相对 balanced 的三处关键差异:

1. `sleep_disable = FALSE`:允许 DSP 进入低功耗态(之前是 TRUE)。
2. `core_target_corner = SVS2`(最低):目标角落到最低,给 DCVS 留出「负载高时升频」的空间(之前 target=max)。
3. HMX 处理方式两版(见下)。

### 3.3 HMX 的两种放开方式

| 版本 | HMX 配置 | 结果 |
|---|---|---|
| free(第一版) | `target_corner = MIN_SVS` + `perf_mode = HIGH` | HMX 钉在 268.8 MHz |
| free2(第二版) | 新增 `hmx_pick_default = TRUE`(跟随「投票的 core 角」取默认 HMX 时钟) | HMX 钉在 576 MHz |

为支持 `pick_default`,`htp_power_profile` 结构体新增 `hmx_pick_default` 字段,`htp_iface_start` 的 HMX 投票逻辑相应分支:

```c
request.hmx_v2.pick_default = pwr->hmx_pick_default;
if (!pwr->hmx_pick_default) {
    request.hmx_v2.target_corner = pwr->hmx_target_corner;
    request.hmx_v2.min_corner    = pwr->hmx_min_corner;
    request.hmx_v2.max_corner    = pwr->hmx_max_corner;
    request.hmx_v2.perf_mode     = pwr->hmx_perf_mode;
}
```

---

## 4. 实验矩阵与结果

### 4.1 balanced(基线,频率钉死)

| 指标 | 值 |
|---|---|
| core 频率 | 1.5936 GHz 恒定 |
| hmx 频率 | 1.5744 GHz 恒定 |
| 解码 | 64 tokens / 3.69 s / **17.36 t/s** |
| 利用率 | 整体 58.3%(模型加载段 ~1.5%,推理段 ~93%) |

### 4.2 free(HMX target=MIN_SVS,钉低)

| 指标 | 值 |
|---|---|
| core 频率 | **576 / 806.4 / 979.2 / 1248 / 1382.4 MHz**(5 档,随负载爬升) |
| hmx 频率 | 268.8 MHz 恒定(被 target=MIN_SVS 钉死) |
| 解码 | 64 tokens / 31.67 s / **2.02 t/s** |
| 解码期 core 利用率 | ~20% |

### 4.3 free2(HMX pick_default=TRUE)

| 指标 | 值 |
|---|---|
| core 频率 | **576 / 806.4 / 979.2 / 1248 MHz**(4 档,随负载爬升) |
| hmx 频率 | 576 MHz 恒定(静态默认值) |
| 解码 | 64 tokens / 31.62 s / **2.02 t/s** |

### 4.4 采样间隔退化

free 模式下采样间隔从 ~1ms 退化到 ~5.96ms。原因:采样线程是低优先级(`main_prio+5`),推理 compute-bound 时被饿死。数据可用,但时间分辨率下降。

---

## 5. 关键发现

1. **core 有动态 DVFS,能爬升。** 解开 `sleep_disable` 后,core 频率从最低 576 MHz 随负载爬到 979/1248 MHz。证明之前「钉死」确由那三个配置造成。

2. **HMX 是「静态投票」,没有动态 DVFS。** 无论 `target_corner` 还是 `pick_default`,HMX 都只取一个静态值:
   - `target_corner = MIN_SVS` → 268.8 MHz;
   - `pick_default = TRUE` → 576 MHz(根据「投票的 core 角 SVS2」取默认,而非动态跟随 core 实际频率)。
   - 文档原意「follow Q6 core clock」是「按投票的 core 角取默认」,不是「实时跟随」。

3. **性能暴跌 ~8.6x,且与 HMX 具体值(268.8 vs 576)无关。** 说明 free 模式下瓶颈不在 HMX 频率,而最可能是**总线/DDR 频率**(free 模式把 bus 也投到 SVS2 最低)。matmul 是访存密集,总线低频直接卡死吞吐。

4. **「优化空间」有限。** 解码阶段是算力/访存密集,必须高频;当前 balanced「钉死高频」对持续推理反而是合理的。真正可省电的只有一次性模型加载那 ~2.3 秒(利用率 1.5%),对长时/多请求推理影响很小。

---

## 6. 结论

- **core 频率**:可通过 `sleep_disable=FALSE` + `target=min` 解锁 DVFS,但解码阶段会自动爬升、省电空间有限。
- **HMX 频率**:静态投票,无 DVFS,是比 core 更「硬」的静态配置。
- **总线频率**:疑似真正的性能瓶颈,需进一步隔离实验确认。
- **整体**:matmul 主导的 NPU 推理必须高频,「free DVFS」省电的代价是 ~8.6x 性能损失,不划算。

---

## 7. 数据产物(exp1/results/)

| 文件 | 说明 |
|---|---|
| `freq_samples-balanced.csv` | balanced 基线,5956 样本 |
| `freq_samples-free.csv` | free(HMX=268.8),5721 样本 |
| `freq_samples-free2.csv` | free2(HMX pick_default),5786 样本 |
| `freq-balanced-*.log` / `freq-free-*.log` / `freq-free2-*.log` | 各次实验日志 |

---

## 8. 后续(可选)

1. **隔离实验定位瓶颈**:free 模式下 HMX+总线钉高、只让 core 爬升;再反过来 core 钉高、只让 HMX/总线变化,量化各自对 t/s 的贡献。
2. **提高采样线程优先级**,恢复 1ms 采样分辨率(或改由 core 忙闲自适应)。
3. **HMX 真正的动态行为**:若需 HMX 随负载变化,可能需要直接 `freq_mhz` 投票 + 上层调度,SDK 无 HMX 自动 DVFS。
