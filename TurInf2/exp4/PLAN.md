# TurInf2/exp4: HMX 直接投票频率的粒度与生效延迟实测计划

日期: 2026-12-29

## 1. 实验目的

回答两个问题(与推理解耦,只在上电后的 HMX 上孤立测量):

1. **粒度(granularity)**: 通过 `HAP_power_set_HMX_v2` 的 `freq_mhz` 字段直接投一个 MHz 值 V,读回的 `HAP_power_get_hmx_core_clk_Freq` 实际落在多少 Hz。即「投 500 MHz 到底读回 500 还是 506」这件事的完整量化: 投票值 -> 实际读回值的映射、离散档位表、取整方向(floor / ceil / nearest)、以及是否存在迟滞。

2. **生效延迟(latency)**: 从发出 `freq_mhz` 投票到 HMX 读回频率真正发生跳变,延时是多少。同时分别测升频(低->高)和降频(高->低),判断是否不对称。

## 2. 背景与既有结论(不重复论证,直接引用)

来自 `TurInf2/exp1` 的 `FREQ_OBSERVATION.md`、`DESIGN_DVFS.md`、`DCVS_HMX_RESULTS.md`:

- 当前实验机 PLR110 / SM8845 / Hexagon **v81** 上,HMX 有独立时钟,`HAP_power_get_hmx_core_clk_Freq` 可读回且独立于 core。
- `HAP_power_set_HMX_v2` 提供三种互斥投法: `pick_default`(跟随 core)、`target_corner`(按电压角)、`freq_mhz` / `floor_freq_mhz`(直接填 MHz)。本实验只测最后一种。
- 已知的 HMX 角->档位表(仅 `target_corner` 路径): 268.8 / 576 / 1036.8 / 1209.6 / 1440 / 1574.4 / 1843.2 MHz。`freq_mhz` 路径的落点从未实测,`FREQ_OBSERVATION.md` 第 7 节已列为待办。
- core 的 DCVS 爬一档约 50ms 量级; 但「直接投票 -> 生效」的延迟从未单独测过,这是 `DESIGN_DVFS.md` 里唯一缺的关键数字。
- `HAP_power.md` 明文: `target_corner` 路径在 `HAP_power_set` 返回时频率「已同步设置完成」; `freq_mhz` 路径是否同步未知,需要实测。
- `freq_mhz` 的语义(`HAP_power.h`): `freq_mhz` 跨 client 会聚合; `final = max(聚合 freq_mhz, floor_freq_mhz)`。同一 client 重复投票是「替换」还是「只升不降」,SDK 未写死,由实验回答。

## 3. 测量对象、边界与公式

### 3.1 粒度(投票值 -> 实际读回值)

- 测量对象: 对每个投票值 `V`(MHz),先 `HAP_power_set`(freq_mhz=V),等稳定后读 `HAP_power_get_hmx_core_clk_Freq`,记录 `(V, set_err, actual_hz, read_err)`。
- 起点/终点: 起点是「实验线程第一次投票」,终点是「完成升序 + 降序两遍扫描并打印 `EXP4_SWEEP_END`」。窗口内不做任何推理 kernel,HMX 空闲。
- 派生量:
  - `distinct_bins`: 本次扫描中读回值去重后的个数(可达离散档)。
  - 映射表: 每个 distinct 档位对应的投票值区间。
  - 取整方向: 对每段区间,判断「实际 >= 投票」(ceil)、「实际 <= 投票」(floor)还是「最接近」(nearest)。
  - `hysteresis`: 升序扫描与降序扫描在相同投票值下的读回是否一致(不一致说明存在迟滞或「只升不降」的 max-hold)。

### 3.2 生效延迟(投票 -> 读回跳变)

单次重复(单线程,全部 DSP 侧,无 FastRPC 往返):

