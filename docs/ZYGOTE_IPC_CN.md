# Zygote 与本机任务协议

[English](ZYGOTE_IPC.md) | **中文** · [首页](../README_CN.md) · [Agent 规范](AGENT_SPEC.md)

在仓库根目录启动一个仅供当前用户访问的服务。套接字应放在当前用户拥有的私有目录中。

~~~sh
dir=$(mktemp -d)
printf '%s\n' 'export function plus(x) { return x + 1; }' > "$dir/app.sj"
./sj --zygote "$dir/sj.sock" app.sj --root "$dir" &
owner=$!
while [ ! -S "$dir/sj.sock" ] && kill -0 "$owner" 2>/dev/null; do sleep 0.05; done
./sj --ipc "$dir/sj.sock" '{"op":"call","id":"one","function":"plus","args":[41]}'
./sj --ipc "$dir/sj.sock" '{"op":"run","id":"two","source":"return input.id;","input":{"id":9007199254740993}}'
./sj --ipc "$dir/sj.sock" '{"op":"stats"}'
kill "$owner"
wait "$owner"
~~~

每条命令输出一份 JSON。第一条的 result 为整数 42，第二条为整数 9007199254740993。传入较大的请求时可用 `--ipc SOCKET -` 从标准输入读取。命令行退出码 0 表示 ok 为真，1 表示服务返回错误，2 表示命令或通信失败。

## 轻量客户端

[superjit-ipc-cli](../src/ipc_cli.cpp) 可以单独部署，无需链接引擎。启动上例服务后，在停止服务前可用以下命令替代 `./sj --ipc`。

~~~sh
./superjit-ipc-cli "$dir/sj.sock" '{"op":"call","function":"plus","args":[41]}'
printf '%s' '{"op":"stats"}' | ./superjit-ipc-cli "$dir/sj.sock" -
~~~

请求按原字节转发，由服务校验 JSON。客户端按服务生成的首字段 `ok` 判断退出码，原样输出响应正文并追加换行。退出码和帧大小限制与内置客户端一致。标准输入读到 EOF，末尾换行也计入长度。

客户端一次调用的总时限默认 75 秒，包括读入请求、连接、收发和写入标准输出。环境变量 `SJ_IPC_TIMEOUT_MS` 可设为 1 至 600000 毫秒。客户端超时退出码为 2，服务端的 `timeout_ms` 独立生效。客户端超时无法确认任务是否执行完毕，应通过另一请求按 ID 查询。

## 消息和结果

使用 Unix 域流套接字。请求与响应都以 4 字节无符号大端长度开头，后面紧跟 1 至 1,048,576 个字节的 UTF-8 JSON 对象，长度不含前缀。每个连接一问一答。发送完整请求后继续保留连接，不执行写半关闭。请求顶层最多 32 个互异的键。

| op | 参数与行为 |
|---|---|
| describe | 返回内置工具、权限、参数数量和预载函数清单，不执行模块顶层代码 |
| run | source 为新源码，input 为可选输入值，args 为可选数组 |
| call | function 为预载模块的函数名，args 为位置参数数组 |
| check | 编译、链接 source，跳过执行 |
| status | 按 id 查询任务状态和 effects 操作记录 |
| cancel | 按 id 取消，等到回收确认再答复。若等待超过 5 秒，返回 UNCONFIRMED，可再查状态 |
| stats | active、max_active、submitted、completed 及调度进程自身的模块统计 |

前四种请求可给出 id，允许 1 至 64 个英文字母、数字、点、下划线或连字符。省略时自动分配。需要查询或取消时应自行指定唯一 ID，并在另一个连接发起控制请求。重复 ID 返回 DUPLICATE。重启或淘汰后 ID 可以再次使用，因此这个机制无法提供持久化去重。

正常执行返回 ok、result 或 error、stdout、effects、stats、id、state 和 confirmed。频繁调用时可在 call、run、check 或 describe 请求中指定 `"stats":false`，跳过生成缓存和 VM 统计。例如 `{"op":"call","function":"plus","args":[41],"stats":false}` 仍会返回结果、操作记录及回收确认。stats 控制请求不受影响。编译错误也通过 error.code 等字段报告。控制请求与传输层错误只返回必要字段。JSON 结果保留数字文本、布尔、字符串、对象、数组和 null 的区别。缺失键不补 null。读取方须使用无损整数解析器。JavaScript 的普通 JSON.parse 会把超出安全整数范围的 ID 舍入。需要传给这类对端时，应先与对端约定用字符串表示 ID。

