# SuperJIT

**English** | [中文](README_CN.md)

> # A small runtime for agent-written programs.
> A C++20 glue language with four-byte values, x86-64 and ARM64 loop JITs, reusable modules and one worker process per IPC task.

An agent can discover host tools, check a generated script and return structured data in a single request cycle. Each invocation starts with fresh mutable state. The host chooses which files, processes, network operations and native tools the script can use.

**Interpreter mode.** An empty file started in a median 0.593 ms for SuperJIT and 0.682 ms for TinyJIT. Median peak RSS was 1,084 and 1,024 KiB respectively. After 1,000 calls the idle services used 362 and 446 KiB of total PSS. [Startup and service measurements](docs/PREVIEW_1.md#agent-workloads)

![Median wall time and peak RSS for SuperJIT and TinyJIT across 18 inputs, with no-JIT on Linux x86-64 and JIT on Apple M5 ARM64](docs/benchmark_summary_en.png)

**No-JIT · Linux x86-64.** Both engines ran with `--no-jit`. Across 18 inputs, SuperJIT had the lower **median time on 17** and lower **peak RSS on 15**. [Interpreter measurements](results/README.md)

**JIT · macOS ARM64.** SuperJIT `2454c66` and [TinyJIT `261cca8`](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87) ran with JIT enabled by default on an Apple M5. SuperJIT had the lower **median time on 16** and lower **peak RSS on 10**, with two ties for peak RSS.

## Why It Wins

- **Small starts.** The Linux CLI groups frequently used code and loads optional math entry points on demand. Cold scripts can finish without allocating native code pages.
- **Compact records.** Four-byte slots and shared layouts kept 100,000 two-field records at 2,476 KiB peak RSS here, against 4,560 KiB. Typed arrays use their declared width.
- **Reusable code.** The service preloads imports and can prepare guarded integer loops before fork. Each worker owns its globals and value heap.
- **Fewer data copies.** The VM can reclaim dead buffers before a large allocation. Parsed decimal tokens can share immutable input. The JSON writer encodes directly into the value heap.

## Reading the results

The two modes ran on different platforms. Compare engines within each mode only. Each JIT trial started a fresh process and included startup and compilation. Each engine ran BinaryTrees 15 five times, NBody 5M once and every other input three times.

Default execution can compile floating-point expressions, array accesses, nested loops and some direct calls on x86-64 and ARM64. Use `--json --dump-jit` to check which regions actually ran. [Supported operations and fallback](docs/DESIGN.md#4-native-loops)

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
