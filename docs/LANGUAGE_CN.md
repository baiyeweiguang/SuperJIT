# SuperJIT 语言参考

[English](LANGUAGE.md) | **中文** · [首页](../README_CN.md) · [Agent 规范](AGENT_SPEC.md)

一个入口可以在顶层返回值。用 `--request` 时，宿主会分别收到返回值、标准输出和运行统计。直接运行文件时用 `print` 查看输出。

```sh
./sj --request '{"source":"return input.order.id","input":{"order":{"id":9007199254740993}}}'
```

## 从订单里提取 ID

```ts
function openOrders(rows: array): array {
    const ids = []
    for (const row of rows) {
        if (row.status === "open" && row.cents >= 500) ids.push(row.id)
    }
    return ids
}

const rows = [
    {id: 9007199254740993, status: "open", cents: 700},
    {id: 2, status: "closed", cents: 900}
]
print(openOrders(rows))
```

- `fn` 和 `function` 声明具名函数，参数按位置传递，可以有默认值和末尾剩余参数。普通形参仅在实参省略时使用默认值，显式传入 nil 会保留空值。函数可递归或互相引用。函数读写的顶层变量需先声明。
- 用 `let` 创建可赋值绑定，用 `const` 禁止重新赋值。数组和对象通过引用传递，`const` 不冻结内容。块内可遮蔽外层变量。同一作用域不允许重名。
- 单双引号字符串支持常用转义、`\xNN`、`\uNNNN` 和 UTF-16 代理对。可用 `//` 或 `/* ... */` 注释。语句按分号分隔。换行在完整语句后可以代替分号，但以运算符或下标开头的下一行可能继续上一条表达式。返回值和 `return` 要写在同一行。
- `true`、`false`、`null` 和 `nil` 是字面量，后两者等价。十进制整数默认为有符号 64 位，可使用 `i8/i16/i32/i64` 和 `u8/u16/u32/u64` 后缀、十六进制和二进制。带小数点或指数的数字默认使用双精度，浮点后缀可选 `f32` 或 `f64`。若声明的变量为 8、16 或 32 位整数且初始值已推导为 int，须显式给定宽度，如 `let x: i32 = 1i32` 或 `let x: i32 = i32(n)`。动态调用的参数仍在运行时检查范围。整数相除向零截断。字符串拼接先用 `str(x)` 显式转换其他类型。
- 可选注解包括 `int`、`i32`、`i64`、`u64`、`f64`、`number`、`bool`、`string`、`array`、`object`、`nil`。编译器拒绝能确定的类型冲突，运行时再检查参数、写入和返回值。`T[]`、`[T]` 与 `Array<T>` 在注解检查点逐层校验元素。引用通过其他别名修改后要到下一次检查点才能发现类型错误。`any` 和 `unknown` 跳过注解检查。没有完整的 TypeScript 类型系统。
- 可组合使用 `rows[i].id`、`obj["key"]`、复合赋值和前后置自增减。赋值目标的接收者与下标只计算一次。逻辑与、逻辑或及 `?:` 均短路。相等运算符 `==` 和 `===` 采用同一比较规则。

## 解构与展开

```ts
function summarize({id, items: [first, ...tail]}, scale = 2, ...extra) {
    const key = "scaled"
    return {id, [key]: first * scale, items: [...tail, ...extra]}
}

const row = {id: 7, items: [4, 9]}
const updated = {...row, id: 8}
print(summarize(updated, 3, ...[10, 11]))
```

解构从左到右读取一次初始化表达式的结果。数组按位置、对象按键取值，允许嵌套和重命名。不存在的值、显式 `nil` 和 `null` 都触发默认表达式。对象的 `...rest` 收集未选键，数组和形参的 `...rest` 收集剩余元素。剩余绑定必须写在最后。展开会创建浅拷贝，对象的同名键以后写入的值为准。直接调用的实参数量在链接时检查，带展开时在运行时检查。

## 控制流和错误处理

```ts
let ok = 0
const texts = ['{"x":1}', 'bad', '{"x":2}']
for (let i = 0; i < texts.length; i++) {
    try {
        const row = json_parse(texts[i])
        if (row.x < 1) continue
        ok += row.x
    } catch (err) {
        print(i, err.code)
    }
}
print(ok)
```

支持 `if`、`else`、`while`、三段式 `for`、`for (let x of xs)` 和 `foreach (x in xs)`。后两者按索引读取元素，每轮重新检查长度。使用 `break` 结束最内层循环，使用 `continue` 进入下一轮。

