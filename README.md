# SuperJIT

**English** | [中文](README_CN.md)

> # A small runtime for agent-written programs.
> A C++20 glue language with four-byte values, x86-64 and ARM64 loop JITs, reusable modules and one worker process per IPC task.

An agent can discover host tools, check a generated script and return structured data in a single request cycle. Each invocation starts with fresh mutable state. The host chooses which files, processes, network operations and native tools the script can use.

**Interpreter mode.** An empty file started in a median 0.593 ms for SuperJIT and 0.682 ms for TinyJIT. Median peak RSS was 1,084 and 1,024 KiB respectively. After 1,000 calls the idle services used 362 and 446 KiB of total PSS. [Startup and service measurements](docs/PREVIEW_1.md#agent-workloads)

![Best time and maximum peak RSS for both interpreters on Linux x86-64](docs/benchmark_summary_en.png)

**Linux x86-64 · `--no-jit` on both engines.** SuperJIT and [TinyJIT 261cca8](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87) ran identical scripts. All 98 outputs matched the expected bytes. Across 18 inputs SuperJIT had the lower **best time on 18**, **median time on 17** and **peak RSS on 15**. Each engine ran each input one to five times. [Method and limitations](results/README.md)

<details>
<summary>View all interpreter measurements</summary>

### Time (ms) — lower is better

Speedup is TinyJIT's best time divided by SuperJIT's best time for the same input.

| Input | Runs | SuperJIT best | TinyJIT best | Speedup | SuperJIT median | TinyJIT median |
|:--|--:|--:|--:|--:|--:|--:|
| BinaryTrees 15 | 5 | **2,380.755** | 2,847.498 | 1.20× | **2,413.830** | 2,884.344 |
| BinaryTrees 18 | 3 | **25,549.307** | 30,180.352 | 1.18× | **26,164.426** | 30,829.027 |
| NSieve 10 | 3 | **4,279.839** | 4,957.368 | 1.16× | **4,697.151** | 5,100.984 |
| NSieve 12 | 2 | **16,228.582** | 20,465.639 | 1.26× | **16,373.423** | 20,500.311 |
| Mandelbrot 1000 | 3 | **5,287.263** | 18,501.893 | 3.50× | **5,319.745** | 19,233.331 |
| Mandelbrot 5000 | 1 | **134,205.198** | 262,328.139 | 1.95× | **134,205.198** | 262,328.139 |
| NBody 500K | 1 | **6,139.893** | 25,709.110 | 4.19× | **6,139.893** | 25,709.110 |
| NBody 5M | 1 | **54,506.549** | 255,759.716 | 4.69× | **54,506.549** | 255,759.716 |
| MerkleTrees 15 | 3 | **2,116.395** | 2,316.814 | 1.09× | **2,132.039** | 2,336.349 |
| MerkleTrees 17 | 3 | **10,329.700** | 10,889.803 | 1.05× | 12,230.199 | **10,911.417** |
| LRU 100 / 500K | 3 | **444.013** | 655.906 | 1.48× | **452.842** | 673.031 |
| LRU 1000 / 3M | 3 | **2,771.372** | 3,773.466 | 1.36× | **2,817.640** | 3,990.673 |
| JSON SerDe sample 5000 | 3 | **59.177** | 66.841 | 1.13× | **61.897** | 69.659 |
| JSON SerDe canada 15 | 3 | **507.207** | 941.885 | 1.86× | **528.487** | 950.021 |
| K-Nucleotide 250K | 3 | **61.371** | 133.587 | 2.18× | **62.618** | 136.454 |
| K-Nucleotide 2.5M | 3 | **571.726** | 1,323.846 | 2.32× | **571.779** | 1,325.440 |
| HTTP Server 500 | 3 | **18.080** | 22.787 | 1.26× | **20.180** | 25.426 |
| HTTP Server 3000 | 3 | **92.492** | 107.686 | 1.16× | **94.475** | 108.635 |

### Maximum peak RSS across trials (KiB) — lower is better

| Input | SuperJIT | TinyJIT | Change |
|:--|--:|--:|--:|
| BinaryTrees 15 | **1,964** | 2,048 | -4.1% |
| BinaryTrees 18 | **9,196** | 9,216 | -0.2% |
| NSieve 10 | **10,924** | 11,136 | -1.9% |
| NSieve 12 | **40,876** | 41,088 | -0.5% |
| Mandelbrot 1000 | 1,324 | **1,280** | +3.4% |
| Mandelbrot 5000 | **5,164** | 5,888 | -12.3% |
| NBody 500K | **1,068** | 1,152 | -7.3% |
| NBody 5M | **1,104** | 1,152 | -4.2% |
| MerkleTrees 15 | **4,012** | 5,368 | -25.3% |
| MerkleTrees 17 | **13,868** | 15,484 | -10.4% |
| LRU 100 / 500K | **1,104** | 1,152 | -4.2% |
| LRU 1000 / 3M | **1,104** | 1,152 | -4.2% |
| JSON SerDe sample 5000 | **8,560** | 8,704 | -1.7% |
| JSON SerDe canada 15 | **66,672** | 79,520 | -16.2% |
| K-Nucleotide 250K | **4,652** | 6,016 | -22.7% |
| K-Nucleotide 2.5M | **38,252** | 50,688 | -24.5% |
| HTTP Server 500 | 1,280 | **1,152** | +11.1% |
| HTTP Server 3000 | 1,280 | **1,152** | +11.1% |

</details>

## Why It Wins

- **Small starts.** The Linux CLI groups frequently used code and loads optional math entry points on demand. Cold scripts can finish without allocating native code pages.
- **Compact records.** Four-byte slots and shared layouts kept 100,000 two-field records at 2,476 KiB peak RSS here, against 4,560 KiB. Typed arrays use their declared width.
- **Reusable code.** The service preloads imports and can prepare guarded integer loops before fork. Each worker owns its globals and value heap.
- **Fewer data copies.** The VM can reclaim dead buffers before a large allocation. Parsed decimal tokens can share immutable input. The JSON writer encodes directly into the value heap.

## Reading the results

MerkleTrees 17 changes order between best and median time. Peak RSS was higher for SuperJIT on Mandelbrot 1000 and both HTTP inputs. Single trials of the long runs cannot establish run-to-run variability.

The chart covers interpreter performance only. Default execution can compile floating-point expressions, array accesses, nested loops and some direct calls on x86-64 and ARM64. Use `--json --dump-jit` to check which regions actually ran. [Supported operations and fallback](docs/DESIGN.md#4-native-loops)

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
