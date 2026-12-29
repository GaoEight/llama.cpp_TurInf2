# exp3 编译问题记录

本文记录 exp3（NPU 内部多资源执行时间线实验）首次把代码编译通过过程中遇到的集成问题、根因和修复方法，供后续维护和排查参考。

## 1. 构建环境

| 项 | 值 |
|---|---|
| 构建容器 | `affectionate_shaw`（镜像 `my-android-dev:v1`），以 root 运行 |
| Hexagon SDK | `/opt/hexagon/6.4.0.2` |
| Hexagon 工具链 | `6.4.0.2/tools/HEXAGON_Tools/19.0.04` |
| Android NDK | `/opt/android-ndk-r28b`（`aarch64-none-linux-android34`） |
| HTP 架构 | `v81`（`GGML_HEXAGON_HTP_ARCHS=v81`） |
| 构建类型 | `Release` |
| 构建目录 | `build-snapdragon-exp3`（build.sh 独立目录） |
| 部署目录 | `pkg-exp3` |

## 2. 构建流程概览

exp3 的构建分两个彼此独立的阶段，由 `TurInf2/exp3/CMakeLists.txt` 组织：

```text
主机侧（Android aarch64）
  ggml-hexagon.cpp  <- patch-host.py 从原生副本生成（加 exp3 埋点）
  exp3-host-trace.cpp / .h
  htp_iface_exp3     <- 用 exp3 的 htp_iface.idl 生成 host stub（新增 trace RPC）
  最终链接出 bin/llama3-npu-trace-demo

DSP 侧（Hexagon v81 skel）
  htp-exp3-v81 ExternalProject
    SOURCE_DIR = build/TurInf2/exp3/htp-source（原生 htp + exp3 htp 拷贝叠加）
    编译出 libggml-htp-v81.so（仪器化的 skel）
```

关键点：host 侧和 DSP 侧都要从同一份 `htp_iface.idl` 生成接口，不能混用原生 stub 与实验 skel。

## 3. 编译问题清单

下面 5 个是代码/构建脚本层面的问题，按出现顺序排列。

### 3.1 `qaic` 解析成 `/bin/qaic`

**症状**

```text
[1/59] Generating htp_iface_skel.c, htp_iface_stub.c, htp_iface.h
/bin/sh: 1: /bin/qaic: not found
ninja: build stopped: subcommand failed.
```

**根因**

`build_idl()` 函数定义在 SDK 的 `build/cmake/hexagon_fun.cmake`，它用变量 `${proj-qaic_src}/bin/qaic` 拼出 qaic 编译器路径。该变量在该文件顶层 `set(proj-qaic_src ${HEXAGON_SDK_ROOT}/ipc/fastrpc/qaic/)` 中设置，是**目录作用域变量**（不是 cache 变量）。

原生 `ggml-hexagon` 在自己的 `CMakeLists.txt` 里先 `include(hexagon_fun.cmake)` 再调 `build_idl`，所以 `proj-qaic_src` 有值。而 exp3 的 `CMakeLists.txt` 直接调 `build_idl(...)`，没有 include 该文件，导致 `proj-qaic_src` 为空，最终拼成 `/bin/qaic`。

**修复**

在 exp3 的 `CMakeLists.txt` 里，调用 `build_idl` 前补上 include：

```cmake
include(${HEXAGON_SDK_ROOT}/build/cmake/hexagon_fun.cmake)
build_idl(${CMAKE_CURRENT_SOURCE_DIR}/htp/htp_iface.idl htp_iface_exp3)
```

### 3.2 `htp-opnode.h` 找不到

**症状**

```text
ggml-hexagon.cpp:61:10: fatal error: 'htp-opnode.h' file not found
```

**根因**

原生 `ggml-hexagon.cpp` 用 `#include "htp-opnode.h"` 这种**同目录 quote include**，依赖"头文件和源文件在同一目录"来解析。`patch-host.py` 把 patch 后的 `ggml-hexagon.cpp` 生成到 `build-snapdragon-exp3/TurInf2/exp3/`，同目录解析失效，而 `ggml-hexagon` 目标的 include 路径里只有 `htp/` 子目录，没有源码根目录 `ggml/src/ggml-hexagon/`。

同理还有 `htp-ops.h`、`htp/matmul-ops.h` 等一批同目录/相对路径 include 会受影响。

**修复**

把 ggml-hexagon 源码根目录加回 include 路径：

```cmake
target_include_directories(ggml-hexagon PRIVATE ${EXP3_HEXAGON_SOURCE_DIR})
```

其中 `EXP3_HEXAGON_SOURCE_DIR` 即 `ggml/src/ggml-hexagon`。

### 3.3 `htp_trace_info` 未声明（命中原生 `htp_iface.h`）

**症状**

```text
exp3-host-trace.cpp:126:81: error: unknown type name 'htp_trace_info'
exp3-host-trace.cpp:137:13: error: unknown type name 'htp_trace_chunk'; did you mean 'htp_freq_chunk'?
exp3-host-trace.cpp:86:19: error: use of undeclared identifier 'htp_iface_trace_qtimer'
```

**根因**

构建里同时存在两个 `htp_iface.h`：

