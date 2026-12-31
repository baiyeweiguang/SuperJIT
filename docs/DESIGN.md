# SuperJIT Design Notes

**English** | [中文](DESIGN_CN.md) · [Home](../README.md) · [Agent specification](AGENT_SPEC.md)

## 1. Request ownership

An agent can send a different program on each request while the host keeps a stable tool catalog. An engine owns its trusted root, capability set, registrations and linked imports. A request owns its entry, module instances, heap, VM stack, jobs, output and effects. A second call sees freshly initialized globals.

```text
file, batch, IPC worker or C host
    → engine → resolve imports → compile or load unlinked code → link
    → instantiate per request → VM ⇄ guarded native loops
    → finish jobs → encode result, output, effects and diagnostics
```

[main.cpp](../src/main.cpp) handles CLI modes. [embed.cpp](../src/embed.cpp) implements the [C ABI](../src/sj.h). Bind an engine to one host thread. Register synchronous callbacks with `sj_register`, optionally call `sj_preload`, then call `sj_request`. Copy the response before the next API call. Callback output stays owned by the host and must remain valid until the next engine call. See [embed.c](../examples/embed.c).

## 2. Compilation and linking

[compiler.cpp](../src/compiler.cpp) lowers expressions directly into stack instructions. Static information catches known type conflicts, invalid names and incompatible argument counts. [code.hpp](../src/code.hpp) defines an eight-byte builder instruction. After linking, functions use four-byte words with a side table for wide operands when this reduces size. The cache still serializes unlinked instructions. Line and column deltas share one byte in the common case, with a restart every 32 instructions. Error lookup decodes at most one block.

For literals with 1–31 unique static keys, linking replaces key pushes with a shared ordered descriptor and relocates branches. The heap caches the most recent descriptor weakly and clears it on sweep. Dynamic keys and spreads keep general object construction.

[imports.cpp](../src/imports.cpp) resolves literal paths inside the host root. [engine.cpp](../src/engine.cpp) links exports, call targets and tools after loading dependencies. Only an unlinked unit can enter the [module cache](MODULE_CACHE.md). Process-local addresses, host callbacks and task inputs stay out of portable storage.

[vm.cpp](../src/vm.cpp) dispatches instructions, tracks source positions, retains call frames and checks budgets. Ordinary direct self-recursion can reuse the execution loop. Other calls remain subject to stack limits. A failure reports phase and code as well as available path, source location and call trace.

## 3. Values and collection

Each stack or heap slot occupies four bytes. Nil, booleans and integers in the range −2³⁰ through 2³¹−1 fit in a slot. Wider machine numbers use heap storage as needed. Numeric tokens can survive a JSON round trip without a conversion to double. A request's arena reserves address space up front and touches pages as allocations arrive.

[heap.cpp](../src/heap.cpp) implements scalar boxes, byte strings, typed buffers, arrays, maps and records. A generic array uses stable descriptors and may relocate its backing slots. Typed arrays store elements at their declared width. Equal field layouts can share keys across records. Adding or removing a field converts the record to a general object in place so existing aliases still work.

The non-moving collector marks the stack, inputs, module globals, literals, suspended tasks and live native borrows. It walks children incrementally and rebuilds size-indexed free lists while sweeping. A large allocation can trigger another check before a call. `--gc-end` retains the result as a root while collecting once more before serialization.

The default 64 MiB heap budget covers values and charged raw regions. Account separately for the compiler, host, envelope, output, code pages, fiber stacks, worker heaps, native libraries and subprocesses.

## 4. Native loops

[jit.cpp](../src/jit.cpp) counts loop backedges with a default threshold of 64. Straight-line small-integer loops check and commit each trip as a unit. These regions alone support ahead-of-request preparation. The [numeric compiler](../src/native_loop.cpp) specializes other eligible loops using the current inputs. Use `--json --dump-jit` to inspect region bounds, array views, inline counts and native execution counters. Either `--no-jit` or a positive fuel budget selects interpretation.

The [x86-64 and ARM64 emitters](../src/loop_asm.hpp) keep scalars and expression results in caller-saved floating-point registers, spilling to a private frame. The compiler gives frequently used inner-loop variables priority for registers and forwards temporary results to adjacent consumers. Double arithmetic and square roots preserve evaluation order. Signed 31-bit integers are exactly representable in double registers and checked after arithmetic. Unordered comparisons fall back to the VM. Every chunk returns after at most 4,096 dynamic backedges for deadline and task checks.

Each invocation checks array layouts anew and bounds-checks every access. Supported layouts include byte, int and f64 buffers and selected ordinary arrays. Small integer slots can be accessed directly. For read-only arrays of boxed doubles, native loads check the handle, arena extent and object header before reading the payload. Only writable boxed arrays require private copies, limited to 8,192 elements in total per invocation. Aliased boxed views, mixed representations and oversized copies fall back. Borrowed addresses never cross an allocation, collection, host call or task switch during native execution.

