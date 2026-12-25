# exp1 实验计划:llama3.2 在 Hexagon NPU 上的推理 Demo

## 1. 目标

在 llama.cpp 现有推理框架之上,搭建一个最小可跑的 llama3.2 模型推理 Demo,
并让模型权重层卸载(offload)到 Hexagon NPU(HTP)后端执行,验证 NPU 推理链路
能跑通。这是 "TurInf2" 项目的第一个可行性实验(可行性 = 模型能在 HTP 上完成
一次完整的 prompt 解码 + 逐 token 生成,并打印出后端与性能信息)。

## 2. 复用的既有基础设施

本 Demo 尽量复用 llama.cpp 已有代码,不重复造轮子:

| 复用点 | 文件 | 说明 |
|---|---|---|
| 推理主循环模板 | `examples/simple/simple.cpp` | 最小推理 Demo,含 tokenize / decode / sample 全流程 |
| 构建模板 | `examples/simple/CMakeLists.txt` | `add_executable` + 链接 `llama` 库的最小写法 |
| 顶层构建 | `CMakeLists.txt`(根) | `add_subdirectory(ggml) -> src -> examples` 的构建顺序 |
| Hexagon 开关 | `ggml/CMakeLists.txt:273` | `option(GGML_HEXAGON ...)` |
| Hexagon 后端构建 | `ggml/src/ggml-hexagon/CMakeLists.txt` | 依赖 `HEXAGON_SDK_ROOT` / `HEXAGON_TOOLS_ROOT`,产出 `libggml-hexagon.so` + `libggml-htp-vNN.so` |
| 推理 API | `include/llama.h` | `llama_model_load_from_file` / `llama_init_from_model` / `llama_batch_ext` / `llama_process` |
| Hexagon 后端 API | `ggml/include/ggml-hexagon.h` | 后端自动注册,一般不需要直接调用 |
| 交叉编译编排 | `scripts/snapdragon/build.py` | Docker 化交叉编译(Android/Linux on Snapdragon) |
| 运行编排 | `scripts/snapdragon/run.py` | 部署 + 设备上运行 |
| 预设 | `CMakeUserPresets.json` | `arm64-*-snapdragon-*` 预设,已含 `GGML_HEXAGON=ON` |

## 3. 目录结构

```
TurInf2/exp1/
├── PLAN.md            # 本文档
├── main.cpp           # llama3.2 推理 Demo(基于 examples/simple)
├── CMakeLists.txt     # 构建配置(镜像 examples/simple/CMakeLists.txt)
├── build.sh           # 交叉编译脚本(设置 SDK 环境变量 + cmake 预设 + 编译 Demo)
└── run.sh             # 部署到设备并运行(设置 GGML_HEXAGON_DEVICES 等)
```

## 4. Demo 代码设计(main.cpp)

直接以 `examples/simple/simple.cpp` 为模板,保留其骨架,做最小改动:

1. **模型加载 + 卸载到 HTP**:
   ```cpp
   llama_backend_init();
   llama_model_params mp = llama_model_default_params();
   mp.n_gpu_layers = ngl;            // 默认 99,全部层卸载到 GPU(= HTP)
   llama_model * model = llama_model_load_from_file(model_path.c_str(), mp);
   ```
   `n_gpu_layers` 为正是关键:它把 transformer 层从 CPU 卸载到编译进来的 GPU
   后端。在「仅 Hexagon 作为 GPU 后端」的构建下,这些层会落到 HTP 上。

2. **上下文**:
   ```cpp
   llama_context_params cp = llama_context_default_params();
   cp.n_ctx   = n_prompt + n_predict - 1;
   cp.n_batch = n_prompt;
   llama_context * ctx = llama_init_from_model(model, cp);
   ```

3. **采样**:贪婪采样即可(greedy sampler,同 simple)。

4. **解码循环**:用最新的 `llama_batch_ext` + `llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch)` 接口(与 `examples/simple` 一致,不是旧的 `llama_decode`)。

5. **参数**:`-m model.gguf -p "prompt" -n n_predict -ngl n_gpu_layers`。

6. **结果打印**:生成文本 + `llama_perf_context_print(ctx)`,从日志确认
   "ggml-hex ... HTP0" 出现、内存 breakdown 里 `HTP0 (Hexagon)` 分到了显存。

### 关于设备选择

- **首选(最简单)**:用 `arm64-linux-snapdragon` 预设,它 `GGML_OPENCL=OFF`、
  `GGML_HEXAGON=ON`,Hexagon 是唯一 GPU 后端,`n_gpu_layers=99` 即自动落到 HTP,
  无需任何显式设备选择。
- **Android 且 OpenCL 同时开启时**:存在 Adreno GPU(OpenCL)+ HTP 两个 GPU 后端,
  需要在 `main.cpp` 里显式选 HTP 设备:用 `ggml_backend_dev_count()` /
  `ggml_backend_dev_get(i)` / `ggml_backend_dev_name()` 枚举,匹配名字 `"HTP0"`,
  再设 `mp.devices = { htp_dev, NULL }`。这一步作为后续增强,首版先不做。

