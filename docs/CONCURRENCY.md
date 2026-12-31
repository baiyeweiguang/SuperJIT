# Concurrency, Coroutines and Threads

**English** | [中文](CONCURRENCY_CN.md) · [Home](../README.md) · [IPC](ZYGOTE_IPC.md)

Scheduling state belongs to one request. Programs that do not use these facilities need no fiber stacks, notification pipes or worker threads. [tasks.cpp](../src/tasks.cpp) implements the scheduler. [net.cpp](../src/net.cpp) connects readiness events to it.

## Choosing an execution model

| Form | Execution | Data and results |
|---|---|---|
| `coroutine fn` or yielding `thread fn` | Advance manually | Shared heap, next value via `resume` or `send` |
| `async fn` or `spawn f(a)` | Ready queue, driven by waits or the event loop | Shared heap, result via `await` or `join` |
| `pthread fn`, non-yielding `thread fn` or `pthread f(a)` | Starts a POSIX thread | Separate VM and heap, join to receive copied data |
| `parallel for` and `parallel foreach` | Up to four native workers for recognized safe loops | Contiguous ranges, sequential execution for unrecognized effects or early exits |

## Manual resumption

```ts
coroutine fn counter(n) {
    let delta = yield n
    return n + delta
}
let c = counter(7)
print(resume(c), send(c, 4), coroutine_done(c))
```

This prints `7 11 true`. Awaiting a coroutine directly advances it to the final result. The suspended stack, arguments, exceptions and results remain visible to collection. Completed fibers leave at most two reusable stack mappings. The first two stacks are reserved individually. As concurrency grows, the scheduler reserves groups of up to 16 stacks. Adjacent stacks share an inaccessible guard page. Each stack becomes writable on first use. Larger groups are unmapped when their last fiber finishes. If a reservation fails, the scheduler retries with smaller groups down to a single stack.

Standard Linux and macOS x86-64 and ARM64 builds switch stacks on the same thread, saving the nonvolatile registers and floating-point control state. Fibers share the thread signal mask. Foreign functions that change it must restore it before returning. ASan, arm64e and CET-enabled builds use the system `ucontext` implementation. Hosts that need a separate signal mask per fiber can build with `-DSJ_USE_UCONTEXT`.

## Waiting and cancellation

```ts
async fn delayed(delay, name) {
    await sleep_async(delay)
    return name
}
let a = delayed(40, "a")
let b = delayed(5, "b")
print(await_any([a,b]))
print(await_all([a,b]))
```

`await_any` yields the first completed result. The other handle remains usable. `await_all` preserves input order. Awaiting an ordinary value yields that value. `await_timeout(t, ms)` requests cancellation of the target and associated children on timeout, then throws `"await timeout"`. Use `task_done`, `task_cancel` and `async_pending` to manage outstanding work.

`run_event_loop([ms])` waits and returns the number of completed scheduled tasks. A timeout leaves unfinished work pending. At entry return the runtime drains scheduled jobs. An unobserved failure can fail the request. Manual coroutines require explicit advancement.

The cooperative scheduler polls sockets, child pipes, timers and worker notifications. CPU-bound code can delay other fibers. Use separate workers, instruction budgets and service deadlines for long computations. Check [effects](ZYGOTE_IPC.md#external-effects) before retrying cancelled work.

## Native workers

```ts
pthread fn worker(counter, data) {
    atomic_add(counter, 1)
    data[0] += 10
    return data
}
let counter = atomic(0)
let a = [3]
let t = worker(counter, a)
let b = join(t)
print(a[0], b[0], atomic_load(counter))
```

The result is `3 13 1`. Workers start from a snapshot. Ordinary objects, closure slots and module state are private. Returned data graphs preserve aliases. Raw regions, functions, instances and task handles cannot be exported as worker results. Workers do not inherit host callbacks or external tool capabilities and cannot create nested native workers.

Use `atomic`, `mutex` or `cond` for shared state. Element access on shared raw regions is protected. A compound read and write still requires synchronization. Only the allocating heap can release a region.

One request can hold 16,384 task handles, 128 simultaneous coroutine stacks and eight unjoined native workers. Each worker has its own value heap of up to 64 MiB. The parent heap limit excludes these additional stacks and heaps.

## Loopback TCP and readiness

Enable `--allow net` and use `tcp_listen(0)` to choose an available IPv4 loopback port. `sock_port(listener)` retrieves it. `tcp_connect(port)` in a synchronous event loop can return while connection setup is pending. Watch for writability and verify `sock_error`. An async caller can yield until the connection is ready.

1. Register `net_watch(handle, mask)` with 1 for reading, 2 for writing, 3 for both or 0 to unregister.
2. `net_wait(ms)` returns the number of ready handles. Read `net_ready(i)` before the next wait. The packed value is `(handle << 2) | mask`. A missing or stale event returns −1.
3. `sock_accept` and `sock_read` return `nil` on a synchronous would-block condition. An empty read signals EOF. `sock_write` can return a short count. Handle unsent bytes explicitly. Fibers can suspend on these operations.
4. `sock_close` closes a slot and wakes pending waiters. Slots can be reused. Discard the old number. The limit is 1,024 simultaneous sockets per request. Handles address the request table only.

For outbound HTTP, `std/http` uses system curl. The local TCP interface and its readiness loop are independent of that client.
