# SuperJIT

**English** | [中文](README_CN.md)

> # A small runtime for agent-written programs.
> A C++20 glue language with four-byte values, x86-64 and ARM64 loop JITs, reusable modules and one worker process per IPC task.

An agent can discover host tools, check a generated script and return structured data in a single request cycle. Each invocation starts with fresh mutable state. The host chooses which files, processes, network operations and native tools the script can use.

**Cold start** peaked at 944 KiB RSS for an empty file, against 1,024 KiB for TinyJIT. **After 1,000 calls**, the idle service used 430 KiB of total PSS against 460 KiB. Median round-trip latency was 203 µs against 244 µs across 11,000 verified order requests. [Measurements and sampling method](results/README.md)

![SuperJIT and TinyJIT wall time and peak RSS](docs/benchmark_summary_en.png)

**Linux x86-64 · 9 workloads × 2 sizes · [TinyJIT 261cca8](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87)**. Both engines ran the same scripts and matched all 18 expected outputs. SuperJIT finished sooner on **16/18** inputs and used less peak RSS on **15/18**. Each row is one paired run. TinyJIT uses its interpreter on x86-64. SuperJIT can compile eligible integer loops.

<details>
<summary>View all 18 measurements as text</summary>

### Time — lower is better

Speedup is TinyJIT time divided by SuperJIT time. Bold marks the lower measurement.

| Benchmark / Input | SuperJIT | TinyJIT | Speedup |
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

### Peak RSS (MiB) — lower is better

A negative change means SuperJIT used less memory. These are process peaks. The idle service figures above use proportional memory across processes.

| Benchmark / Input | SuperJIT | TinyJIT | RSS change |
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

## Why It Wins

- **Small starts.** The Linux CLI groups frequently used code and loads optional math entry points on demand. Cold scripts can finish without allocating native code pages.
- **Compact records.** Four-byte slots and shared layouts kept 100,000 two-field records at 2,476 KiB peak RSS here, against 4,560 KiB. Typed arrays use their declared width.
- **Reusable code.** The service preloads imports and can prepare guarded integer loops before fork. Each worker owns its globals and value heap.
- **Fewer data copies.** The VM can reclaim dead buffers before a large allocation. Parsed decimal tokens can share immutable input. The JSON writer encodes directly into the value heap.

## What It Means

Peak RSS for JSON SerDe canada was 65.0 MiB. TinyJIT used 77.7 MiB. Mandelbrot 1000 and both HTTP sizes still used more memory than TinyJIT. Four separate short scripts also used more memory than TinyJIT, covering printing, recursion, integer accumulation and log counting. Follow-up medians were 10.360 / 10.963 seconds for MerkleTrees 17 across five pairs and 93.3 / 110.9 ms for HTTP 3000 across 21 pairs (SuperJIT / TinyJIT). The tables retain the original single observations. [Findings and limits](docs/PREVIEW_1.md)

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
