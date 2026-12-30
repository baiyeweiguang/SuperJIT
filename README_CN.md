# SuperJIT

[English](README.md) | **中文**

> # 为 Agent 生成的短程序而设计。
> 一门用 C++20 实现的胶水语言，采用 4 字节值槽，支持 x86-64 和 ARM64 循环 JIT、模块复用和按任务派生进程的 IPC 服务。

Agent 可以先查询宿主工具，检查生成的脚本，再提交输入并取回结构化结果。每次调用都从独立的可变状态开始。文件、进程、网络和原生调用权限由宿主决定。

**冷启动**执行空文件时，SuperJIT 峰值 RSS 为 **944 KiB**，TinyJIT 为 1,024 KiB。**常驻服务处理 1,000 次请求后**，空闲总 PSS 为 **430 KiB**，TinyJIT 为 460 KiB。11,000 对订单请求的往返延迟中位数分别为 **203 µs** 和 244 µs。[全部数据与测量方法](results/README.md)

![SuperJIT 与 TinyJIT 的耗时及峰值 RSS 对照](docs/benchmark_summary_en.png)

**Linux x86-64 · 9 类负载 × 2 档输入 · [TinyJIT 261cca8](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87)**。双方运行相同脚本，18 组输出均与预期逐字节一致。SuperJIT 有 **16/18** 组耗时更短、**15/18** 组峰值 RSS 更低。每行记录一对进程。TinyJIT 在本机使用解释器，SuperJIT 可按需编译小整数循环。

<details>
<summary>查看 18 组耗时和内存数据</summary>

### 耗时（越低越好）

加速比为 TinyJIT 耗时除以 SuperJIT 耗时。粗体标出每行较低的测量值。

| 基准 / 输入 | SuperJIT | TinyJIT | 加速比 |
|:--|--:|--:|--:|
| BinaryTrees 15 | **2.349 s** | 2.948 s | 1.25× |
| BinaryTrees 18 | **24.867 s** | 30.276 s | 1.22× |
| NSieve 10 | **3.844 s** | 5.018 s | 1.31× |
| NSieve 12 | **15.724 s** | 20.618 s | 1.31× |
| Mandelbrot 1000 | **5.401 s** | 19.229 s | 3.56× |
| Mandelbrot 5000 | **135.842 s** | 261.711 s | 1.93× |
| NBody 500K | **5.319 s** | 25.688 s | 4.83× |
| NBody 5M | **54.928 s** | 264.137 s | 4.81× |
| MerkleTrees 15 | **2.750 s** | 2.929 s | 1.07× |
| MerkleTrees 17 | 11.431 s | **11.063 s** | 0.97× |
| LRU 100 / 500K | **460.5 ms** | 669.1 ms | 1.45× |
| LRU 1000 / 3M | **2.824 s** | 3.770 s | 1.33× |
| JSON SerDe sample 5000 | **85.3 ms** | 89.6 ms | 1.05× |
| JSON SerDe canada 15 | **780.6 ms** | 1.214 s | 1.56× |
| K-Nucleotide 250K | **61.8 ms** | 180.3 ms | 2.92× |
| K-Nucleotide 2.5M | **726.9 ms** | 1.595 s | 2.19× |
| HTTP Server 500 | **17.8 ms** | 25.9 ms | 1.46× |
| HTTP Server 3000 | 157.3 ms | **154.9 ms** | 0.98× |

### 峰值 RSS（MiB，越低越好）

变化为负数表示 SuperJIT 占用更低。表中记录单个进程的峰值，开头的常驻服务数据按所有服务进程的 PSS 加总。

