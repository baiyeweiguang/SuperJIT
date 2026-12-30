# Module Cache and Artifacts

**English** | [中文](MODULE_CACHE_CN.md) · [Home](../README.md) · [Design](DESIGN.md)

## Module names and trust

The default root is the entry or preload directory for a file and the working directory for a plain batch. Use `--root` to set it explicitly. Put only trusted importable code there. Imports can load source even without the data-file `read` capability. Resolution opens path components within the root and rejects symlinks.

- A relative import starting with `./` or `../` resolves from its importer.
- A bare name such as `utils` searches `--module-path lib:vendor` in order and then the importer directory. Search roots are relative to the task root. Without a suffix, each candidate tries `.sj` then `.tj`. Only a missing candidate permits searching the next location.
- `std/` is reserved for built-ins. The [script equivalents](../stdlib/std) can also be loaded explicitly by relative filename.

## Choose the lifetime

| Mechanism | Shared work | Invalidation |
|---|---|---|
| Engine or batch | Linked imports, up to 512 units or 32 MiB of instructions excluding metadata | Recreate the engine or use `--no-module-cache` to clear ordinary imports before the next request |
| `--preload` | Application and dependencies, optional guarded native code | Restart after editing pinned code |
| `--cache-dir` | On-disk unlinked units | Verify path, frontend version, source bytes and integrity before linking |
| `--cache-socket` | A same-user compiler process with a bounded LRU | Recompile on changed source, fall back locally on service failure |
| `--artifact` | A trusted entry and its transitive dependency graph | Rebuild when sources or frontend version change |

Instance state is private to each invocation. `--prejit` and `--jit-warmup` are aliases. Preloading can compile up to 32 eligible loops without running the application. Look for `prepared_regions`, `prepared_bytes` and `jit_prepared_runs`. A fuel budget or disabled JIT bypasses prepared code.

## Files and daemon

Use a private directory owned by the current user with mode 0700 outside the source root. Never accept caches from untrusted senders. Disk entries use a private temporary file and atomic replacement. Each file is limited to 32 MiB. The host must bound the directory total. Transient entries from stdin and requests do not populate it.

```sh
d=$(mktemp -d)
./sj --cache-dir "$d" --check --json examples/orders.sj
./sj --cache-dir "$d" --check --json examples/orders.sj
```

For a set of independently started clients, the compiler service can avoid repeated parsing. Use either disk or socket caching on a given invocation.

```sh
d=$(mktemp -d)
./sj --cache-daemon "$d/cache.sock" --cache-max-bytes 33554432 &
pid=$!
while [ ! -S "$d/cache.sock" ] && kill -0 "$pid" 2>/dev/null; do sleep 0.05; done
./sj --cache-socket "$d/cache.sock" --check --json examples/orders.sj
./sj --cache-socket "$d/cache.sock" --check --json examples/orders.sj
./sj --cache-stats "$d/cache.sock"
kill "$pid"
wait "$pid"
```

Peers check user identity. The client reads source and sends it with the canonical path. The daemon only compiles the supplied bytes. It serves connections serially, retains up to 256 entries, and accounts for path, source and serialized buffer capacities within a default 32 MiB budget. Compiler temporaries and process overhead are extra. Transfer budget is 500 ms. Inspect `daemon_misses` and `daemon_fallbacks`. A small module can take longer to send than to compile. This service does not distribute machine code.

## Relocatable packages

```sh
d=$(mktemp -d)
./sj --compile-artifact "$d/orders.sjp" examples/orders.sj
./sj --artifact "$d/orders.sjp" --input '{"rows":[],"minCents":500}'
```

Compilation checks and links the entry without running its top level. Use a new destination path for each build. SJP1 stores relative names, search paths and unlinked code. Dependency resolution stays inside the package. Data files and dynamic libraries must be supplied separately. At execution, the root defaults to the working directory and capabilities must be granted again.

Use matching frontend versions and byte order. The package must be a private regular file owned by the caller with a single hard link and no group or other access. The maximum is 32 MiB. Integrity checks detect accidental damage. They cannot establish authorship. A package can contain sensitive literals and must be treated as executable code.
