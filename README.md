# SuperJIT

**English** | [中文](README_CN.md)

> # A small runtime for agent-written programs.
> A C++20 glue language with four-byte values, x86-64 and ARM64 loop JITs, reusable modules and one worker process per IPC task.

An agent can discover host tools, check a generated script and return structured data in a single request cycle. Each invocation starts with fresh mutable state. The host chooses which files, processes, network operations and native tools the script can use.

**Cold start** peaked at 944 KiB RSS for an empty file, against 1,024 KiB for TinyJIT. **After 1,000 calls**, the idle service used 430 KiB of total PSS against 460 KiB. Median round-trip latency was 203 µs against 244 µs across 11,000 verified order requests. [Startup and service measurements](docs/PREVIEW_1.md#agent-workloads)

![Wall time and peak RSS for ten implementations on 18 inputs](docs/benchmark_summary_en.png)

**Linux x86-64 · 10 implementations · 9 workloads × 2 sizes.** All 180 outputs matched the expected bytes. On identical scripts, SuperJIT finished sooner than [TinyJIT 261cca8](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87) on **18/18** inputs and used less peak RSS on **16/18**. Across all ten implementations, SuperJIT had the lowest peak RSS on **9/18** inputs. Rust, C++, Bun and Node shared the fastest times.

Each cell comes from one fresh process. Green outlines mark row minima. TinyJIT runs its interpreter on this host. SuperJIT can compile eligible integer loops. [Exact figures, build versions and method](results/README.md)

<details>
<summary>View both tables for all ten implementations</summary>

### Time — lower is better

| Benchmark / Input | SuperJIT | TinyJIT | C++ | Rust | Go | Python | Node | Bun | Ruby | LuaJIT |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| BinaryTrees 15 | 2.457 s | 2.920 s | 101.7 ms | 113.0 ms | 211.5 ms | 536.0 ms | 144.0 ms | **71.2 ms** | 671.7 ms | 389.7 ms |
| BinaryTrees 18 | 25.224 s | 30.823 s | 1.146 s | 1.312 s | 2.947 s | 6.447 s | 1.116 s | **737.1 ms** | 7.315 s | 4.608 s |
| NSieve 10 | 3.892 s | 5.028 s | 92.3 ms | **44.2 ms** | 57.9 ms | 1.546 s | 107.8 ms | 70.9 ms | 3.640 s | 506.6 ms |
| NSieve 12 | 16.074 s | 20.862 s | 379.9 ms | **341.4 ms** | 376.2 ms | 7.288 s | 439.4 ms | 420.2 ms | 15.313 s | 1.519 s |
| Mandelbrot 1000 | 5.310 s | 19.489 s | **61.6 ms** | 65.4 ms | 117.0 ms | 2.346 s | 104.4 ms | 89.1 ms | 2.137 s | 80.8 ms |
| Mandelbrot 5000 | 128.748 s | 269.524 s | 1.688 s | 1.717 s | 2.462 s | 58.725 s | **1.613 s** | 1.617 s | 52.051 s | 2.003 s |
| NBody 500K | 5.312 s | 25.467 s | 27.0 ms | **21.6 ms** | 32.2 ms | 2.013 s | 68.5 ms | 82.0 ms | 2.488 s | 65.2 ms |
| NBody 5M | 54.092 s | 256.264 s | 287.8 ms | **229.1 ms** | 313.6 ms | 20.357 s | 375.0 ms | 509.8 ms | 24.197 s | 643.3 ms |
| MerkleTrees 15 | 2.113 s | 2.384 s | 113.4 ms | 117.2 ms | 336.5 ms | 3.504 s | 151.1 ms | **89.1 ms** | 3.094 s | 1.038 s |
| MerkleTrees 17 | 10.443 s | 10.960 s | 519.7 ms | 588.3 ms | 1.727 s | 36.244 s | 646.1 ms | **451.9 ms** | 15.153 s | 12.127 s |
| LRU 100 / 500K | 447.0 ms | 664.0 ms | 35.7 ms | **34.5 ms** | 62.2 ms | 321.3 ms | 152.6 ms | 148.4 ms | 223.6 ms | 96.0 ms |
| LRU 1000 / 3M | 2.791 s | 3.769 s | 226.6 ms | **214.7 ms** | 540.9 ms | 2.098 s | 1.454 s | 1.428 s | 1.157 s | 2.723 s |
| JSON SerDe sample 5000 | 63.3 ms | 82.2 ms | **25.2 ms** | 85.9 ms | 120.4 ms | 148.7 ms | 90.3 ms | 32.6 ms | 219.7 ms | 36.7 ms |
| JSON SerDe canada 15 | 529.0 ms | 1.009 s | **178.8 ms** | 690.0 ms | 658.0 ms | 1.297 s | 540.0 ms | 193.3 ms | 1.850 s | 200.0 ms |
| K-Nucleotide 250K | 63.3 ms | 130.5 ms | **17.6 ms** | 131.9 ms | 154.5 ms | 896.8 ms | 103.0 ms | 85.9 ms | 533.9 ms | 37.6 ms |
| K-Nucleotide 2.5M | 588.7 ms | 1.311 s | **173.4 ms** | 1.187 s | 1.274 s | 8.955 s | 801.4 ms | 346.5 ms | 4.784 s | 355.0 ms |
| HTTP Server 500 | 15.8 ms | 18.7 ms | 10.6 ms | **10.2 ms** | 48.8 ms | 31.7 ms | 151.4 ms | 82.3 ms | 81.0 ms | 14.5 ms |
| HTTP Server 3000 | 88.2 ms | 110.8 ms | 60.0 ms | **57.3 ms** | 120.0 ms | 100.8 ms | 343.5 ms | 253.1 ms | 159.4 ms | 76.6 ms |

### Peak RSS (MiB) — lower is better

| Benchmark / Input | SuperJIT | TinyJIT | C++ | Rust | Go | Python | Node | Bun | Ruby | LuaJIT |
|:--|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|
| BinaryTrees 15 | **1.957** | 2.000 | 5.500 | 6.938 | 7.254 | 10.375 | 56.707 | 37.336 | 24.230 | 22.699 |
| BinaryTrees 18 | **8.918** | 9.000 | 33.500 | 49.062 | 46.320 | 38.500 | 224.246 | 145.625 | 113.160 | 232.246 |
| NSieve 10 | 10.699 | 10.875 | **2.750** | 10.812 | 18.906 | 84.375 | 48.707 | 35.336 | 135.699 | 225.484 |
| NSieve 12 | 39.910 | 40.125 | **6.375** | 40.062 | 70.254 | 318.750 | 100.207 | 78.637 | 487.402 | 897.523 |
| Mandelbrot 1000 | **1.195** | 1.250 | 1.625 | 1.328 | 1.934 | 7.500 | 35.277 | 23.586 | 17.434 | 1.449 |
| Mandelbrot 5000 | 5.066 | 5.750 | 4.500 | 6.906 | 4.816 | 10.375 | 41.492 | 30.250 | 20.469 | **4.344** |
| NBody 500K | 0.949 | 1.125 | **0.500** | 0.910 | 1.805 | 6.750 | 33.461 | 21.590 | 17.465 | 1.453 |
| NBody 5M | 0.957 | 1.125 | **0.500** | 1.035 | 1.805 | 6.750 | 33.586 | 21.465 | 17.488 | 1.449 |
| MerkleTrees 15 | **3.938** | 5.242 | 12.000 | 9.062 | 16.004 | 30.875 | 76.633 | 58.844 | 35.051 | 54.457 |
| MerkleTrees 17 | **13.578** | 15.125 | 43.500 | 32.938 | 47.734 | 103.691 | 206.570 | 135.539 | 87.227 | 176.602 |
| LRU 100 / 500K | **1.078** | 1.125 | 1.500 | 1.141 | 6.352 | 6.875 | 36.359 | 46.594 | 17.379 | 1.984 |
| LRU 1000 / 3M | **1.090** | 1.125 | 1.625 | 1.281 | 6.418 | 7.125 | 46.270 | 45.590 | 17.457 | 2.898 |
| JSON SerDe sample 5000 | **8.320** | 8.500 | 31.273 | 66.543 | 15.637 | 33.750 | 50.234 | 35.992 | 38.883 | 35.488 |
| JSON SerDe canada 15 | **65.164** | 77.656 | 110.926 | 549.289 | 122.227 | 217.648 | 232.422 | 133.617 | 159.223 | 168.020 |
| K-Nucleotide 250K | 4.594 | 5.875 | **3.555** | 10.668 | 17.996 | 37.102 | 38.324 | 27.367 | 20.645 | 6.449 |
| K-Nucleotide 2.5M | 37.328 | 49.500 | **16.711** | 21.539 | 30.426 | 81.836 | 96.805 | 64.242 | 33.316 | 40.477 |
| HTTP Server 500 | 1.250 | **1.125** | 1.625 | 1.160 | 5.824 | 8.250 | 42.469 | 37.906 | 19.094 | 3.949 |
| HTTP Server 3000 | 1.184 | 1.125 | 1.625 | **1.035** | 7.699 | 8.250 | 55.480 | 50.156 | 19.086 | 3.949 |

</details>

## Why It Wins

- **Small starts.** The Linux CLI groups frequently used code and loads optional math entry points on demand. Cold scripts can finish without allocating native code pages.
- **Compact records.** Four-byte slots and shared layouts kept 100,000 two-field records at 2,476 KiB peak RSS here, against 4,560 KiB. Typed arrays use their declared width.
- **Reusable code.** The service preloads imports and can prepare guarded integer loops before fork. Each worker owns its globals and value heap.
- **Fewer data copies.** The VM can reclaim dead buffers before a large allocation. Parsed decimal tokens can share immutable input. The JSON writer encodes directly into the value heap.

## What It Means

SuperJIT had the lowest peak RSS at both sizes of BinaryTrees, MerkleTrees, LRU and JSON. On the Canada JSON input it used 65.2 MiB against TinyJIT's 77.7 MiB. HTTP took 128 and 60 KiB more than TinyJIT at 500 and 3,000 requests. Four short scripts also used more memory for printing, recursion, integer accumulation and log counting.

Numerical work still has a large gap. Five million NBody steps took SuperJIT about 54 seconds and Rust under one second. Across languages, algorithms, data structures and library choices all contribute to the result. Close single-run rankings can change on repetition. [Findings and limits](docs/PREVIEW_1.md)

## Quick Start

```sh
make
./sj examples/hello.sj
make test
```

Use GNU Make, a C compiler and a C++20 compiler on a POSIX host. The runtime builds independently of TinyJIT and LLVM. Full C ABI dispatch requires libffi headers and runtime. Linux digests use system libmd when available and fall back to OpenSSL 3. HTTP uses `/usr/bin/curl`.

```sh
./sj --describe --preload examples/tools.sj
./sj --request '{"source":"return input.order.id","input":{"order":{"id":9007199254740993}}}'
python3 -B examples/agent_supervisor.py
```

The request returns the integer `9007199254740993`. The optional Python [supervisor](examples/agent_supervisor.py) launches a private service and shows two isolated calls. For direct integration use [sj.h](src/sj.h), [embed.c](examples/embed.c) and `build/libsuperjit.a`. Use `make format-check` and `make tidy` for Google-style C++ checks.

## Dive Deeper

- [Agent Specification](docs/AGENT_SPEC.md) — request fields, permissions, errors and tool catalog
- [Language Reference](docs/LANGUAGE.md) — syntax, standard library and C functions
- [Architecture](docs/DESIGN.md) — bytecode, packed heap, GC and native loops
- [Preview 1 Deep Dive](docs/PREVIEW_1.md) — memory changes and compatibility boundaries
- [Module Cache](docs/MODULE_CACHE.md) · [Concurrency](docs/CONCURRENCY.md) · [Zygote IPC](docs/ZYGOTE_IPC.md)
