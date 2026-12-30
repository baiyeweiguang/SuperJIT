# SuperJIT Language Reference

**English** | [中文](LANGUAGE_CN.md) · [Home](../README.md) · [Agent specification](AGENT_SPEC.md)

A script can compute a result, emit text, or do both. In file mode `print` writes to stdout. In a request the top-level `return` becomes `result` and prints go to `stdout`. Keep changing values in `input`.

```sh
./sj --request '{"source":"return input.order.id","input":{"order":{"id":9007199254740993}}}'
./sj --check examples/orders.sj
./sj --input '{"rows":[{"status":"open","id":7,"cents":900}],"minCents":500}' examples/orders.sj
```

## Values and bindings

```ts
fn eligible(rows: array, minimum = 500): array {
    const ids = []
    for (const row of rows) {
        if (row.status == "open" && row.cents >= minimum) ids.push(row.id)
    }
    return ids
}
print(eligible([{id: 9007199254740993, status: "open", cents: 700}]))
```

- Declare a mutable binding with `let`. A `const` binding can still refer to a mutable array or object. Inner scopes can shadow outer ones. Arrays and objects retain identity across calls.
- `nil` and `null` represent the same value. The other literals include `true`, `false`, quoted strings, decimal, hexadecimal and binary numbers, arrays and objects. String lengths and offsets count bytes. Use `str` for explicit conversion before concatenation.
- Strings accept single and double quotes, backslash escapes, `\xNN` and `\uNNNN` including surrogate pairs. Comments use `//` and `/* ... */`. A newline may end a complete statement. Keep the expression on the same line as `return`. A leading operator or subscript may continue the preceding line.
- Dot access and subscripts can be combined. A missing required property can raise an error. Use `map_has` for presence or `map_get` for a nullable lookup. Integer keys and their string forms share an entry. Use `map_keys` and `map_values` on the same unmodified map to retain matching positions.
- Logical AND, logical OR and the conditional expression short-circuit. `===` uses the same comparison as `==`. Compound assignments evaluate the receiver and subscript once.

## Destructuring, spread and functions

```ts
function summarize({id, items: [first, ...tail]}, scale = 2, ...extra) {
    const key = "scaled"
    return {id, [key]: first * scale, items: [...tail, ...extra]}
}
const row = {id: 7, items: [4, 9]}
print(summarize({...row, id: 8}, 3, ...[10, 11]))
```

Patterns consume the initializer once. Missing and null pattern elements can take defaults. An ordinary parameter default is used only if the argument is omitted. Place rest parameters last. Spread is shallow and a later object key wins. The linker checks the arity of direct calls. Calls with spread or a computed callee require a runtime check.

```ts
fn counter(start) {
    return fn(step = 1) {
        start += step
        return start
    }
}
let next = counter(4)
print(next(), next(3))
```

The two results are `5` and `8`. A closure takes a snapshot of each captured slot at creation. Updating a slot changes that closure. Two closures can share a captured mutable object. Named, imported and built-in functions can be passed as values. Both `fn` and `function` introduce named functions.

## Control flow and recovery

Use `if`, `else`, `while`, three-part `for`, `for (let item of items)` or `foreach (item in items)`. Indexed iteration checks the current length on every turn. `break` and `continue` affect the innermost loop. See [Concurrency](CONCURRENCY.md) for async functions, generators, pthreads and parallel loops.

```ts
let total = 0
for (let i = 0; i < 3; i += 1) {
    try {
        if (i == 1) throw "skip"
        total += i
    } catch (reason) {
        print(reason)
    }
}
print(total)
```

An explicit `throw` preserves the thrown value. Recoverable runtime errors carry a code, message and available source position. The host receives compile errors and fatal failures. A catch block cannot grant capabilities or extend a deadline.

## Types, structs and classes

```ts
type Count = int
struct Item {
    id: i64
    count: Count = 1
}
class Cart {
    total: Count = 0
    init(n: Count = 0) { this.total = n }
    add(row: Item) {
        this.total += row.count
        return this.total
    }
}
let rows: Item[] = [Item(9007199254740993), Item(2,4)]
let cart = new Cart()
for (const row of rows) print(cart.add(row))
```

A struct without an explicit constructor accepts fields in declaration order. Methods use `this`. Constructors can be named `init`, `constructor` or after the class. `Cart()` and `new Cart()` are equivalent. Declare aliases before use. Use `?Item` or `optional<Item>` for a nullable item. Inheritance and generic classes are outside this release.

Annotations include `bool`, `string`, `array`, `object`, `number`, `nil` and the numeric types below. `T[]`, `[T]` and `Array<T>` check elements at annotation boundaries. A mutation through another alias may only be detected at the next boundary. `any` and `unknown` skip these checks. Return plain JSON data across a request boundary.

## Numbers, arrays and memory

