# 并发、协程与线程

[English](CONCURRENCY.md) | **中文** · [首页](../README_CN.md) · [Agent 规范](AGENT_SPEC.md)

下述句柄仅对当前请求有效。每次调用 `--batch` 中的一行或一个服务请求，都会得到独立的调度状态。没有使用这些接口时无需为任务配置额外栈、管道或线程。

## 选择执行模式

| 写法 | 何时执行 | 数据和结果 |
|---|---|---|
| `coroutine fn`、带 `yield` 的 `thread fn` | 手工恢复 | 共用当前堆。用 `resume(t)` 或 `send(t, value)` 取得下一次产出 |
| `async fn`、`spawn f(a)` | 进入就绪队列，在等待或事件循环中执行 | 共用当前堆。用 `await t` 或 `join(t)` 取得最终结果 |
| `pthread fn`、不带 `yield` 的 `thread fn`、`pthread f(a)` | 调用时启动 POSIX 线程 | 独立堆和 VM。用 `await t`、`join(t)` 或 `pthread_join(t)` 接收结果 |
| `parallel for`、`parallel foreach` | 仅在编译器识别出安全的循环形式时并行 | 按连续区间分配给至多四个原生工作线程。循环外普通变量的可见副作用、提前退出和未识别的循环形式保留顺序语义 |

### 手动恢复

```ts
coroutine fn counter(n) {
    let delta = yield n
    return n + delta
}
let c = counter(7)
print(resume(c), send(c, 4), coroutine_done(c))
```

输出 `7 11 true`。直接 `await c` 会跳过中间产出并取最终结果。每个开始执行的协程有独立的受保护栈及 VM 值栈。值栈、参数、异常和结果都参加 GC 根扫描。执行完毕后保留最多两个可重用的栈映射。最初两个栈分别预留。并发增加时，调度器按组预留地址空间，每组最多 16 个栈。相邻栈共享不可访问的保护页，栈本身首次使用时才设为可写。多栈组的最后一个协程结束后释放整个映射。若地址空间不足，逐次缩小预留规模直到单栈。

Linux 和 macOS 的常规 x86-64 与 ARM64 构建在同一线程内切换栈，保存调用约定要求保留的寄存器和浮点控制状态。协程共享线程的信号掩码。调用外部函数修改掩码时，务必在返回前恢复。使用 ASan、arm64e 或启用 CET 的构建走系统的 `ucontext` 路径。嵌入程序如需逐协程保存信号掩码，可使用 `-DSJ_USE_UCONTEXT` 重新构建。

### 等待、错误和取消

```ts
async fn readAfter(delay, name) {
    await sleep_async(delay)
    return name
}
let a = readAfter(40, "a")
let b = readAfter(5, "b")
print(await_any([a,b]))
print(await_all([a,b]))
```

- 两个计时器可以同时等待。`await_any` 返回先完成的结果，其余任务仍有效。`await_all` 按输入顺序返回结果。`await` 对普通值直接返回。
- `await_timeout(t, ms)` 超时会请求取消目标和关联的子任务，并抛出字符串 `"await timeout"`。`task_done(t)` 查询完成状态，`task_cancel(t)` 请求取消协作任务。`async_pending()` 返回尚未完成的调度任务数。取消不会撤回已经发出的外部操作。
- `run_event_loop([ms])` 等待已调度任务，返回其中已完成的数量。传入超时时保留未完成任务。入口返回后还会自动排空异步任务，未被观察到的异常会令请求失败。手动协程不会自动推进。
- 调度器用 `poll` 同时等待网络描述符、子进程管道、线程完成通知和计时器。协作任务不会抢占正在执行的计算循环。长计算应使用独立工作线程或指令、时间预算。请求的硬超时和取消由[本机任务服务](ZYGOTE_IPC_CN.md)管理。

### 原生线程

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

输出 `3 13 1`。工作线程从当前 VM 的快照启动，普通对象、模块状态、闭包与参数在各自的堆中独立修改。返回时复制普通数据图，可保留对象间别名。返回工作线程的原始内存、函数、类实例或任务句柄会报错。工作线程不会继承宿主回调以及进程、文件、网络等权限。不能从工作线程再启动原生工作线程。

共享同步对象包括 `atomic`、`mutex` 和 `cond`。支持 `atomic_load/store/add/sub/exchange/cas/free` 这组函数、互斥量加锁与解锁，以及条件变量等待、通知与广播。共享的原始内存只能由所有者释放。并发读写复合数据时，调用者仍须自行同步。

当前限制包括每请求最多 16,384 个任务句柄、128 个同时活跃的协程栈、8 个尚未回收的线程以及每线程不超过 64 MiB 的独立值堆。每线程的堆和用户态栈另计，不受单个主 VM 值堆限额合并约束。已完成任务的结果保留到请求结束。并行执行每个循环时创建一组工作线程，未实现跨循环常驻线程池。

## 本机 TCP 与就绪事件

启用 `--allow net` 后可使用 `tcp_listen(port)` 和 `tcp_connect(port)`。二者只接收 IPv4 回环端口。用 `tcp_listen(0)` 让系统分配空闲端口，随后用 `sock_port(listener)` 查询。同步事件循环中的连接可能仍在建立，注册写就绪后用 `sock_error` 确认。异步任务可以挂起直至连接就绪。整数句柄只索引本请求的套接字表，不能用它访问宿主进程的任意文件描述符。

- `sock_accept(fd)` 接收连接，`sock_read(fd[,size])` 读取一段字节，空串表示对端关闭。`sock_write(fd, text)` 返回实际发送的字节数，可能少于请求长度。同步上下文遇到暂不可用时返回 `nil`，异步上下文挂起当前任务等待就绪。
- `sock_error(fd)` 返回套接字错误码。`sock_close(fd)` 关闭句柄并唤醒等待者。每个请求最多同时打开 1,024 个套接字。关闭后编号可以复用，请及时删除旧的句柄记录。
- `net_watch(fd, mask)` 注册读 1、写 2、读写 3 或注销 0。`net_wait(ms)` 返回本次就绪数量。`net_ready(i)` 返回 `(fd << 2) | mask`，越界返回 −1。调用方应立即读取上次就绪列表，后续等待会替换它。
