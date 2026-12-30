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

The single pairs for MerkleTrees 17 and HTTP 3000 took 3.3% and 1.6% longer. Both follow-up medians favored SuperJIT, across five and 21 pairs respectively. The original samples remain in the tables. Peak RSS exceeded TinyJIT by 36 KiB for Mandelbrot 1000, 80 KiB for HTTP 500 and 64 KiB for HTTP 3000. In the 3,000-request diagnostic run the value heap peaked at just 58,792 bytes. Executable pages, libraries and host allocations account for much of the rest.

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

The home page shows the original benchmark names in order. The [two detailed tables](../results/README.md) include Agent startup, realistic order handling and independent record layouts. Compare the same script, CPU, operating system and measurement definition. Linux x86-64 uses TinyJIT's interpreter. Its published ARM64 runs use a different execution path. One pass over a long workload is a compatibility and performance sample. Repeated short runs and fresh service sessions are reported separately.

A fresh process's maximum resident set includes touched code pages and allocator overhead. Idle proportional set size is summed across the service process tree with no worker executing. Active worker peaks and optional infrastructure must be measured separately in production. `heap_peak_bytes` alone cannot establish an RSS win.

## Diagnostics and remaining work

```sh
./sj --request '{"op":"check","source":"let a: u8_array = u16_array(4)"}'
```

The compiler reports `E_TYPE` at line 1, column 5. Static checks cover known type mismatches, some typed stores, literal fractional indices and visible argument conflicts. Input shape, dynamic calls, region identity and actual limits still require runtime checks. For recovery, read `error.phase` and `error.code` before inspecting the message. Reconcile effects before retrying.

Closures capture snapshots. Type inference and generic constraints remain limited. Native libraries need trusted declarations. ARM64 register evaluation is restricted. IPC and SJP1 cannot consume TinyJIT binary formats. HTTP uses system curl without connection pooling. Services retain no durable task history. Use OS quotas and isolation for untrusted code.