## 5. CMake 集成(CMakeLists.txt)

`TurInf2/exp1/CMakeLists.txt` 镜像 `examples/simple/CMakeLists.txt`:

```cmake
set(TARGET llama3-hex-demo)
add_executable(${TARGET} main.cpp)
install(TARGETS ${TARGET} RUNTIME)
target_link_libraries(${TARGET} PRIVATE llama ${CMAKE_THREAD_LIBS_INIT})
target_compile_features(${TARGET} PRIVATE cxx_std_17)
```

在根 `CMakeLists.txt` 的 `add_subdirectory(examples)` 之后加一行(这是唯一对上游
文件的改动,落在你自己的 fork 上):

```cmake
add_subdirectory(TurInf2/exp1)
```

说明:根 `CMakeLists.txt` 里 `llama` 库在 `add_subdirectory(src)` 中已定义,晚于
它的 subdirectory 都能 `target_link_libraries(... llama ...)`。

## 6. 编译脚本(build.sh)

交叉编译目标架构是 ARM64(Android 或 Linux on Snapdragon),不能在 x86 主机上
直接跑。脚本负责:

1. 设置 SDK 环境变量(指向 `third-party/HexagonSDK` 软链接,或真实路径):
   ```bash
   export HEXAGON_SDK_ROOT=/media/gaoyunze/newspace1/llama.cpp/third-party/HexagonSDK
   export HEXAGON_TOOLS_ROOT=$HEXAGON_SDK_ROOT/tools/HEXAGON_Tools/19.0.04
   ```
2. 用现有预设配置 + 只编译 Demo 目标:
   ```bash
   cmake --preset arm64-linux-snapdragon-release -B build-snapdragon
   cmake --build build-snapdragon --target llama3-hex-demo -j
   ```
   (Android 目标则用 `arm64-android-snapdragon-release`;也可改用
   `scripts/snapdragon/build.py --target adb/linux` 走 Docker 全流程。)

## 7. 运行与验证(run.sh)

1. 把产物推到设备:`llama3-hex-demo`、`libggml-hexagon.so`、`libggml-htp-vNN.so`
   (`cmake --install` 后打包,或 `scripts/snapdragon/run.py --push` 处理)。
2. 准备模型:下载量化 GGUF,例如
   `Llama-3.2-1B-Instruct-Q4_0.gguf`(3B 亦可,1B 更适合首跑)。
3. 设备上运行:
   ```bash
   LD_LIBRARY_PATH=./lib ADSP_LIBRARY_PATH=./lib \
   GGML_HEXAGON_DEVICES=HTP0 \
   ./llama3-hex-demo -m models/Llama-3.2-1B-Instruct-Q4_0.gguf -ngl 99 \
       -p "Hello, my name is" -n 32
   ```

### 验收标准

- 构建成功,产出 `llama3-hex-demo` 可执行文件。
- 设备上运行日志出现 `ggml-hex: ... allocating new session: HTP0`(证明 HTP 后端生效)。
- `llama_perf_context_print` 的内存 breakdown 里出现 `HTP0 (Hexagon)` 一行、model buffer 分到了 HTP。
- 输出连贯的生成文本,`decoded N tokens in X s, speed: Y t/s` 正常打印。

## 8. 风险与注意点

- **交叉编译环境**:Hexagon 后端需要 `HEXAGON_SDK_ROOT` 指向有效的 SDK(已用
  `third-party/HexagonSDK` 软链接解决)。工具链 `HEXAGON_TOOLS_ROOT` 若未显式设置,
  CMake 会从 `hexagon_sdk.json` 自动推导。
- **HTP 库签名/域**:`libggml-htp-vNN.so` 是 DSP 侧 skel,运行时按硬件版本(v73/v75/v79/v81/v85)
  自动选;目标设备必须是 Snapdragon,且要有对应的 FastRPC/ADSP 运行环境。
- **设备选择**:若同时开启 OpenCL 与 Hexagon,首版 Demo 默认把层分给「所有 GPU 设备」,
  可能不是纯 HTP;因此首版优先用 OpenCL=OFF 的 Linux 预设。
- **上层 API 版本**:`examples/simple` 已用 `llama_batch_ext` / `llama_process`,
  Demo 必须照抄这套新接口,不要退回旧的 `llama_decode` / `llama_batch`。

## 9. 后续步骤(本计划获批后)

1. 写 `TurInf2/exp1/main.cpp`(基于 `examples/simple/simple.cpp`)。
2. 写 `TurInf2/exp1/CMakeLists.txt` + 在根 `CMakeLists.txt` 加 `add_subdirectory`。
3. 写 `TurInf2/exp1/build.sh` / `run.sh`。
4. 交叉编译,把 Demo 跑到设备上,按第 7 节验收。