Plain integers use checked signed arithmetic. Integer division truncates toward zero. `i8`, `u8`, `i16`, `u16`, `i32`, `u32`, `i64`, `u64`, `f32` and `f64` work as suffixes, conversions and annotations. Choose an explicit narrow width such as `let n: u8 = 3u8`. A decimal point or exponent implies double precision unless overridden. Mixing signed arithmetic with `u64` requires a conversion. Unsafe implicit conversion to floating point can raise `E_PRECISION`.

```ts
let inputRow = json_parse('{"id":9007199254740993,"price":4.00}')
print(json_stringify(inputRow))
print(json_stringify_exact(inputRow))
```

Ordinary serialization normalizes the price to `4`. Exact serialization preserves unmodified numeric tokens, including decimal exponents and integers beyond machine range. It reconstructs spacing and string escapes. Arithmetic still uses machine types. Use a lossless parser on the receiving side.

`array(n, fill)` creates generic slots. Typed arrays such as `byte_array(n)`, `i32_array(n)` and `f64_array(n)` pack fixed-width elements into a contiguous allocation. `append` returns a new array. Payload width, header capacity and the request's remaining heap constrain allocations.

```ts
const region = raw_alloc<i32>(8)
const ptr = raw_ptr_of(region) + 2
const view = raw_slice_of(ptr, 3)
view[1] = 41
const saved = region[3] + 1
raw_free_memory(region)
print(saved)
```

Pointer arithmetic counts elements. Dereferences check lifetime, type, alignment and range. `raw_address` produces a token valid within the owning runtime. Rebuild a view with `raw_ptr_from_address<T>` or `raw_slice_from_address<T>`. Only the owning heap can release a region. This invalidates all views. Each allocation charges rounded payload bytes plus 128 bytes of bookkeeping. The region lasts until explicit release or teardown.

## Modules and standard library

```ts
import { selectOrders } from "./tools.sj"
import "std/json" as J
print(J.stringify(selectOrders([{status:"open", cents:600, id:7}], 500)))
```

Run this entry alongside [tools.sj](../examples/tools.sj) or use `./sj --root examples -`. Export functions, classes, structs or bindings with `export`. `import "./lib.sj"` brings its public names into scope. `const lib = import("./lib.sj")` at top level binds a namespace. All paths must be literal strings. See [Module cache](MODULE_CACHE.md) for search order.

Standard imports bind directly to runtime functions. The [source modules](../stdlib/std) expose the same operations through forwarding functions. Use a relative file path to load a copy you want to customize. Permission checks apply to either form. [The tool catalog](AGENT_SPEC.md#tool-catalog) lists arities and capabilities.

| Module | Operations |
|---|---|
| [crypto](../stdlib/std/crypto.sj) | System digests over strings and byte buffers, Base64 and random bytes |
| [fs](../stdlib/std/fs.sj) | Rooted reads, writes, directory operations and metadata |
| [http](../stdlib/std/http.sj) | GET and POST through system curl with deadlines |
| [json](../stdlib/std/json.sj) | Parsing, compact output and exact numeric spelling |
| [kmp](../stdlib/std/kmp.sj) | String search, counts and reusable prefix arrays |
| [map](../stdlib/std/map.sj) | Construction, lookup, updates, keys and values |
| [net](../stdlib/std/net.sj) | Loopback sockets and readiness events |
| [os](../stdlib/std/os.sj) | Task environment, process creation, pipes and waits |
| [path](../stdlib/std/path.sj) | Lexical joins, normalization and path components |
| [time](../stdlib/std/time.sj) | Wall time, monotonic time and sleeping |
| [url](../stdlib/std/url.sj) | Percent encoding and decoding |

Regular expressions use POSIX extended syntax. `regex_replace(/([a-z]+)([0-9]+)/g,"a1 b22","$2:$1")` uses capture groups. `asm("add x0, x0, x1", 3, 4)` evaluates a restricted register operation. It supports up to four inputs and excludes memory access, arbitrary branches and system calls.

## C functions

```sh
cc -shared -fPIC examples/ffi_compute.c -o build/compute.so
./sj --root . --allow ffi examples/ffi_compute.sj
```

The Linux example prints `33.75` with full libffi support. Check the [declaration](../examples/ffi_compute.sj) against the [C source](../examples/ffi_compute.c). An omitted library or `"c"` searches process symbols. `"m"` selects the system math library. Other libraries must be files under the task root. Loading is lazy. A successful preflight cannot verify the true native prototype.

External structs are passed by pointer with native alignment. Nested fields are copied in and written back. A single `ptr` buffer may be borrowed per call. The next argument must give its byte count. Native code must respect the bounds and borrow lifetime. Variadic calls, callbacks, unrestricted pointer returns and by-value structs are unsupported. Use a trusted library and source. For untrusted scripts, prefer a narrow [registered C callback](../examples/embed.c) with OS isolation.