显式 `throw value` 将原值传给 `catch`。可恢复的运行时错误提供 `code`、`message`、`file`、`line` 和 `column`。编译错误进入宿主错误通道，不能在脚本中捕获。位置从 1 开始，列按 UTF-8 字节计。用 `./sj --check file.sj` 检查语法和链接，不执行脚本副作用。

## 模块

在 `lib.sj` 中定义函数。

```ts
export const factor = 2
export fn twice(x: int): int { return x * factor }
```

在同目录的入口中可以选择按名称或命名空间导入。

```ts
import { twice as doubleIt } from "./lib.sj"
import "./lib.sj" as K
const lib = import("./lib.sj")
print(doubleIt(3), K.twice(4), lib.factor)
```

路径必须是字符串字面量，导入目标需在任务根目录内。允许用 `module G { export fn f() { ... } }` 对工具函数分组，调用形式为 `K.G.f()`。模块中的顶层变量属于该次任务的模块实例。可以导出具名函数、类和结构体的构造器，以及用 `export let` 或 `export const` 声明的绑定。按名导入或通过命名空间读取绑定可见当前模块值。`import "./lib.sj"` 将公开名称直接引入作用域。`let lib = import("./lib.sj")` 只允许在顶层用于命名空间导入，路径在编译时确定。

## 一等函数和闭包

```ts
fn counter(start) {
    return fn(step=1) {
        start += step
        return start
    }
}
let next = counter(4)
let apply = fn(f, x) { return f(x) }
print(next(), apply(next,3), apply(sqrt,16))
```

这段程序打印 `5 8 4`。匿名函数创建时复制所捕获变量的当前值。写入捕获槽只影响当前闭包。同一闭包反复调用保留修改，多份闭包如果需要共享状态，可以捕获同一对象或数组。命名函数、内置函数和已导入函数也能作为值传入。捕获和动态调用都参与值堆回收。

## 结构体、类与类型别名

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

无显式构造方法的结构体按字段顺序接收位置参数。方法可带 `fn` 前缀，也可用简写。构造方法名可用 `init`、`constructor` 或类名。`new Cart()` 和 `Cart()` 等价。字段属于实例，方法通过 `this` 访问它们。声明的字段类型在赋值时检查。使用 `?Item` 或 `optional<Item>` 允许 nil。类型别名需先声明。没有继承或泛型类。类实例、闭包和任务句柄属于当前执行环境，交付给宿主时请返回普通 JSON 数据对象，如 `return {total:cart.total}`。

## 其他语法

