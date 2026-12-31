# Zygote and Local IPC

**English** | [中文](ZYGOTE_IPC_CN.md) · [Home](../README.md) · [Agent specification](AGENT_SPEC.md)

The launcher owns a single-threaded dispatcher. The dispatcher preloads the application without running its top level, then forks a fresh worker for each execution request. Preloaded code can be shared. Globals, input, execution counters and the value heap belong to the worker.

## Start and call

```sh
dir=$(mktemp -d)
./sj --zygote "$dir/sj.sock" examples/zygote_app.sj &
owner=$!
while [ ! -S "$dir/sj.sock" ] && kill -0 "$owner" 2>/dev/null; do sleep 0.05; done
./superjit-ipc-cli "$dir/sj.sock" '{"op":"call","id":"one","function":"add_task","args":[41]}'
./sj --ipc "$dir/sj.sock" '{"op":"run","id":"two","source":"return input.id","input":{"id":9007199254740993}}'
./sj --ipc "$dir/sj.sock" '{"op":"status","id":"one"}'
./sj --ipc "$dir/sj.sock" '{"op":"stats"}'
kill "$owner"
wait "$owner"
```

The first result is `{"value":42,"calls":1}`. Each call initializes the counter again. Run `python3 -B examples/agent_supervisor.py` for a self-contained [supervisor](../examples/agent_supervisor.py) and [client](../examples/zygote_client.py).

## Framing

Open one Unix stream connection per exchange. Send a four-byte unsigned big-endian byte count followed by one UTF-8 JSON object of 1–1,048,576 bytes. The reply uses the same format. The prefix is excluded from its own count. Read until the requested length has arrived. Keep the socket open until the response is complete.

Both command-line clients take `-` for a request from stdin. Exit codes are 0 for success, 1 for a service error and 2 for usage or transport failure. The standalone client has a default total deadline of 75 seconds. `SJ_IPC_TIMEOUT_MS` accepts 1–600,000 ms. A client timeout leaves the final state uncertain. Query the task over another connection.

## Operations and identity

| Operation | Request fields and effect |
|---|---|
| `describe` | List available tools and arities without initializing application globals |
| `check` | Compile and link `source` without execution |
| `run` | Execute `source` with optional `input` and array `args` |
| `call` | Invoke a preloaded `function` with positional `args` |
| `status` | Query `id` for its current state and effect history |
| `cancel` | Stop the task named by `id` and wait for cleanup confirmation |
| `stats` | Return active jobs, limits, totals and dispatcher cache metrics |

Use a unique `id` for tasks you may later query. Allowed characters are ASCII letters, digits, dot, underscore and hyphen, with length 1–64. The server can assign an ID if omitted. A live or retained duplicate produces `DUPLICATE`. Reuse becomes possible after eviction or restart. The service is not a durable deduplication store.

A normal execution reply includes `ok`, `result` or `error`, `stdout`, `effects`, `stats`, `id`, `state` and `confirmed`. To omit cache and VM statistics for short calls, add `"stats":false` to a `call`, `run`, `check` or `describe` request. For example, `{"op":"call","function":"plus","args":[41],"stats":false}` still returns the result, effects and confirmation. The `stats` control operation is unchanged. Control and framing errors can have fewer fields. Keep large integers lossless in the client. For clients that parse every number as a double, agree on string IDs first.

## Lifetimes and deadlines

The dispatcher admits eight concurrent jobs and 32 connections. It accepts a batch bounded by the available worker slots, with one connection per turn when saturated so control requests can still make progress. Each client is checked for disconnection before dispatch. Immediately launched workers inherit the validated request. Queued requests keep only the wire frame and decode it again in the child. At the connection limit, it pauses accept until a slot is free. Time in the kernel listen queue precedes the service timeout. Use a client deadline to bound the entire exchange. When all workers are busy, anonymous requests up to 16 KiB including the frame header with a timeout above 8 ms can wait in arrival order. Up to 16 requests may wait for up to 8 ms. The dispatcher returns `BUSY` on expiry, overflow or ineligibility. Disconnecting while waiting removes the request. Named tasks always get immediate admission or rejection so status and cancellation stay unambiguous.

Input and reply transfers each have a five-second budget. Service timeouts start after validation, include admission time, default to 10,000 ms and range from 1 to 60,000 ms.

Tasks progress from `running` through optional `stopping` to `succeeded`, `failed`, `cancelled` or `timed_out`. Closing the execution connection can cancel a running task. A timeout or cancellation terminates the worker process group and registered tool groups. `confirmed` indicates the worker was reaped and tracked groups disappeared. If a cancellation wait exceeds five seconds, query again after `UNCONFIRMED`. A completion that won the race can still return its actual terminal state.

Send SIGTERM to the launcher on normal shutdown. The dispatcher also observes the owner's pipe closing unexpectedly. Killing the dispatcher directly can bypass cleanup. Restart after changing preloaded files.

## External effects

The worker sends an intent before a file mutation, process launch, HTTP request or host callback. The dispatcher acknowledges it and records an uncertain outcome until completion arrives. Pending operations appear as `unknown`. Confirmed operations appear as `completed`. Adjacent successful loopback `sock_write` events may be combined. Their `count` defaults to one. A series of writes can still represent a partial application-level message.

```json
{"op":"status","id":"invoice-7"}
```

Check the returned `effects` against durable business state before retrying. A cancelled task may already have changed an external system. Completion confirms the local operation only. Use your own idempotency key for external writes.

Each task has a 64 KiB effect log with targets truncated to 256 UTF-8 bytes. HTTP URLs are omitted. The dispatcher retains up to 128 completed IDs and 512 KiB of serialized effect fields. Old entries expire first. Inspect `retained` and `retained_effect_bytes`. History excludes full results, input, source and tool output. An evicted or lost record yields `NOT_FOUND`.

## Capabilities and limits

Create a private socket directory. Socket permissions are 0600. A client with access can submit code, use all capabilities granted to the service, inspect tasks and cancel work. Separate trust domains using OS accounts, process isolation, resource limits and network policy.

- By default external I/O is denied. Source imports can still open code inside `--root`. `--allow read,write,process,net,env,shell,ffi` lists possible grants. Issue the smallest subset needed.
- `proc_run(program, argv, options)` accepts string arguments and optional `stdin`, `cwd` and `timeout_ms`. Its default tool deadline is 30 seconds. Read `code`, `stdout`, `stderr` and `timed_out`. With `proc_start`, close stdin via `fd_close` and reap with `proc_wait_handle`. `process` permits arbitrary programs under the host account, including shells. `shell` additionally enables command strings without an explicit argument array.
- `http_get(url[, options])` and `http_post(url, text[, options])` accept a timeout in milliseconds or an object with `timeout_ms`. The default is ten seconds. Automatic redirection is disabled. The curl client can reach internal services and uses host proxy settings.
- `env` exposes the host environment. Changes are request-local. `ffi` grants native code the privileges of the process. See [C functions](LANGUAGE.md#c-functions).
- `SJ_WORKER_AS_MIB` optionally sets an address-space limit for a worker and its tools. Mappings and libraries count towards it. Independent OS limits are required to control aggregate resident memory.