- 原生：`build/ggml/src/ggml-hexagon/htp_iface.h`（没有 trace RPC）
- exp3：`build/TurInf2/exp3/htp_iface.h`（原生接口 + trace RPC，是超集）

`exp3-host-trace.cpp` 的 `#include "htp_iface.h"` 先命中原生那份（原生 build 目录的 include 排在 exp3 前面），所以 trace 相关类型和函数全部未声明。

**修复**

让 exp3 的 `htp_iface.h` 优先于原生的：

```cmake
target_include_directories(ggml-hexagon BEFORE PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
```

`BEFORE` 把 exp3 构建目录插到 include 路径最前面。因为 exp3 的接口是原生的超集，宿主侧所有代码（含 `htp-drv.cpp`）用它都能编译。

### 3.4 `htp_iface_trace_qtimer` 类型不匹配

**症状**

```text
exp3-host-trace.cpp:86:19: error: no matching function for call to 'htp_iface_trace_qtimer'
  no known conversion from 'uint64_t *' (aka 'unsigned long *') to 'uint64 *' (aka 'unsigned long long *')
```

**根因**

IDL 的 `uint64` 类型经 qaic 映射为 `unsigned long long`，而 C 标准类型 `uint64_t` 在 aarch64 Android（LP64）上等价于 `unsigned long`。两者都是 64 位，但 C 类型不同，指针无法隐式转换。

**修复**

把 `calibration_sample.qtimer` 字段从 `uint64_t` 改成 IDL 的 `uint64`：

```cpp
struct calibration_sample {
    uint64_t cpu_before;
    uint64   qtimer; // IDL uint64 (unsigned long long), not uint64_t
    uint64_t cpu_after;
    uint32_t stage;
};
```

### 3.5 `struct htp_context` 缺前置声明 + sync 步骤不同步

**症状**

```text
work-queue.h:19:109: error: declaration of 'struct htp_context' will not be visible outside of this function [-Werror,-Wvisibility]
work-queue.c:195:14: error: conflicting types for 'work_queue_init'
```

`hmx-queue.h`、`dma-queue.h` 同理。

**根因**

exp3 给 `work_queue_init` / `hmx_queue_init` / `dma_queue_init` 增加了 `struct htp_context * ctx` 参数，但三个头文件都没有 `struct htp_context` 的前置声明，在 `-Werror -Wvisibility` 下报错，并进一步导致函数声明与实际定义"类型冲突"。

**修复**

在三个头文件里各加一行前置声明：

```c
struct htp_context;
```

**附带问题：改了 htp 源文件不同步**

改完头文件后重新编译，报错行号仍是旧的（第 19 行而非修改后的第 21 行）。原因是 DSP 编译用的是 `htp-source/` 这个**构建时拷贝**，而 `sync-exp3` ExternalProject 步骤有 stamp，只在第一次跑，之后改了源文件不会重新同步。

修复方式是给该步骤加 `ALWAYS 1`，让每次构建都重新同步：

```cmake
ExternalProject_Add_Step(htp-exp3-${V} sync-exp3
    COMMAND ...（copy_directory / copy_if_different）...
    ALWAYS 1
    DEPENDERS build)
```

## 4. 环境类问题（非代码）

### 4.1 构建产物 root 所有

容器以 root 运行，`build-snapdragon-exp3/`、`pkg-exp3/` 里的文件都是 root 所有。宿主侧（用户 `gaoyunze`）写日志、删缓存会报 `权限不够`。需要在容器内操作：

```bash
docker exec -w /workspace affectionate_shaw bash -c '...'
```

### 4.2 全量构建卡在 UI 资源下载

`build.sh` 的 `cmake --build`（编所有目标）会在 `app` 目标的 "Provisioning UI assets" 步骤尝试从 HuggingFace 下载 UI 资源，离线环境下超时导致 `ninja: build stopped`。

绕过方式：只编 exp3 需要的目标，跳过 UI app：

```bash
cmake --build build-snapdragon-exp3 --target htp-exp3-v81 llama3-npu-trace-demo --parallel 16
```

彻底解决需要给 app 加一个跳过 UI 下载的开关（或联网构建）。

## 5. 最终产物与部署

编译通过后产物：

| 文件 | 说明 |
|---|---|
| `build-snapdragon-exp3/bin/llama3-npu-trace-demo` | 推理可执行文件 |
| `build-snapdragon-exp3/TurInf2/exp3/skels/libggml-htp-v81.so` | 仪器化 DSP skel |
| `build-snapdragon-exp3/bin/lib*.so` | 宿主库（llama/ggml/ggml-hexagon 等） |

`pkg-exp3/` 部署目录（`run.sh` 需要的文件）：

```text
pkg-exp3/
├── bin/llama3-npu-trace-demo
└── lib/
    ├── libc++_shared.so
    ├── libggml-base.so
    ├── libggml-cpu.so
    ├── libggml-hexagon.so
    ├── libggml-htp-v81.so     # 仪器化 skel
    ├── libggml.so
    └── libllama.so
```

## 6. 未决事项

- 真机 smoke test 尚未执行（`run.sh` 需要连接设备），需验证：事件容量、`dropped == 0`、`id_overflow == 0`、校钟误差、扰动幅度。
- `build.sh` 的全量构建在离线环境仍会卡在 UI 下载，需决定是否加跳过开关。
