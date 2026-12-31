# SuperJIT

[English](README.md) | **中文**

> # 为 Agent 生成的短程序而设计。
> 一门用 C++20 实现的胶水语言，采用 4 字节值槽，支持 x86-64 和 ARM64 循环 JIT、模块复用和按任务派生进程的 IPC 服务。

Agent 可以先查询宿主工具，检查生成的脚本，再提交输入并取回结构化结果。每次调用都从独立的可变状态开始。文件、进程、网络和原生调用权限由宿主决定。

**解释器模式**下执行空文件，SuperJIT 启动耗时中位数为 0.593 ms，TinyJIT 为 0.682 ms。峰值 RSS 中位数分别为 1,084 和 1,024 KiB。常驻服务处理 1,000 次请求后，空闲总 PSS 分别为 362 和 446 KiB。[启动与常驻服务明细](docs/PREVIEW_1_CN.md#agent-负载)

![SuperJIT 与 TinyJIT 的 18 组中位耗时及峰值 RSS，左侧为 Linux x86-64 解释器，右侧为 Apple M5 ARM64 JIT](docs/benchmark_summary_en.png)

**no-JIT · Linux x86-64**。双方均使用 `--no-jit`。SuperJIT 在 18 组输入中有 **17 组中位耗时更低**，**15 组峰值 RSS 更低**。[解释器测试明细](results/README.md)

**JIT · macOS ARM64**。在 Apple M5 上，SuperJIT `2454c66` 与 [TinyJIT `261cca8`](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87) 均默认开启 JIT。SuperJIT 有 **16 组中位耗时更低**，**10 组峰值 RSS 更低**，另有 2 组峰值 RSS 持平。

## 优势从何而来

- **冷启动**。Linux 命令行程序将启动常用代码集中排列，按需加载可选数学函数。没有热点循环时无需分配机器码页。
- **紧凑记录**。4 字节值槽配合共享字段布局。10 万行对象的峰值 RSS 为 2,476 KiB，TinyJIT 为 4,560 KiB。定宽数组按元素宽度连续存储。
- **代码复用**。服务可以预载导入的模块，提前编译有类型保护的整数循环。每次派生的进程独立持有全局变量和值堆。
- **少做数据拷贝**。大块分配前回收失去引用的数组，JSON 数字可共享不可变输入，序列化直接写入值堆。

## 如何解读

两种模式的测试平台不同，请只在同一模式下比较两个引擎。JIT 测试每轮启动新进程，计时包含启动和编译。每个引擎在 BinaryTrees 15 上运行 5 次，在 NBody 5M 上运行 1 次，其余各运行 3 次。

默认模式支持 x86-64 与 ARM64 的浮点运算、数组访问、嵌套循环及部分直接调用内联。用 `--json --dump-jit` 检查脚本实际进入了哪些原生区域。[支持范围与回退机制](docs/DESIGN_CN.md#原生循环)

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