```
1. vote(freq_mhz = F_low);  sleep(SETTLE_US)
2. f_low_actual = read_hmx();          // 稳定后确认当前档位
3. t0 = qtimer();                       // 投票前
4. err = HAP_power_set(ctx, req{F_low -> F_high});
5. t1 = qtimer();                       // 投票返回后
6. loop:
       f = read_hmx(); t = qtimer();
       if f != f_low_actual: t2 = t; break;
       if t - t0 > LAT_TIMEOUT: timeout = 1; break;
7. 记录方向、t0/t1/t2、f_low_actual、f_high_actual
```

派生量(单位 us,由 qtimer tick / 19.2e6 换算):

```
vote_us   = t1 - t0        # HAP_power_set 调用本身耗时(同步部分)
settle_us = t2 - t1        # 返回后到读回跳变的额外等待(异步部分)
total_us  = t2 - t0        # 投票 -> 生效 总延迟
poll_cost_us = 循环内平均相邻两次 read_hmx 的间隔   # 测量分辨率下限
```

`vote_us` 与 `settle_us` 的拆分直接回答「卡在同步投票还是异步生效」: 若 `settle_us ~ 0` 且 `vote_us` 主导,说明 `freq_mhz` 与 `target_corner` 一样是同步生效; 若 `settle_us` 显著,则存在异步聚合/切钟延迟。

### 3.3 时钟与单位

- 时间戳只用 `HAP_perf_get_qtimer_count()`(19.2 MHz、跨 sleep 连续、52.083 ns/tick),与 exp1/exp2 一致,避免混用 pcycles/墙钟。
- 原始 tick 与换算后的 us 都保留(经验原则 2.6 / 2.7)。
- 频率读回值以 Hz 为单位保留原值(如 `1036800000`),分析时再转 MHz。

## 4. 复用点

| 复用点 | 位置 | 复用方式 |
|---|---|---|
| HMX 上电 + `HAP_power_set_HMX_v2` 路径 | `ggml/src/ggml-hexagon/htp/main.c:652-675` | 上电时触发实验线程; 投票上下文复用同一 `htp_context` |
| 频率读回封装 | `ggml/src/ggml-hexagon/htp/main.c:861-870`(`htp_read_freq`) | 实验内部直接调 `HAP_power_get(NULL, &resp)` |
| DSP 线程 + qtimer 模式 | `ggml/src/ggml-hexagon/htp/main.c:891-910`(`htp_freq_thread`) | 实验线程照抄其线程创建/栈分配方式 |
| forced-include 钩子 | `TurInf2/exp2/htp/hmx-power-hook.h` | 复刻: 只对 `main.c` 注入 `#define HAP_power_set exp4_hap_power_set` |
| 源文件覆盖构建 | `TurInf2/exp2/CMakeLists.txt` + `htp/inject.cmake` | 复刻 ExternalProject 拷贝 `htp/` 并替换文件的方式 |
| 宿主程序(会话载体) | `TurInf2/exp1/main.cpp` | 复用「加载模型即拉起 HTP session + HMX 上电」的最小写法,但不做 decode |
| adb + logcat 采集与校验 | `TurInf2/exp1/run-dcvs.sh` / `TurInf2/exp2/run.sh` | 复刻部署、运行、抓 DSP logcat、结束标记校验 |
| SDK 投票/读回定义 | `HAP_power.h`:`HAP_power_hmx_payload_v2`、`HAP_power_get_hmx_core_clk_Freq` | `freq_mhz` / `floor_freq_mhz` 字段,`clkFreqHz` 读回 |

## 5. 目录结构

```text
TurInf2/exp4/
├── PLAN.md                 # 本文档
├── CMakeLists.txt          # 宿主 demo target + HTP skel 源覆盖构建(复刻 exp2)
├── main.cpp                # 只加载模型拉起 session,不 decode,睡足够长后退出
├── build.sh                # 交叉编译(复刻 exp2/build.sh)
├── run.sh                  # 部署 + 运行 + 抓 DSP logcat + 提取 EXP4 行 + 校验
├── analyze.py              # 解析 DSP log -> sweep CSV + latency CSV + 汇总
├── htp/
│   ├── hmx-power-hook.h    # forced include: 重定向 HAP_power_set + 声明 wrapper
│   ├── hmx-freq-exp.c      # wrapper 实现 + 实验线程(粒度扫描 + 延迟测量)
│   ├── CMakeLists.txt      # 拷贝的原生 htp CMakeLists,追加 hmx-freq-exp.c
│   └── inject.cmake        # 只对 main.c 加 -include hmx-power-hook.h
└── results/                # 原始 log / dsp log / csv(不入库)
```