- 正则字面量示例为 `regex_replace(/([a-z]+)([0-9]+)/g,"a1 b22","$2:$1")`。
- `async fn`、`coroutine fn`、`thread fn`、`pthread fn` 均可用在具名函数和匿名函数。用 `await task` 等待任务，使用 `yield value` 暂停协程。没有直接 yield 的 thread 函数由工作线程执行。`task<T>` 和 `coroutine<T>` 区分异步任务与协程，类型参数 T 需在函数返回处另行注解才能检查。
- `parallel for` 和 `parallel foreach` 仅对可识别的计数或遍历形式、原子加减或显式 raw_slice 的独立下标写入启用并行调度。含普通状态写入、控制流或其他调用的循环会保留顺序执行。
- 通过 [extern fn](LANGUAGE_CN.md#用脚本调用-c-函数) 调用受信任的本机函数需要单独授权。声明宽度固定的数值、类型化数组和 raw 缓冲区时可参考数值文档。

## 标准库

`import "std/json" as J` 由链接器直接绑定内置函数。对应的 [11 个脚本模块](../stdlib/std) 展示了参数、兼容别名和转发方式，可复制后修改。用相对路径 `import "./stdlib/std/json.sj" as J` 可以直接载入脚本版本。二者遵守同一权限检查。

默认单文件读取上限为 16 MiB。宿主可通过 `--read-bytes N` 调整，脚本请求无法自行提高。常规文件直接读入值堆。`map_values(m)` 的顺序与 `map_keys(m)` 对应。`md5_hex` 与 `sha256_hex` 可以读取字符串、字节数组和受管 u8 缓冲区。

用 `./sj --describe` 获取当前构建的内置名称、参数数量和授权状态。导入时用标准库成员名，也可直接使用内置名。

| 操作 | 接口举例 | 约束 |
|---|---|---|
| JSON | `json_parse`、`json_stringify`、`json_stringify_exact` | 普通序列化规范化小数及指数，可能舍入。需要保留原始数值文本时选择 exact |
| 字符串和查找 | `str_slice`、`str_count`、`str_replace`、`kmp_search`、`kmp_count` | 按字节偏移。KMP 计数允许重叠 |
| 正则 | `regex_match`、`regex_search`、`regex_find`、`regex_replace`、`regex_split` | POSIX ERE，支持字面量和 i、g 标志，替换可引用捕获组。不可传入含 NUL 的文本 |
| 摘要和编码 | `sha256_hex`、`md5_hex`、`random_bytes`、`base64_encode`、`url_decode` | Linux 摘要按需加载系统 libmd，缺少时使用 OpenSSL 3。可用 `CPPFLAGS=-DSJ_OPENSSL_ONLY` 指定后者，macOS 使用 CommonCrypto。MD5 只用于兼容旧数据 |
| 文件与目录 | `read_file`、`write_file`、`append_file`、`file_stat`、`list_dir`、`make_dir`、`rename_file`、`remove_file` | 需要 read 或 write。路径在脚本根目录内解析，目录逐层检查，拒绝跟随符号链接 |
| 环境和时间 | `env_get`、`env_set`、`env_all`、`getcwd`、`chdir`、`now_us`、`monotonic_ms` | env 可读取宿主环境中的秘密。修改只影响本任务和它显式派生的命令，切换目录需要 read |
| 子进程 | `proc_run`、`proc_spawn`、`proc_start`、`proc_wait_handle`、`fd_read`、`fd_write`、`fd_close` | 需要 process。句柄和管道编号限当前任务使用。见[权限和取消](ZYGOTE_IPC_CN.md) |
| 寄存器求值 | `asm("add x0, x0, x1", 3, 4)` | 解释执行部分 ARM64 整数指令。最多四个输入，不支持访存、任意控制转移或系统调用 |

### 保留输入中的数字

```ts
let item = json_parse('{"id":9007199254740993,"price":4.00}')
print(json_stringify(item))
print(json_stringify_exact(item))
```

第一行的金额为 `4`，第二行为 `4.00`，两行整数 ID 都保持精确。exact 保留未运算的 JSON 数值词法，空格和字符串转义仍按输出格式重建。任务的 `result`、输入和 IPC 保留数字文本。调用方也要使用无损解析器。

## 数值、连续数组和受检内存

### 选择表示

| 用途 | 推荐写法 | 边界 |
|---|---|---|
| 外部订单号、时间戳 | `i64` 或 `u64` | 两端都要使用无损 JSON 解析器。超出安全整数范围后，隐式混合浮点运算会报 `E_PRECISION` |
| 内存内的一列数字 | `i32_array(n)`、`u64_array(n)`、`f32_array(n)` 等 | 每个元素按声明宽度连续存储。固定长度，`append` 返回新数组 |
| 共享数值区和游标 | `raw_alloc<T>(n)`、`raw_ptr_of(s)` | 仅访问当前任务拥有或继承的区域，元素读写检查范围。不能直接序列化句柄 |
| 需要保留原始十进制表示的数据 | 在请求和响应中传递原始 JSON 值 | 未实现任意精度十进制算术。显式转换为浮点会舍入 |

### 标量与运算

支持 `i8`、`u8`、`i16`、`u16`、`i32`、`u32`、`i64`、`u64`、`f32`、`f64`。名称可作字面量后缀、转换函数或类型注解。注解检查值，显式转换指定结果类型。普通整数使用带溢出检查的有符号算术，浮点字面量默认双精度。u64 与有符号整数混合算术需要显式转换，比较可直接进行。整数除法向零截断，除零返回 `E_DIV_ZERO`。整数显式转换会截断浮点的小数部分，且检查上下界。

```ts
let id = 9007199254740993u64
let cents = i32_array([150, 350, 625])
let total = 0i64
for (const value of cents) total += i64(value)
return {id, total}
```

数学内置涵盖三角函数、指数与对数、舍入、数值判断、整数与位运算辅助函数。可用 `sj --describe` 查询名称和参数个数。浮点除零产生 IEEE 非有限值，`isfinite`、`isnan`、`isinf` 可在输出前识别这些值。JSON 编码拒绝非有限数字。`random` 适合普通抽样，不提供密码学安全保证。

每个 VM 值槽占四字节。短定宽整数直接携带类型和数值。每个堆另有 16 个不可变前缀槽，共 128 字节，用于共享相近定宽整数或单精度值的高位。若前缀已满且无法复用，则在值堆分配数字对象。类型与数值保持不变。堆快照保留同一前缀表。高位分布不同的输入可能产生不同分配数。

### 连续数组

`T_array(n[,fill])` 按容量一次分配并初始化，`T_array(xs)` 从另一组数值逐个转换。十种定宽类型均有对应构造函数。`int_array` 每格占四字节，`byte_array` 等价于 `u8_array`。可按索引读写或用 `for of` 遍历。数组复制后修改不会影响原数组。

```ts
const bytes = byte_array([65, 66])
const copy = append(bytes, 67)
copy[0] = 97
return [bytes, copy, seq_slice(copy, 1)]
```

### 区域和视图

```ts
const s = raw_alloc<i32>(8)
const ptr = raw_ptr_of(s) + 2
const view = raw_slice_of(ptr, 3)
view[1] = 41
const saved = s[3] + 1
raw_free_memory(s)
return saved
```

- `raw_alloc<T>(n)` 创建清零区域。负载按四字节向上取整，每个区域额外计入 128 字节管理预算，视图也占用值堆。区域保留至手动释放或任务结束。预算不包括宿主分配器的全部开销。
- 指针加减以元素为单位。允许暂时形成负偏移的游标，解引用必须落在原区域内。切片进一步限制可用元素数。每次操作都会检查区域是否有效。
- `raw_address` 返回当前运行环境内的 64 位令牌，高位是区域编号，低位是字节偏移。可通过 `raw_ptr_from_address<T>` 和 `raw_slice_from_address<T>` 在持有该区域的堆内恢复视图。恢复时检查区域身份、类型、对齐和长度。零令牌对应空指针。不能把令牌数值当作宿主地址或跨任务持久化。
- 工作线程快照复制普通值堆并共享已有区域。单次元素访问通过区域锁保护，组合读改写需要额外同步。只有分配区域的堆可以释放它。释放后所有别名和线程视图都会失效。重复释放和访问已释放的区域返回 `E_RAW`。
- 当前类型化数组和区域的结果兼容性由解释器测试覆盖。上游带有 JIT 标记的样例输出一致，无法据此推断已生成对应的优化机器码。

### 向受信任的 C 函数传入字节

启用 `ffi` 后，可向单个 `ptr` 参数传入 `byte_array`、`u8_array`、`raw_slice<u8>`、`raw_ptr<u8>` 或当前堆中有效的 `u8` 区域令牌。`ptr` 后面必须紧跟一个整数参数表示字节数。调用前会检查长度。切片按自身长度检查，指针和令牌按从偏移处到区域末尾的剩余容量检查。释放后的令牌、负偏移和其他元素类型都无法通过。

调用期间直接借用底层字节。定宽数组在此期间保持可达，共享原始区域则持锁直到调用结束。C 函数写入的数据在返回后可见。每个堆同时只允许一次借用。C 函数必须遵守长度约定，不能保留或释放这个指针，也不能等待另一个需要访问同一区域的线程。原生代码有宿主进程权限，调用前的参数检查无法限制原生代码的行为。

从 `"c"` 声明的 `malloc(u64): ptr` 与 `free(ptr)` 使用上述区域分配和释放机制。分配计入任务堆预算，返回值为区域令牌。`free` 接受分配起点或零令牌。与 `raw_free_memory` 共用同一生命周期，只能释放一次。

[同机实测](../results/README.md)中包含对象和两种连续列存储的对照。

## 用脚本调用 C 函数

在脚本中用 `extern fn` 声明 C ABI，以 `--allow ffi` 显式授权。引擎只在运行到调用时加载库和查找符号，`--check` 检查语法、类型名称和参数个数，不调用动态加载器。此接口与宿主通过 `sj_register` 注册受控工具的方式相互独立。

```sh
./sj --allow ffi - <<'SJ'
extern "c" fn strlen(s: cstr): u64
extern fn pow(base: f64, exponent: f64): f64 from "m"
print(strlen("hello"), pow(2,10))
SJ
```

在本机输出 `5 1024`。省略库名、空字符串或 `"c"` 会搜索当前进程的可见符号，`"m"` 使用系统数学库。其他库须为任务根目录内的文件路径，按 `--root` 解析。每个运行时按库路径和声明缓存已加载的句柄及符号，结束时释放。已完成的调用记录在 `effects`。未得到完成确认时状态为 `unknown`。

**只对受信任的源码和动态库开放。** 声明必须与真实 ABI 完全一致，运行时无法验证动态符号的真实原型。原生代码、动态库构造函数和析构函数都拥有宿主权限，错误声明、无效返回指针或本机代码错误可能导致进程崩溃、阻塞或越过脚本权限边界。宿主需要限制外部操作时优先用 [C 回调](../examples/embed.c)。不可信任务不应授予 ffi。

### 类型与平台

- 每次最多 8 个参数。支持有符号和无符号 8、16、32、64 位整数、`f32`、`f64`、`bool` 和 `cstr`。省略返回类型相当于 `void`。别名 `int`、`uint`、`char`、`float`、`double` 分别映射到 `i32`、`u32`、`i8`、`f32`、`f64`。
- `cstr` 输入是调用期间有效的、以零结尾的 UTF-8 副本，禁止内嵌零字节。返回的空指针映射到 nil，其他结果必须指向仍然可读的、以零结尾的 UTF-8 文本，最大 4 MiB。引擎复制结果，不负责释放被调方的指针。
- 构建时可见系统 `ffi.h` 或 `ffi/ffi.h` 且运行时可加载 libffi 时，支持上述类型的混合参数。Linux 使用 `libffi.so.8`，macOS 尝试系统 `libffi.dylib`。可用 `CPPFLAGS=-DSJ_NO_LIBFFI` 强制仅用内置调用路径。切换编译标志时应指定新的 OUT 目录。
- 没有 libffi 时，内置路径严格匹配 C 函数原型。支持无参函数，参数和返回值类型相同的一元、二元函数，以及常见转换。可用的其他组合包括 `(cstr) -> u64/i32/f64/void`、`(cstr,cstr) -> i32` 和 `(i32) -> i64/f64/void`。其他签名返回 `E_FFI`。不会尝试用整数通用函数指针调用不同签名。

### C 结构体和字节缓冲区

使用 `extern struct` 描述按本机自然对齐的 C 结构体。下例假设本地动态库声明了 `void move(Point *p, double dx)` 和 `void fill(uint8_t *p, int32_t n, uint8_t value)`。

```ts
extern struct Point {
    x: f64
    y: f64
}
extern fn move(p: Point, dx: f64) from "./geom.so"
extern fn fill(p: ptr, n: i32, value: u8) from "./geom.so"

let point = Point(1.5, 3.0)
move(point, 2.0)
let data = byte_array(4)
fill(data, 4i32, 7u8)
print(point.x, data[0])
```

- 结构体形参在 C 端接收指针。字段必须使用显式宽度的整数、`f32`、`f64`、`bool` 或已经声明的外部结构体。内嵌结构体占用连续空间。调用前按本机对齐方式复制字段，调用返回后将值写回相应实例。两次传入同一顶层实例时共享临时存储。内嵌字段按值复制，不保证其与另一个独立参数共享地址。深度最多 32 层，每个顶层结构体最多 16,384 个基本字段。
- 每次调用最多借用一个 `ptr` 缓冲区。紧随它的整型参数给出字节数。引擎在进入 C 之前检查范围。可以传入 `byte_array`、`u8_array`、有效的 `raw_slice<u8>`、`raw_ptr<u8>` 或受管字节区的令牌。字节修改直接反映到原缓冲区。原生代码必须遵守长度约定，禁止保留、释放指针或越界访问。引擎无法约束原生代码自己的内存操作。
- 精确匹配的 libc 声明 `extern "c" fn malloc(n:u64):ptr` 和 `extern "c" fn free(p:ptr)` 使用与 raw 缓冲区相同的受管分配和回收机制。脚本得到区域令牌，可用于 `raw_ptr_from_address<u8>`，没有暴露进程地址。调用 `free` 时须传入起始令牌。也可通过有效视图释放所在区域，两种方式只能选一种。
- 结构体和缓冲区的本机调用需要 libffi。内置路径支持上面的受管分配与释放。暂不支持结构体按值传递或返回、压缩布局、位域、通用原生指针返回、回调和变参。

### 构建选择

`make OUT=build/ffi FFI_CFLAGS="-I/path/to/libffi/include"` 可选择头文件位置。仅需内置分派时使用 `make OUT=build/portable CPPFLAGS=-DSJ_NO_LIBFFI`。切换配置时使用不同的构建目录，以免复用已编译的对象文件。Linux 的完整分派按需加载 libffi.so.8。