The compiler handles branches, nested loops, straight-line numeric functions and selected direct procedure calls. Ordinary side exits resume at a statement boundary, preserving completed writes. Expanded procedures may write arrays only through private copies. A failed guard discards the chunk before replay in the VM. Closures, dynamic dispatch, foreign calls and unsupported instructions stay in the interpreter.

Signed i64 arithmetic preserves all bits across register moves and spills. Division, remainder, overflow and array representation guards return control to the VM when necessary. Direct self-recursive integer functions can take an int buffer or a privately owned `raw_ptr<int>` or `raw_slice<int>` as their first argument. Entry checks cover the layout and constant indices used in the unconditional prefix. A shorter view stays in the VM. The view length is invariant across self-calls, so subsequent constant indices can reuse bounds proven within the block. For immediately consumed array indices, ARM64 can check the small-integer range and array bounds together with an unsigned 64-bit comparison. Fusing a multiply and add also requires proof that the intermediate fits. Guard failure resumes before the arithmetic. A scratch area grows on demand according to the maximum operand depth and local count of each compiled function, up to 4 KiB. Hardware calls return values directly and propagate guard failures through the carry flag. Each chunk permits 32 frames and at most 4,096 function entries. The compiler tracks literals and local operands without copying them to temporary slots. Integer recursion records the definitely assigned locals in each exit snapshot. Uninitialized slots become nil during recovery. On ARM64, x9 through x15 hold local or temporary values within each basic block. Calls and control-flow joins spill live values. A failing guard saves the register values from before the interrupted instruction. Guard and budget exits use snapshots to restore locals, pending operands and continuations at the interrupted instruction. Completed writes remain visible. Single-argument self-recursion also supports selected tagged operations, including nil checks, small integer addition and subtraction, fixed record reads and writes, and construction of one fixed layout. Field offsets are verified against the current heap at entry and shape guards precede memory access. A constructor borrows at most 512 whole records within the current GC budget. Every exit commits only completed objects and returns unused space before polling. Dynamic dispatch and mutual recursion remain in the VM. The VM can evaluate short, pure field projections with nil checks without building a call frame. A shape mismatch or an upcoming poll selects ordinary dispatch.

Small regions share 16-byte aligned space in a private pool. Only the owning VM or unpublished preloader may append code. Published preload images are immutable. Use `--json` to compare `jit_mapped_bytes` (whole pages), `jit_bytes` (code), `jit_scratch_bytes` (recursive scratch high water), `vm_code_bytes` and `vm_position_bytes` (linked vector capacities). Combine `--dump-jit --dump-ir` to emit `jit code INDEX SIZE HEX` on stderr for offline disassembly. Record entries and allocations appear as `jit_record_calls` and `jit_record_allocations`.

The diagnostic field `jit_recursive_calls` counts recursive native entries separately from `jit_iterations` for loop backedges. The ratio `jit_instructions / steps` measures the share of accounted bytecode work in native code. Inlining changes these counts and builtin internals are opaque, so this ratio cannot predict the share of CPU time.

Linux changes code pages from writable to executable. Apple ARM64 uses system JIT write protection. Mapping failure leaves the interpreter available.

```sh
printf 'let i=0; while(i<1000){i+=1}; print(i)' | ./sj --jit-warmup --dump-jit --dump-ir -
./sj --check --dump-bytecode examples/orders.sj
```

The first command reports region bounds, byte counts, guards and writebacks on stderr. `--prejit` can populate a bounded set of regions before workers fork. Shared code reads a caller-provided frame. Mutable values and execution counters belong to the request.

## 5. Processes and I/O

[zygote.cpp](../src/zygote.cpp) separates the owner process, single-threaded dispatcher and per-request worker. The dispatcher watches the owner pipe and child process groups. Loaded code can remain shared by copy-on-write. The [standalone client](../src/ipc_cli.cpp) has no VM dependency.

[tasks.cpp](../src/tasks.cpp) schedules timers, stackful fibers and threads. [net.cpp](../src/net.cpp) handles loopback sockets. Readiness snapshots carry a generation with each slot so descriptor reuse cannot transfer a stale event to a new connection. [os.cpp](../src/os.cpp) tracks child groups and pipes. The dispatcher acknowledges external intents before execution and retains a bounded [effect history](ZYGOTE_IPC.md).

## 6. Startup and measurement

On glibc with GNU BFD ld, the standalone CLI groups startup, IPC and common execution paths using [cli-text.ld](../src/cli-text.ld), [cli-data.ld](../src/cli-data.ld) and [cli-optional.ld](../src/cli-optional.ld). Unmatched functions retain the default layout. The static library uses its host's layout. Optional math entry points can be loaded on demand.

After preload, the Linux launcher and dispatcher each release clean, reloadable pages of the main executable once. Writable segments, relocated data, dynamic libraries and generated code remain intact. Later page faults count toward request latency. Compare a plain build with `make OUT=build/plain CLI_LAYOUT=0 LAZY_MATH=0`.

The [measurements](../results/README.md) distinguish a fresh process's maximum RSS from the sum of idle service PSS. The latter apportions shared pages. Neither metric is a limit on the aggregate memory of concurrent jobs.