## 任务生命周期

- 单线程调度进程预载 app 及其依赖的代码，预载期间不执行模块顶层语句。每次执行请求派生独立进程，在子进程里解析源码、实例化模块和执行。写时复制保留预载代码。工作进程中的入口编译统计不会回写到父进程。预载文件更新后需重启。
- 同时最多运行 8 个任务，最多 32 个连接。每轮按空闲工作进程名额批量接收连接，工作进程满载时每轮仍可接收一个连接以处理控制消息。派发前检查客户端断连。立即启动的子进程复用已校验的请求，排队请求只暂存原始帧，派发后由子进程重新解码。连接数达到上限时暂停接收，空出位置后再从系统监听队列接收连接。这段等待不计入服务端任务超时，客户端可以设置端到端截止时间。满载时，未指定 ID、含帧头不超过 16 KiB 且超时大于 8 ms 的请求可以按到达顺序等待空位。队列最多 16 个请求，等待窗口为 8 ms。超过窗口、队列已满或不符合条件时返回 `BUSY`。等待期间断开连接会撤销排队。指定 ID 的任务保持立即受理或拒绝，便于查询与取消。
- 收取请求和写回结果各有 5 秒上限。任务超时从校验完成后开始，包含排队时间。使用单调时钟，`timeout_ms` 默认为 10000，可取 1 至 60000。
- 正常状态为 running，终态为 succeeded、failed、cancelled 或 timed_out。关闭执行连接也会取消仍在运行的任务。取消和硬超时会终止工作进程组及其登记的工具进程组。回收期间状态为 stopping。confirmed 为真表示工作进程已被回收且登记的进程组已消失。若任务在取消前已完成，取消响应会带回实际终态。强制终止时原连接收到 CANCELLED 或 TIMEOUT。
- 用 SIGTERM 停止命令行启动进程。调度进程也会在检测到启动进程的持有管道关闭后清理工作组和套接字，包括启动进程被 SIGKILL 终止的情况。请勿直接强杀调度进程或整个服务进程组。异常遗留的套接字不会被自动覆盖。

## 取消和超时后如何核对外部操作

文件写入、进程、HTTP 和已登记的宿主工具在执行前先向调度进程报告意图，收到确认后再继续。调度进程将该项暂记为 unknown，收到成功通知才更新为 completed。每个未完成意图单独记录。连续成功的回环 `sock_write` 会合并，`count` 表示实际写入次数，省略时为 1。其余调用分别保留。服务保留任务 ID、终态和操作摘要，不保留源码、输入、完整结果或工具输出。

例如一个任务先写入文件，再启动耗时命令。若命令执行期间取消任务，原执行响应、cancel 的确认和之后的 status 查询都会带回相同的 effects。执行客户端断线后也能通过另一连接核对。

~~~json
{
  "ok": true, "id": "write", "state": "cancelled", "confirmed": true,
  "effects": [
    {"op": "write_file", "target": "ready", "state": "completed"},
    {"op": "proc_run", "target": "sleep", "state": "unknown"}
  ]
}
~~~

这里 ok 为真表示状态查询成功。confirmed 表示执行进程已回收。completed 表示运行时观察到调用完成，外部业务是否成功仍需核对退出码或远端响应。unknown 包含预告之后尚未执行、已执行但来不及报告、部分完成等情况。终止确认无法撤销已写入的文件或远端已收到的请求。发生断线、超时或未知结果时，应使用业务幂等键或先查询外部系统，再决定是否重试。

单任务操作记录上限为 64 KiB，目标摘要最多 256 个 UTF-8 字节，HTTP 地址不写入记录。已结束任务最多保留 128 条，序列化效果字段合计最多 512 KiB，超过任一上限就从最老任务开始淘汰。stats 的 retained 和 retained_effect_bytes 给出当前历史条数及字段字节数。记录只在调度进程内存中保存，服务重启、崩溃或淘汰之后查询会返回 NOT_FOUND。

## 权限、进程和内存

套接字权限为 0600。能连接它的进程可提交代码、查询和取消其他任务，并使用服务所有已授权能力。不同信任域请使用独立服务和 OS 账户。默认没有文件读写、命令执行或网络权限。模块加载仍可在 root 内读取源码。按需通过服务启动参数授予 `--allow read,write,process,net,env,shell,ffi`。IPC 请求不能提高授权级别。