| 基准 / 输入 | SuperJIT | TinyJIT | RSS 变化 |
|:--|--:|--:|--:|
| BinaryTrees 15 | **1.906** | 2.000 | -4.7% |
| BinaryTrees 18 | **8.934** | 9.000 | -0.7% |
| NSieve 10 | **10.680** | 10.875 | -1.8% |
| NSieve 12 | **39.961** | 40.125 | -0.4% |
| Mandelbrot 1000 | 1.285 | **1.250** | +2.8% |
| Mandelbrot 5000 | **5.047** | 5.750 | -12.2% |
| NBody 500K | **1.039** | 1.125 | -7.6% |
| NBody 5M | **1.020** | 1.125 | -9.4% |
| MerkleTrees 15 | **3.957** | 5.238 | -24.5% |
| MerkleTrees 17 | **13.527** | 15.117 | -10.5% |
| LRU 100 / 500K | **0.957** | 1.125 | -14.9% |
| LRU 1000 / 3M | **1.074** | 1.125 | -4.5% |
| JSON SerDe sample 5000 | **8.316** | 8.500 | -2.2% |
| JSON SerDe canada 15 | **65.031** | 77.652 | -16.3% |
| K-Nucleotide 250K | **4.559** | 5.875 | -22.4% |
| K-Nucleotide 2.5M | **37.324** | 49.500 | -24.6% |
| HTTP Server 500 | 1.203 | **1.125** | +6.9% |
| HTTP Server 3000 | 1.188 | **1.125** | +5.6% |

</details>

## 优势从何而来

- **冷启动**。Linux 命令行程序将启动常用代码集中排列，按需加载可选数学函数。没有热点循环时无需分配机器码页。
- **紧凑记录**。4 字节值槽配合共享字段布局。10 万行对象的峰值 RSS 为 2,476 KiB，TinyJIT 为 4,560 KiB。定宽数组按元素宽度连续存储。
- **代码复用**。服务可以预载导入的模块，提前编译有类型保护的整数循环。每次派生的进程独立持有全局变量和值堆。
- **少做数据拷贝**。大块分配前回收失去引用的数组，JSON 数字可共享不可变输入，序列化直接写入值堆。

## 这些结果意味着什么

JSON SerDe canada 的峰值为 65.0 MiB，TinyJIT 为 77.7 MiB。Mandelbrot 1000 和两档 HTTP 的峰值 RSS 仍偏高。另测的打印、递归、整数累加和日志计数四个短脚本的 RSS 也高于 TinyJIT。单轮耗时会受系统负载影响，另测 MerkleTrees 17 的 5 对中位数为 10.360 / 10.963 秒，HTTP 3000 的 21 对中位数为 93.3 / 110.9 ms，顺序均为 SuperJIT / TinyJIT。复测不替换上表的单轮读数。[逐项分析及限制](docs/PREVIEW_1_CN.md)

## 快速开始

```sh
make
./sj examples/hello.sj
make test
```

需要 POSIX 系统、GNU Make、C 编译器和 C++20 编译器。构建不依赖 TinyJIT 或 LLVM。完整 C ABI 分派需要 libffi 开发包和运行库，Linux 摘要优先使用系统 libmd，缺少时使用 OpenSSL 3，HTTP 客户端使用 `/usr/bin/curl`。

```sh
./sj --describe --preload examples/tools.sj
./sj --request '{"source":"return input.order.id","input":{"order":{"id":9007199254740993}}}'
python3 -B examples/agent_supervisor.py
```

第二条命令返回精确整数 `9007199254740993`。可选的 [Python 示例](examples/agent_supervisor.py)会启动私有服务，演示两次相互隔离的调用。嵌入宿主可用 [sj.h](src/sj.h)、[embed.c](examples/embed.c) 和 `build/libsuperjit.a`。用 `make format-check` 与 `make tidy` 检查 Google C++ 风格和静态分析结果。

## 深入阅读

- [Agent 规范](docs/AGENT_SPEC.md) — 请求字段、权限、诊断和工具清单
- [语言参考](docs/LANGUAGE_CN.md) — 语法、标准库与 C 函数
- [架构设计](docs/DESIGN_CN.md) — 字节码、紧凑值堆、回收与原生循环
- [Preview 1 深入解析](docs/PREVIEW_1_CN.md) — 内存优化和兼容边界
- [模块缓存](docs/MODULE_CACHE_CN.md) · [并发模型](docs/CONCURRENCY_CN.md) · [Zygote IPC](docs/ZYGOTE_IPC_CN.md)
