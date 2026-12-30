# SuperJIT 0.4 Implementation and Validation

**English** | [中文](PREVIEW_1_CN.md) · [Home](../README.md) · [Results](../results/README.md)

The preview follows [TinyJIT 261cca8](https://github.com/baiyeweiguang/TinyJIT/tree/261cca83609b95c6ca6023940df2c2cb8787fe87) for the comparison surface. SuperJIT has its own C++20 compiler, bytecode, runtime, IPC format and binary artifacts.

## Where memory goes

A cold script touches the CLI, loader, compiler and VM before the first useful result. The GNU linker scripts place these functions and constants near each other. The command-line build defers optional math resolution where supported. Compare a plain layout using `make OUT=build/plain CLI_LAYOUT=0 LAZY_MATH=0`. Embedded hosts choose their own final layout.

A service preloads linked code once, optionally prepares eligible loops, then forks a worker for each request. The launcher and dispatcher release reloadable pages after setup on Linux. Ordinary module globals initialize in the worker. Histories keep bounded effect summaries. No completed request needs to retain its entire source or result. Extra services such as the cache daemon require their own memory budget.

Large files are read into the destination heap string when the file size is stable. The reader still checks the host limit if the file grows. A replacement with no matches can return its input. Other replacements compute the final size before allocating. Typed arrays charge the element width and header against the heap. Digest functions can borrow contiguous byte arrays directly. These choices matter for data movement even in scripts with no eligible JIT loops.

The network event loop starts nonblocking connects, checks for completion on readiness and recycles closed slots. Stale readiness events cannot act on a newly occupied slot. Repeated identical socket write completions use a count in the bounded effect log. Pending effects remain individually visible during cancellation.

## Execution and memory

The linker assigns table indices to direct calls and literals. Each request materializes literals on first use. A loop back edge releases expired local references while closures and suspended jobs retain their own values. Adjacent floating-point operations can keep an unboxed intermediate while preserving operand order and polling boundaries.

Parsed decimal tokens can reference immutable JSON input. Retaining a single token can keep the whole input string alive. Encoding writes directly into the value heap and can replay into a free block if the tail is too small. Synchronous sockets work independently of the task queue. Each write still reports intent and outcome. Linux can use system libmd or fall back to OpenSSL 3. Set `CPPFLAGS=-DSJ_OPENSSL_ONLY` to require the latter.

## Remaining gaps

The [ten-way comparison](../results/README.md) shows the cost of running numerical code in the VM. For instance, the NBody floating-point loop cannot enter the integer JIT. Even the faster of the two script engines took about 54 seconds for five million steps. Rust took 229 ms.

Both HTTP inputs still used more peak RSS than TinyJIT, by 128 and 60 KiB. In a separate 3,000-request diagnostic run the value heap peaked at just 58,792 bytes. Executable pages, libraries and host allocations account for much of the rest. An additional 21 pairs at each size gave median peaks of 1,216 / 1,152 and 1,212 / 1,152 KiB respectively (SuperJIT / TinyJIT). Mandelbrot 1000 changed order across measurements. Three additional pairs gave medians of 1,316 / 1,280 KiB, with SuperJIT ranging from 1,236 to 1,320 KiB.

Four separate short scripts also used more memory than TinyJIT. In a separate check, three byte-identical executable copies each ran the same print script 31 times. Their median peaks ranged from 976 to 1,100 KiB. Small differences in process peaks may vary with the host and the pages resident during startup.

## Compatibility checks

| Surface | Observed result | Limit |
|---|---|---|
| Positive scripts | 61/61 in each of the fuel-limited and default modes | 59 byte matches and two after normalizing temporary paths per mode |
| Imports | 5/5 in each mode | One temporary path normalized per mode |
| FFI example | Same numeric value in both modes | SuperJIT prints `10` where the reference prints `1e+01` |
| Negative scripts | 37 compile rejections and 31 runtime rejections out of 72 | Four ordinary integer cases differ. 63 agree on phase. Nine diagnostics need separate message or position review |
| JIT | Small-integer native loop paths on x86-64 and ARM64, 11 emulated ARM64 emitter cases | Floating point, most calls, recursion and array updates use the interpreter |
| Platforms | Linux x86-64 local regression, sanitizer and performance runs. [CI checks](https://github.com/baiyeweiguang/SuperJIT/actions/workflows/test.yml) on Linux x86-64, Linux ARM64 and macOS | The Linux performance tables cannot establish Apple ARM64 performance |

A reference script whose name mentions JIT can still execute in the VM. Use `--json --dump-jit --dump-ir` for evidence of actual native entry. Keep the last line of stderr as the JSON record when combining diagnostic switches.

## Reading the comparison

Each of the 18 inputs used one fresh process per implementation, on one logical CPU per input. All 180 responses matched the expected bytes. The measurements use SuperJIT [bfb4e7c](https://github.com/baiyeweiguang/SuperJIT/tree/bfb4e7c6c5a740f9a89eb4d3af5545f9b0956ad7) with libffi and TinyJIT 261cca8. Both were rebuilt and matched the measured binaries byte for byte. TinyJIT ran its x86-64 interpreter. The results do not predict ARM64 JIT performance.

The [two tables](../results/README.md) give milliseconds and KiB. Timing includes startup and excludes building native binaries. Other languages use ports from the [historical TinyJIT benchmarks](https://github.com/baiyeweiguang/TinyJIT/tree/3ae366188e9cdf398d97c6d43df2481a5df33069/bench), [Programming Language Benchmarks](https://github.com/hanabi1224/Programming-Language-Benchmarks/tree/ad18b203dd1769724f4eea94fc3ac1e99f6593e0/bench/algorithm) and local adaptations. Data structures and libraries vary, including yyjson for C++ and LuaJIT. HTTP uses loopback TCP with up to 128 outstanding requests and one JSON POST per connection. The script engines run the same event loop. Other ports use batches or async callbacks.

A fresh process's maximum resident set includes touched code pages and allocator overhead. Idle proportional set size is summed across the service process tree with no worker executing. Active worker peaks and optional infrastructure must be measured separately in production. `heap_peak_bytes` alone cannot establish an RSS win.

## Agent workloads

The first eight rows use 101 pairs each in default mode, alternating order on one CPU with the file cache intact. The three record layouts use 11 pairs each with JIT disabled in both engines. Each run checks every row. Cold measurements include startup through exit. Speedup is TinyJIT time divided by SuperJIT time.

Each service test uses 11 independent sessions, preloading the entry point and 30 functions, then warming up once. The short and long runs verify 330 and 11,000 pairs of order requests. Latencies include the socket round trip, fork and execution. Percentiles pool all requests. Idle PSS is the median of 11 process-tree totals at each checkpoint. There is no extra cache daemon, precompilation or forced final collection.

### Time

| Workload / input | SuperJIT 0.4 (ms) | TinyJIT (ms) | Speedup |
|:--|--:|--:|--:|
| Empty file | **0.585** | 0.675 | 1.15× |
| Print one line | **0.628** | 0.731 | 1.16× |
| Recursive fib(20) | **1.696** | 1.992 | 1.17× |
| Sum 20,000 integers | **0.773** | 1.847 | 2.39× |
| JSON round trip | **2.168** | 4.255 | 1.96× |
| Count log entries | **1.646** | 9.222 | 5.60× |
| Update object fields | **2.372** | 3.057 | 1.29× |
| Record ring writes | **1.885** | 3.579 | 1.90× |
| 100K objects | **30.660** | 53.238 | 1.74× |
| 100K i64 + i32 columns | **28.983** | 42.089 | 1.45× |
| 100K i32 + i32 columns | **28.796** | 41.679 | 1.45× |
| 30 calls · median | **0.220** | 0.277 | 1.25× |
| 30 calls · P95 | **0.359** | 0.445 | 1.24× |
| 1,000 calls · median | **0.203** | 0.244 | 1.20× |
| 1,000 calls · P95 | **0.345** | 0.394 | 1.14× |

### Peak RSS and idle service PSS

The last four rows give idle PSS. Change is the percentage difference from TinyJIT.

| Workload / input | SuperJIT 0.4 (KiB) | TinyJIT (KiB) | Change |
|:--|--:|--:|--:|
| Empty file | **944** | 1024 | -7.8% |
| Print one line | 1088 | **1024** | +6.2% |
| Recursive fib(20) | 1076 | **1024** | +5.1% |
| Sum 20,000 integers | 1088 | **1024** | +6.2% |
| JSON round trip | **1092** | 1152 | -5.2% |
| Count log entries | 1084 | **1024** | +5.9% |
| Update object fields | **1088** | 1152 | -5.6% |
| Record ring writes | **1088** | 1152 | -5.6% |
| 100K objects | **2476** | 4560 | -45.7% |
| 100K i64 + i32 columns | **2096** | 2176 | -3.7% |
| 100K i32 + i32 columns | **1716** | 1792 | -4.2% |
| 30 calls · idle PSS | **418** | 468 | -10.7% |
| 128 calls · idle PSS | **426** | 460 | -7.4% |
| 512 calls · idle PSS | **430** | 460 | -6.5% |
| 1,000 calls · idle PSS | **430** | 460 | -6.5% |

## Diagnostics and remaining work

```sh
./sj --request '{"op":"check","source":"let a: u8_array = u16_array(4)"}'
```

The compiler reports `E_TYPE` at line 1, column 5. Static checks cover known type mismatches, some typed stores, literal fractional indices and visible argument conflicts. Input shape, dynamic calls, region identity and actual limits still require runtime checks. For recovery, read `error.phase` and `error.code` before inspecting the message. Reconcile effects before retrying.

Closures capture snapshots. Type inference and generic constraints remain limited. Native libraries need trusted declarations. ARM64 register evaluation is restricted. IPC and SJP1 cannot consume TinyJIT binary formats. HTTP uses system curl without connection pooling. Services retain no durable task history. Use OS quotas and isolation for untrusted code.
