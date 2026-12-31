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

Mandelbrot 1000 and both HTTP inputs used more peak RSS than TinyJIT. MerkleTrees 17 had a higher median time. These [interpreter measurements](../results/README.md) include touched code pages and host allocations. See the [native loop design](DESIGN.md#4-native-loops) for default-mode behavior.

## Compatibility checks

| Surface | Observed result | Limit |
|---|---|---|
| Positive scripts | 61/61 in each of the fuel-limited and default modes | 59 byte matches and two after normalizing temporary paths per mode |
| Imports | 5/5 in each mode | One temporary path normalized per mode |
| FFI example | Same numeric value in both modes | SuperJIT prints `10` where the reference prints `1e+01` |
| Negative scripts | 37 compile rejections and 31 runtime rejections out of 72 | Four ordinary integer cases differ. 63 agree on phase. Nine diagnostics need separate message or position review |
| JIT | Small integers, doubles, guarded array access, branches, nested loops, signed i64 arithmetic and selected direct calls including integer self-recursion. 59 differential cases passed on x86-64 and emulated Linux ARM64 | Selected fixed-record recursion runs natively. Dynamic calls and unsupported types use the VM. New paths tested under ARM64 emulation |
| Platforms | Linux x86-64 local regression, sanitizer and performance runs. [CI checks](https://github.com/baiyeweiguang/SuperJIT/actions/workflows/test.yml) on Linux x86-64, Linux ARM64 and macOS | The Linux performance tables cannot establish Apple ARM64 performance |

A reference script whose name mentions JIT can still execute in the VM. Use `--json --dump-jit --dump-ir` for evidence of actual native entry. Keep the last line of stderr as the JSON record when combining diagnostic switches.

## Agent workloads

Both engines used `--no-jit` in fresh processes. The first eight rows have 101 pairs each. Each record layout has 11 pairs. We alternated launch order on CPU 3 with the file cache intact. Values are medians. SuperJIT peak RSS for an empty file ranged from 940 to 1,148 KiB.

| Input | SuperJIT (ms) | TinyJIT (ms) | SuperJIT RSS (KiB) | TinyJIT RSS (KiB) |
|:--|--:|--:|--:|--:|
| Empty file | **0.593** | 0.682 | 1,084 | **1,024** |
| Print one line | **0.620** | 0.732 | 1,104 | **1,024** |
| Recursive fib(20) | **1.748** | 1.980 | 1,100 | **1,024** |
| Sum 20K integers | **1.586** | 1.867 | 1,104 | **1,024** |
| JSON round trip | **2.165** | 4.249 | **1,104** | 1,152 |
| Log count | **1.621** | 9.253 | 1,104 | **1,024** |
| Object updates | **2.441** | 3.105 | **1,104** | 1,152 |
| Record ring | **1.924** | 3.589 | **1,104** | 1,152 |
| 100K objects | **30.247** | 69.949 | **2,476** | 4,560 |
| 100K i64 + i32 | **29.093** | 56.497 | **2,092** | 2,176 |
| 100K i32 + i32 | **45.761** | 58.554 | **1,708** | 1,792 |

The order service preloaded the entry point and 30 functions, warmed up once per session and verified 1,000 pairs of calls in each of 11 independent sessions. Requests set `jit=false` for SuperJIT. The TinyJIT service used `--no-jit`. Across all 11,000 pairs, round trips took 201 / 242 µs at the median and 324 / 391 µs at P95 (SuperJIT / TinyJIT). Median total idle PSS across the service process tree was 362 / 446 KiB after 1,000 calls. This includes the launcher and dispatcher. Active worker peaks require separate measurement.

## Diagnostics and remaining work

```sh
./sj --request '{"op":"check","source":"let a: u8_array = u16_array(4)"}'
```

The compiler reports `E_TYPE` at line 1, column 5. Static checks cover known type mismatches, some typed stores, literal fractional indices and visible argument conflicts. Input shape, dynamic calls, region identity and actual limits still require runtime checks. For recovery, read `error.phase` and `error.code` before inspecting the message. Reconcile effects before retrying.

Closures capture snapshots. Type inference and generic constraints remain limited. Native libraries need trusted declarations. ARM64 register evaluation is restricted. IPC and SJP1 cannot consume TinyJIT binary formats. HTTP uses system curl without connection pooling. Services retain no durable task history. Use OS quotas and isolation for untrusted code.