`results/` 与 `pkg-exp4/`、`build-snapdragon-exp4/` 为本地生成物,不纳入版本控制。

## 6. 编译时组合方式(复刻 exp2,不改原生代码)

1. 根 `CMakeLists.txt` 只在 `LLAMA_BUILD_EXAMPLES` 分支加一行 `add_subdirectory(TurInf2/exp4)`。
2. `exp4/CMakeLists.txt`:
   - 创建并安装宿主 `llama3-hmx-freq-demo`,链接 `llama`。
   - `file(COPY)` 把原生 `ggml/src/ggml-hexagon/htp/` 拷到 `htp-source`,再用 exp4 的 `htp/hmx-freq-exp.c`、`htp/CMakeLists.txt`、`htp/hmx-power-hook.h` 覆盖/新增对应文件。
   - 对每个 `GGML_HEXAGON_HTP_ARCHS` 建 `htp-exp4-${V}` ExternalProject,沿用原生 toolchain/IDL/SWIV/install,并通过 `CMAKE_PROJECT_INCLUDE=inject.cmake` 只对 `main.c` 注入钩子。
3. `htp/inject.cmake`: 只对 `main.c` `set_property(... COMPILE_OPTIONS -include .../hmx-power-hook.h)`。
4. `hmx-power-hook.h`:
   ```c
   #include <HAP_power.h>
   int exp4_hap_power_set(void * ctx, HAP_power_request_t * request);
   #define HAP_power_set exp4_hap_power_set
   ```
   宏只作用于 `main.c`; `hmx-freq-exp.c` 里调用的是真实 `HAP_power_set`,不会递归。

### 6.1 wrapper 的关键行为

`exp4_hap_power_set` 转发所有请求,并在识别到 **HMX 上电** 时触发实验:

- 若 `type == HAP_power_set_HMX_v2` 且 `set_power && power_up`:
  - 记录 `g_ctx = ctx`(实验线程投票用的同一 power client)。
  - 把本次请求的 `set_clock` 清零后再转发,即**上电时不给 HMX 投时钟**(由 `set_clock=FALSE` 走「默认最低档」),让 HMX 时钟完全交给实验线程独占控制,避免与初始 `target_corner`/`pick_default` 投票互相干扰。
  - 创建实验线程(低优先级,栈用 memalign 分配,模式照抄 `htp_freq_thread`)。
- 其余请求(含 `HAP_power_set_HMX_v2` 的后续时钟投票)原样转发。

> 说明: 若转发后 `HAP_power_set` 返回失败,按原生逻辑返回错误,不吞错。

### 6.2 实验线程(main.c 之外的独立 .c,无钩子宏)

实验线程等待一个稳定延迟(默认 500ms,等 `htp_iface_start` 完成其余初始化并让时钟稳定)后,依次执行:

1. **粒度扫描**(先跑,为延迟测试选两个相距足够远的实际档位):
   - 投票值范围 `[SWEEP_MIN, SWEEP_MAX]`(默认 100..1900 MHz),步长 `SWEEP_STEP`(默认 25 MHz)。
   - 每个值: `memset(&req,0,...)` -> `req.type=HAP_power_set_HMX_v2` -> `set_clock=TRUE, pick_default=FALSE, target_corner=0, min_corner=0, max_corner=0, perf_mode=HAP_CLK_PERF_HIGH, freq_mhz=V, floor_freq_mhz=0` -> `HAP_power_set(g_ctx, &req)` -> sleep(`SWEEP_SETTLE_US`,默认 30ms) -> 读回。
   - 先升序、再降序各一遍,检测迟滞/只升不降。
