# SuperJIT Agent Specification

[English home](../README.md) · [中文首页](../README_CN.md) · [Language](LANGUAGE.md) · [IPC](ZYGOTE_IPC.md)

This document describes the 0.4 request contract. For a deployed engine, discover registered tools first. Its catalog reflects the host, application and grants.

## Start with a request

```sh
./sj --describe --preload examples/tools.sj
./sj --batch --preload examples/tools.sj <<'JSON'
{"op":"check","source":"import { selectOrders } from './tools.sj'; return selectOrders(input, 100)"}
{"op":"run","source":"import { selectOrders } from './tools.sj'; return selectOrders(input, 100)","input":[{"id":9007199254740993,"status":"open","cents":450}]}
{"op":"call","function":"selectOrders","args":[[],100]}
JSON
```

The run yields `{"ids":[9007199254740993],"inspected":1}`. The following call yields `{"ids":[],"inspected":0}`. Each entry gets fresh globals. Batch reads one JSON object per line and returns one response per line. A single invocation accepts `./sj --request JSON` or `./sj --request -`. The [C API](../src/sj.h) accepts the same UTF-8 request bytes. A socket adds [length framing and lifecycle operations](ZYGOTE_IPC.md).

## Request fields

| Field | Type | Meaning |
|---|---|---|
| `op` | string | `run` by default, or `check`, `call`, `describe` |
| `source` | string | Entry text for run or check. Supply data separately via input |
| `input` | JSON value | Global `input` for this task |
| `args` | array | Positional arguments. Script entries can use `arg()` or `arg(i)` |
| `str_arg` | string | Available through `str_arg()`. Appended to positional arguments for call |
| `function` | string | Preloaded function for a call. Use a `kind=call` name from describe |
| `check` | boolean | Preflight without running application code |
| `heap_bytes` | unsigned integer | Default 64 MiB, maximum 512 MiB for one VM |
| `output_bytes` | unsigned integer | Default 512 KiB, maximum 4 MiB. The IPC frame also bounds the envelope |
| `fuel` | unsigned integer | Positive values limit interpreted instructions. Zero disables this limit |
| `timeout_ms` | unsigned integer | Engine default 0, maximum one day. Service default 10,000, range 1–60,000 |
| `jit`, `jit_threshold` | boolean, unsigned integer | Enabled by default, threshold 64. Fuel selects the interpreter |
| `gc_end` | boolean | Collect once more with the result rooted before encoding |
| `id` | string | IPC task identity. Choose a unique ID before submitting effects |

Root, module paths, cache selection, read limits, tool registrations and permissions are host configuration. Request data cannot confer authority. A VM heap ceiling excludes compiler, host and subprocess memory. An instruction count cannot interrupt a blocked native function. Isolate untrusted code at the OS level.

## Response and retry contract

1. Inspect `ok` first. On success read `result` as JSON. `stdout` is diagnostic output. The response also contains `effects` and `stats`.
2. On failure read `error.phase`, `code`, `message` and available `file`, `line`, `column` and `stack`. Lines and columns start at one. Columns count UTF-8 bytes. Example preflight failure for `let a: u8_array = u16_array(4)` is `E_TYPE` at line 1, column 5.
3. Fix compile and link errors in the source or tool selection. A successful check cannot predict missing input fields, actual array indices, delegated effects or native ABI validity. A permission error requires a host decision.
4. After a timeout, disconnect or cancellation, use `status` on a second connection. Reconcile `completed` and `unknown` operations using application state. Replaying a task may duplicate effects. Consecutive completed socket writes may carry a `count`. The service keeps bounded volatile history.
5. Record `stats.vm.heap_peak_bytes` and `stats.vm.heap_used_bytes` separately from process RSS. `jit_runs` and `jit_iterations` show whether native execution occurred. Inspect `stats.cache` to distinguish entry compilations from reusable imports.

## Script generation

```text
program      = { import | declaration | statement }
import       = "import" string [ "as" name ]
             | "import" "{" names "}" "from" string
declaration  = [ "export" ] ( binding | function | class | struct | type_alias )
binding      = ( "let" | "const" ) pattern [ ":" type ] "=" expression
function     = [ "async" | "coroutine" | "thread" | "pthread" ]
               ( "fn" | "function" ) name "(" [ parameters ] ")" [ ":" type ] block
block        = "{" { declaration | statement } "}"
statement    = expression | block | branch | loop | try_catch
             | "return" [ expression ] | "throw" expression | "break" | "continue"
```

This is a generation subset. See [the language reference](LANGUAGE.md) for patterns, classes, C declarations, type conversions, control flow and examples. Prefer literal imports and explicit widths. Define helpers before the entry that consumes them. Return plain JSON data and keep VM handles inside the request. Match exact integer IDs end to end. Each closure captures the current values of outer slots. Strings use byte indexing.

## Capability selection