`proc_run(program[, argv][, options])` 需要 process 权限。传入程序名和字符串参数数组。options 可为超时毫秒数或包含 stdin 文本、timeout_ms 和可选 cwd 的对象。工具超时默认为 30 秒，范围为 1 毫秒至 1 天，任务外层截止时间仍然生效。

~~~ts
const r = proc_run("grep", ["^error"], {stdin: "ok\nerror 7\n", timeout_ms: 500})
return {exit: r.code, message: r.stdout, diagnostics: r.stderr, timeout: r.timed_out}
~~~

stdin 与两路输出同时传输，stdout 和 stderr 的合计字节数受 output_bytes 限制。工具超时返回 code 137 和 timed_out 为真，对应的操作状态为 unknown。无法执行程序通常返回 127。直接传递 argv，默认不启动 shell。程序继承环境，初始目录为 root，仍有当前 OS 账户的权限。允许 process 就允许执行任意程序，工具可能自行改变进程组或访问 root 以外的文件。

`--allow process,shell` 还允许不传 argv 数组的调用以 shell 命令执行。显式传入数组时始终按字面参数处理。process 本身已允许直接运行 shell 程序。使用 `proc_start` 可以获得 pid 及 in、out、err 三个任务内管道编号。写完 stdin 后用 `fd_close` 通知子进程，再 `proc_wait_handle` 等待并回收。取消任务会清理已登记的多个进程组。脚本并发调用同一工具时，每次启动都有独立终态，操作和目标完全相同时日志无法区分调用身份。

`env` 可读宿主环境和修改当前任务的覆盖值，`chdir` 只改变任务内工作目录。HTTP 内部 curl 不使用脚本修改后的环境。授予 `ffi` 后，原生调用与宿主拥有相同权限，需信任声明和动态库，见 [C ABI 边界](LANGUAGE_CN.md#用脚本调用-c-函数)。

服务支持可选环境变量 SJ_WORKER_AS_MIB，用 RLIMIT_AS 限制工作进程及其工具的虚拟地址空间。这个限制包含共享库和映射，和 heap_bytes 的 VM 堆预算不同，也没有提供跨进程总 RSS 限制。默认关闭。运行不受信代码需要额外的账户、容器或系统沙箱以及进程、内存和网络配额。操作系统强制中止整个服务、工具主动脱离进程组或内核阻塞均可能打破清理保证。


## HTTP 客户端

启用 `--allow net` 后可调用 `http_get(url[,options])` 和 `http_post(url,text[,options])`。options 可为整数毫秒或 `{timeout_ms: 2000}`。默认 10 秒，范围 1 至 60,000 毫秒。外层任务超时和输出预算仍然生效。

~~~ts
const reply = http_get(input.url, {timeout_ms: 2000})
if (reply.status === 200) return json_parse(reply.body)
return {status: reply.status}
~~~

- 依赖可执行文件 /usr/bin/curl。没有这个程序时，网络请求返回 E_HTTP，其他功能可照常运行。调用无需授予通用 process 权限。固定命令参数，禁用 curl 配置文件与 URL 范围展开，POST 文本从标准输入传入。
- 只接受小写 http:// 或 https:// 前缀。拒绝带用户名密码的地址、额外命令参数和其他协议。HTTPS 使用系统 curl 的证书验证。保留宿主代理设置。服务端不会自动跟随重定向。
- 返回 status、headers、body。headers 为保留重复行的原始响应头文本，不含状态行。4xx、5xx 是正常响应。传输失败为 E_HTTP，工具超时为 E_HTTP_TIMEOUT。仅支持 UTF-8 文本响应，响应头、正文和工具错误输出合计受 output_bytes 限制。
- net 允许访问宿主能连接的 HTTP 服务，包含回环与内网地址。按域限制、凭证隔离或出站审计需另配受控网络环境。工具超时后请勿自动重放可能产生副作用的 POST。

本机验证覆盖回环地址上的临时端口。此接口每次请求都启动一个 curl 进程，未实现连接池或 HTTP 服务端。

## 示例客户端

执行 `python3 -B examples/agent_supervisor.py` 会在私有临时目录启动服务，检查并运行一段入口，再调用两次相同函数。每次均返回 `{"value":42,"calls":1}`。参见 [Python 客户端](../examples/zygote_client.py)和[任务管理程序](../examples/agent_supervisor.py)。