2. **延迟测量**:
   - 从扫描结果里选两个读回值相距最远(或指定)的档,如 F_low=300、F_high=1700。
   - 每个方向重复 `LAT_REPS`(默认 30)次,按 3.2 节协议打点。
3. 打印 `EXP4_SWEEP_END`、`EXP4_LAT_END`、`EXP4_HMX_EXP_END`。

所有投票/读回 `#if __HVX_ARCH__ >= 75` 门控; v73 及以下 `freq_mhz` 会返回 `AEE_EBADPARM`,实验不适用。

## 7. 实验输入与配置

| 项目 | 值 |
|---|---|
| 设备 | adb 连接 PLR110,SM8845,Hexagon v81,cDSP `nsp1000` |
| 宿主行为 | 加载 `Llama-3.2-1B-Instruct-f16.gguf`(`-ngl 99`)拉起 session,**不 decode**,睡 `HOST_SLEEP_US`(默认 20s)后退出 |
| power mode | `burst`(core/bus 钉死、DCVS 关,HMX 上电时钟被 wrapper 剥离) |
| 环境变量 | 复用 `GGML_HEXAGON_DEVICES=HTP0`、`GGML_HEXAGON_POWER_MODE=burst`; 实验参数用编译期默认值,后续可加 env 覆盖 |
| 重复次数 | 扫描: 1 次升序 + 1 次降序(1 pass); 延迟: 每方向 30 次; 整体至少 3 次独立运行 |
| 采样/插桩 | 不启用 `GGML_HEXAGON_FREQ_SAMPLE`、不开 trace,减少干扰 |

## 8. 输出格式

DSP 侧用 `FARF(ALWAYS, ...)` 输出机器可解析行(exp2 用 `FARF(ERROR)` 保证必达 logcat,此处 `ALWAYS` 已足够且语义更清晰; 实现时若担心被过滤可改用 `ERROR`)。

粒度扫描(每投票一行):

```text
EXP4_SWEEP pass=up vote_mhz=1000 actual_hz=1036800000 set_err=0 read_err=0
```

延迟测量(每重复一行):

```text
EXP4_LAT dir=up from_mhz=300 to_mhz=1700 from_hz=268800000 to_hz=1843200000 vote_us=42 settle_us=3100 total_us=3142 poll_cost_us=8 timeout=0
```

汇总:

```text
EXP4_SWEEP_END passes=2 values=146 distinct_bins=7 monotonic=1 hysteresis=0
EXP4_LAT_END reps_up=30 reps_down=30 med_up_us=3142 med_down_us=980 min_up_us=... max_up_us=... timeout_up=0 timeout_down=0
EXP4_HMX_EXP_END status=0
```

宿主侧(`main.cpp`)结束输出 `EXP4_HOST_END status=0`。

`run.sh` 抓取 DSP logcat 存为 `results/hmx-freq-<ts>-dsp.log`,并校验 `EXP4_HMX_EXP_END status=0` 存在。`analyze.py` 解析 EXP4 行,产出:

```text
sweep.csv    : pass,vote_mhz,actual_hz,actual_mhz,set_err,read_err
latency.csv  : dir,from_mhz,to_mhz,vote_us,settle_us,total_us,poll_cost_us,timeout
summary.csv  : 每轮 distinct_bins / 映射区间 / 取整方向 / 迟滞 / 延迟中位数与范围
```

原始 log 只追加归档,不用后处理结果覆盖(经验原则 2.10)。

## 9. 验证方法与失败条件

每次运行必须满足:

1. 宿主进程返回 0,`RAW_LOG` 含 `EXP4_HOST_END status=0`,DSP log 含 `EXP4_HMX_EXP_END status=0`。
2. `EXP4_SWEEP_END` 的 `values > 0`,且 `distinct_bins >= 2`(证明投票确实改变读回值; 若 `distinct_bins == 1` 属于「投票无效果」,记为发现而非正常 0)。
3. 所有 `actual_hz > 0`,`set_err`/`read_err` 记录完整。
4. 升序扫描的读回值对投票值单调不减; 违反则说明存在聚合/夹持,记入 `monotonic=0` 并保留原始数据(不能当作正常成功)。
5. 延迟测量: `timeout == 0` 的重复次数 >= 一半,否则该方向结论不可靠; 每个 `total_us >= vote_us`、`total_us >= settle_us`。
6. 不变量: `0 <= vote_us <= total_us`、`0 <= settle_us <= total_us`、`poll_cost_us > 0`、`qtimer` 单调。

不满足任一条,该轮不计入正式结果,保留原始日志并返回非零(经验原则 2.9)。

## 10. 已知限制与风险

- **读回值可能被电源管理器异步更新**: 测到的是「读回值发生跳变」的延迟,严格说等于用户可观测到的生效延迟; 硬件切钟若早于读回更新,本实验观测不到,报告里要写清口径。
- **`HAP_power_get` 是系统调用**: 其单次耗时是延迟测量的分辨率下限,`poll_cost_us` 会显式报告。若真实延迟小于 poll 成本,只能给「<= poll_cost_us」的上界。
- **同一 client 重复投票的语义未定**: 可能是替换、可能是 max-hold。扫描会同时跑升/降序并用 `monotonic`/`hysteresis` 捕获,结论只适用于本设备+固件。
- **空载延迟 != 负载延迟**: 本实验 HMX 空闲,测得的是安静环境延迟; 有推理 kernel 并发时可能因争用/聚合而不同,列为后续实验。
- **`freq_mhz` 聚合语义**: 文档称「跨 client 聚合」,若系统里还有其它 HMX 投票 client(如其它 DSP 应用),读回值可能不是本实验单独投票的结果。设备上尽量只跑本实验进程。
- **源覆盖维护成本**: 与 exp2 相同,`hmx-freq-exp.c`/`CMakeLists.txt` 是基于当前原生的实验副本,上游 `main.c`/`htp/CMakeLists.txt` 变更需同步复核。

## 11. 待确认的设计决策(实现前请拍板)

1. **宿主载体**: 用「加载 1B 模型、不 decode」拉起 HTP session(推荐,改动最小、复用 exp1),还是做无模型的直接 FastRPC session(更纯但要多写一层 session 拉起)。默认选前者。
2. **上电时钟策略**(已定): 先做「清零」——wrapper 在上电时把 `set_clock` 清零,实验线程独占 HMX 时钟控制。「重投覆盖」(保留初始时钟投票、靠实验线程重投 `freq_mhz` 覆盖)作为对照实验列入 TODO,两者实际效果差异正是要观测的点。
3. **扫描/延迟参数默认值**: 扫描 100..1900 MHz / 步长 25 MHz、settle 30ms; 延迟 30 次/方向、F_low/F_high=300/1700 MHz。是否需要更细粒度或更大范围。
4. **结果落地**: DSP 走 FARF->logcat(推荐,零 IDL/宿主改动),还是加新 FastRPC 方法回传(更结构化但需改 IDL + 宿主 ggml-hexagon.cpp)。

确认后进入第二步: 搭 `CMakeLists.txt` / `main.cpp` / `hmx-freq-exp.c` 的最小闭环,先证明粒度扫描数据能完整落盘,再补延迟测量与汇总。

## 12. 后续待办 (TODO)

- **重投覆盖对照**: 增加第二种上电策略「保留初始 HMX 时钟投票(不清零),靠实验线程重投 `freq_mhz` 覆盖」,与「清零」跑同样的扫描 + 延迟,对比两者实际效果差异(读回是否都随投票移动、降频是否都生效、延迟是否相同)。
- **负载下的延迟**: 实验线程投票期间并发跑一个 trivial HMX/HVX kernel,测量有负载时的生效延迟,与空载对照。
- **FastRPC 结构化回传**: 若 FARF -> logcat 出现丢行或「扫描被截断」,升级为新增 FastRPC 方法同步回传,顺带解决宿主-DSP 完成握手。