| Grant | Scope |
|---|---|
| `read` | Rooted regular files, metadata, directory listing and task-local directory changes |
| `write` | File and directory mutation under the configured root |
| `net` | Loopback sockets and HTTP(S) requests via system curl |
| `env` | Ambient environment access and per-request overrides |
| `process` | Execute programs with argument arrays, manage subprocesses and pipes |
| `shell` | With `process`, permit a command string without an argument array |
| `ffi` | Invoke trusted native code with process privileges |

Source imports remain possible inside the trusted root. Treat `process` and `ffi` as full host access. Use narrowly registered host calls where possible.

## Tool catalog

`result.tools` supplies `name`, `kind`, `min_args` and `max_args`. Built-ins include `permitted` and, when needed, `requires`. Standard members also include `module` and `member`. A host callback has kind `host`. Preloaded functions have kind `call`. A negative maximum denotes an open variadic signature.

The following catalog is generated from a stock build. Parentheses show accepted argument counts. A capability appears in brackets. Some operations require additional checks on argument values.

### Global functions A–F

- `__await(1)`
- `__parallel(4)`
- `__parallel_each(2)`
- `__regex(2)`
- `__spawn(2)`
- `__yield(1)`
- `abs(1)`
- `acos(1)`
- `acosh(1)`
- `append(2)`
- `arg(0–1)`
- `array(2)`
- `asin(1)`
- `asinh(1)`
- `asm(1–5)`
- `assert(1–2)`
- `async_all(1)`
- `async_cancel(1)`
- `async_done(1)`
- `async_pending(0)`
- `async_race(1)`
- `async_run(0–1)`
- `async_sleep(1)`
- `atan(1)`
- `atan2(2)`
- `atanh(1)`
- `atomic(1)`
- `atomic_add(2)`
- `atomic_cas(3)`
- `atomic_exchange(2)`
- `atomic_free(1)`
- `atomic_load(1)`
- `atomic_store(2)`
- `atomic_sub(2)`
- `await_all(1)`
- `await_any(1)`
- `await_race(1)`
- `await_timeout(2)`
- `byte_array(1–2)`
- `cbrt(1)`
- `ceil(1)`
- `char_code(2)`
- `clamp(3)`
- `clz32(1)`
- `cond(0)`
- `cond_broadcast(1)`
- `cond_free(1)`
- `cond_signal(1)`
- `cond_wait(2)`
- `cond_wait_async(2)`
- `copysign(2)`
- `coroutine_done(1)`
- `cos(1)`
- `cosh(1)`
- `deg(1)`
- `degrees(1)`
- `double_array(1–2)`
- `erf(1)`
- `erfc(1)`
- `exp(1)`
- `exp2(1)`
- `expm1(1)`
- `f32(1)`
- `f32_array(1–2)`
- `f64(1)`
- `f64_array(1–2)`
- `fabs(1)`
- `float32_array(1–2)`
- `float64_array(1–2)`
- `float_array(1–2)`
- `floor(1)`
- `fma(3)`
- `fmod(2)`
- `frexp(1)`
- `fround(1)`

### Global functions G–O

- `gamma(1)`
- `gcd(0–65535)`
- `hypot(0–65535)`
- `i16(1)`
- `i16_array(1–2)`
- `i32(1)`
- `i32_array(1–2)`
- `i64(1)`
- `i64_array(1–2)`
- `i8(1)`
- `i8_array(1–2)`
- `imul(2)`
- `int(1)`
- `int16_array(1–2)`
- `int32_array(1–2)`
- `int64_array(1–2)`
- `int8_array(1–2)`
- `int_array(1–2)`
- `isclose(2–4)`
- `isfinite(1)`
- `isinf(1)`
- `isnan(1)`
- `isqrt(1)`
- `join(1)`
- `lcm(0–65535)`
- `ldexp(2)`
- `len(1)`
- `lgamma(1)`
- `log(1–2)`
- `log10(1)`
- `log1p(1)`
- `log2(1)`
- `max(0–65535)`
- `min(0–65535)`
- `modf(1)`
- `mutex(0)`
- `mutex_free(1)`
- `mutex_lock(1)`
- `mutex_lock_async(1)`
- `mutex_trylock(1)`
- `mutex_unlock(1)`
- `nextafter(2)`
- `object_merge(2)`

### Global functions P–S

- `pow(2)`
- `print(0–65535)`
- `pthread_cond_broadcast(1)`
- `pthread_cond_destroy(1)`
- `pthread_cond_init(0)`
- `pthread_cond_signal(1)`
- `pthread_cond_wait(2)`
- `pthread_create(1–2)`
- `pthread_join(1)`
- `pthread_mutex_destroy(1)`
- `pthread_mutex_init(0)`
- `pthread_mutex_lock(1)`
- `pthread_mutex_trylock(1)`
- `pthread_mutex_unlock(1)`
- `pthread_self(0)`
- `pthread_sleep_ms(1)`
- `pthread_spawn(1–2)`
- `pthread_yield(0)`
- `push(2)`
- `rad(1)`
- `radians(1)`
- `random(0–1)`
- `raw_address(1)`
- `raw_alloc(1)`
- `raw_free_memory(1)`
- `raw_null(0)`
- `raw_ptr_from_address(1)`
- `raw_ptr_of(1)`
- `raw_slice_from_address(2)`
- `raw_slice_of(2)`
- `regex_find(2)`
- `regex_index(2)`
- `regex_match(2)`
- `regex_replace(3)`
- `regex_search(2)`
- `regex_split(2)`
- `remainder(2)`
- `resume(1)`
- `round(1)`
- `run_event_loop(0–1)`
- `scalbn(2)`
- `send(2)`
- `seq_get(2)`
- `seq_get_opt(2)`
- `seq_slice(2–3)`
- `sign(1)`
- `signbit(1)`
- `sin(1)`
- `sinh(1)`
- `sleep_async(1)`
- `sqrt(1)`
- `str(1)`
- `str_arg(0)`
- `str_contains(2)`
- `str_count(2)`
- `str_find(2–3)`
- `str_index_of(2)`
- `str_replace(3)`
- `str_slice(3)`

### Global functions T–Z

- `tan(1)`
- `tanh(1)`
- `task_cancel(1)`
- `task_done(1)`
- `trunc(1)`
- `typeof(1)`
- `u16(1)`
- `u16_array(1–2)`
- `u32(1)`
- `u32_array(1–2)`
- `u64(1)`
- `u64_array(1–2)`
- `u8(1)`
- `u8_array(1–2)`
- `uint16_array(1–2)`
- `uint32_array(1–2)`
- `uint64_array(1–2)`
- `uint8_array(1–2)`
- `uint_array(1–2)`
- `with_timeout(2)`

### std/crypto

- `base64_decode(1)`
- `base64_encode(1)`
- `md5_hex(1)`
- `random_bytes(1)`
- `sha256_hex(1)`

### std/fs

- `append_file(2)` → `append` [write]
- `file_stat(1)` → `stat` [read]
- `list_dir(1)` → `list` [read]
- `make_dir(1)` → `mkdir` [write]
- `path_exists(1)` → `exists` [read]
- `read_file(1)` → `read` [read]
- `remove_dir(1)` → `rmdir` [write]
- `remove_file(1)` → `remove` [write]
- `rename_file(2)` → `rename` [write]
- `write_file(2)` → `write` [write]

### std/http

- `http_get(1–2)` → `get` [net]
- `http_post(2–3)` → `post` [net]

### std/json

- `json_parse(1)` → `parse`
- `json_stringify(1)` → `stringify`
- `json_stringify_exact(1)` → `stringify_exact`

### std/kmp

- `kmp_build(1)` → `build_prefix_bytes`
- `kmp_bytes(1)` → `bytes_of`
- `kmp_count(2)` → `count`
- `kmp_count_bytes(3)` → `count_bytes`
- `kmp_prefix(1)`
- `kmp_search(2)` → `search`
- `kmp_search_bytes(3)` → `search_bytes`
- `kmp_search_bytes_from(4)` → `search_bytes_from`
- `kmp_search_from(3)` → `search_from`

### std/map

- `map(0–65534)` → `create`
- `map_delete(2)` → `delete`
- `map_get(2)` → `get`
- `map_has(2)` → `has`
- `map_keys(1)` → `keys`
- `map_set(3)` → `set`
- `map_values(1)` → `values`

### std/net

- `net_ready(1)` → `ready` [net]
- `net_wait(1)` → `wait` [net]
- `net_watch(2)` → `watch` [net]
- `sock_accept(1)` → `accept` [net]
- `sock_close(1)` → `close` [net]
- `sock_error(1)` → `error` [net]
- `sock_port(1)` → `port` [net]
- `sock_read(1–2)` → `read` [net]
- `sock_write(2)` → `write` [net]
- `tcp_connect(1)` → `connect` [net]
- `tcp_listen(1)` → `listen` [net]

### std/os

- `chdir(1)` [read]
- `cwd(0)`
- `env_all(0)` → `env` [env]
- `env_get(1)` → `getenv` [env]
- `env_set(2)` → `setenv` [env]
- `fd_close(1)` [process]
- `fd_read(1–2)` [process]
- `fd_write(2)` [process]
- `getcwd(0)`
- `getpid(0)`
- `pid(0)`
- `platform(0)`
- `proc_kill_handle(1–2)` → `kill` [process]
- `proc_run(1–3)` → `run` [process]
- `proc_spawn(1–3)` → `spawn` [process]
- `proc_start(1–3)` → `start` [process]
- `proc_wait(1–2)` → `wait_pid` [process]
- `proc_wait_handle(1–2)` → `wait` [process]

### std/path

- `path_basename(1)` → `basename`
- `path_dirname(1)` → `dirname`
- `path_extname(1)` → `extname`
- `path_is_abs(1)` → `is_absolute`
- `path_join(1–256)` → `join`
- `path_normalize(1)` → `normalize`

### std/time

- `monotonic_ms(0)`
- `now_ms(0)`
- `now_us(0)`
- `sleep_ms(1)`

### std/url

- `url_decode(1)` → `decode`
- `url_encode(1)` → `encode`
