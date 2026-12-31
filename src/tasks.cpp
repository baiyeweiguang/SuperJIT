#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#ifndef SJ_USE_UCONTEXT
#define SJ_USE_UCONTEXT
#endif
#endif
#if __has_feature(address_sanitizer)
#define SJ_FIBER_ASAN
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(SJ_FIBER_ASAN)
#define SJ_FIBER_ASAN
#endif
#ifdef SJ_FIBER_ASAN
#include <sanitizer/common_interface_defs.h>
#endif
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include "net.hpp"
#include "runtime.hpp"
#include "tasks.hpp"

namespace sj {
namespace tasks {
using std::string;
using Time = Clock::time_point;
constexpr Time never = Time::max();
constexpr unsigned fiber_kind = 20000, worker_kind = 20001, atomic_kind = 20002,
                   mutex_kind = 20003, cond_kind = 20004;
constexpr int max_live = 128, max_workers = 8;
constexpr TaskSpec specs[] = {{"__await", 1, 1},
                              {"__yield", 1, 1},
                              {"__spawn", 2, 2},
                              {"resume", 1, 1},
                              {"send", 2, 2},
                              {"coroutine_done", 1, 1},
                              {"sleep_ms", 1, 1},
                              {"async_sleep", 1, 1},
                              {"sleep_async", 1, 1},
                              {"async_pending", 0, 0},
                              {"run_event_loop", 0, 1},
                              {"async_run", 0, 1},
                              {"await_any", 1, 1},
                              {"async_race", 1, 1},
                              {"await_race", 1, 1},
                              {"await_all", 1, 1},
                              {"async_all", 1, 1},
                              {"await_timeout", 2, 2},
                              {"with_timeout", 2, 2},
                              {"task_cancel", 1, 1},
                              {"async_cancel", 1, 1},
                              {"task_done", 1, 1},
                              {"async_done", 1, 1},
                              {"join", 1, 1},
                              {"pthread_join", 1, 1},
                              {"pthread_spawn", 1, 2},
                              {"pthread_create", 1, 2},
                              {"pthread_yield", 0, 0},
                              {"pthread_self", 0, 0},
                              {"pthread_sleep_ms", 1, 1},
                              {"__parallel", 4, 4},
                              {"__parallel_each", 2, 2},
                              {"atomic", 1, 1},
                              {"atomic_load", 1, 1},
                              {"atomic_add", 2, 2},
                              {"atomic_sub", 2, 2},
                              {"atomic_store", 2, 2},
                              {"atomic_exchange", 2, 2},
                              {"atomic_cas", 3, 3},
                              {"atomic_free", 1, 1},
                              {"mutex", 0, 0},
                              {"mutex_lock", 1, 1},
                              {"mutex_lock_async", 1, 1},
                              {"mutex_trylock", 1, 1},
                              {"mutex_unlock", 1, 1},
                              {"mutex_free", 1, 1},
                              {"pthread_mutex_init", 0, 0},
                              {"pthread_mutex_lock", 1, 1},
                              {"pthread_mutex_trylock", 1, 1},
                              {"pthread_mutex_unlock", 1, 1},
                              {"pthread_mutex_destroy", 1, 1},
                              {"cond", 0, 0},
                              {"cond_wait", 2, 2},
                              {"cond_wait_async", 2, 2},
                              {"cond_signal", 1, 1},
                              {"cond_broadcast", 1, 1},
                              {"cond_free", 1, 1},
                              {"pthread_cond_init", 0, 0},
                              {"pthread_cond_wait", 2, 2},
                              {"pthread_cond_signal", 1, 1},
                              {"pthread_cond_broadcast", 1, 1},
                              {"pthread_cond_destroy", 1, 1},
                              {"tcp_listen", 1, 1},
                              {"tcp_connect", 1, 1},
                              {"sock_accept", 1, 1},
                              {"sock_read", 1, 2},
                              {"sock_write", 2, 2},
                              {"sock_close", 1, 1},
                              {"sock_error", 1, 1},
                              {"sock_port", 1, 1},
                              {"net_watch", 2, 2},
                              {"net_wait", 1, 1},
                              {"net_ready", 1, 1}};
[[noreturn]] void fail(Text m) { throw ValueError("E_TASK", string(m)); }
struct Cancelled {};
struct Shared {
  struct Sync {
    unsigned kind;
    std::atomic<int64_t> number{0};
    bool held = false, dead = false;
    std::vector<bool*> waiters;
    explicit Sync(unsigned k) : kind(k) {}
  };
  std::mutex lock;
  std::condition_variable ready;
  std::atomic<bool> stopping{false};
  std::vector<std::unique_ptr<Sync>> handles;
  FD reader, writer;
  // One lazily allocated wake pipe shared by all workers. It is never
  // required on the plain synchronous or timer-only paths.
  void open_pipe() {
    if (reader.fd >= 0) return;
    int f[2];
    if (pipe(f)) fail("worker pipe");
    reader.fd = f[0];
    writer.fd = f[1];
    reader.setup();
    writer.setup();
  }
  void notify() {
    ready.notify_all();
    if (writer.fd >= 0)
      while (::write(writer.fd, "!", 1) < 0 && errno == EINTR) {
      }
  }
  void clear() {
    char buf[256];
    while (::read(reader.fd, buf, sizeof(buf)) > 0) {
    }
  }
};

// Reserve stacks together as concurrency grows. Neighbours share a guard
// page. Only stacks actually used are made writable, never the guards.
struct StackGroup {
  static constexpr size_t bytes =
#ifdef SJ_FIBER_ASAN
      4 * 1024 * 1024;
#else
      1024 * 1024;
#endif
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void* mapping = MAP_FAILED;
  unsigned capacity = 0, used = 0, writable = 0;
  size_t size() const { return page + capacity * (bytes + page); }
  void* data(unsigned i) const {
    return static_cast<char*>(mapping) + page + i * (bytes + page);
  }
  void reserve(unsigned count) {
    // A tight address-space limit may still allow the one requested stack.
    for (capacity = count; capacity; capacity /= 2) {
      mapping =
          mmap(nullptr, size(), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (mapping != MAP_FAILED) return;
    }
    fail("cannot reserve coroutine stack");
  }
  void release() {
    if (mapping != MAP_FAILED) munmap(mapping, size());
    mapping = MAP_FAILED;
    writable = capacity = 0;
  }
  ~StackGroup() { release(); }
};

struct Stack {
  StackGroup* group = nullptr;
  unsigned index = 0;
  bool cache = false;

  void acquire(std::vector<std::unique_ptr<StackGroup>>& groups,
               unsigned active) {
    size_t i = 0;
    for (; i < groups.size(); ++i) {
      auto& g = *groups[i];
      if (!g.capacity || g.used != (1u << g.capacity) - 1) break;
    }
    if (i == groups.size()) groups.push_back(std::make_unique<StackGroup>());
    auto& g = *groups[i];
    if (!g.capacity) g.reserve(std::clamp(active, 1u, 16u));
    index = std::countr_zero(~g.used);
    unsigned bit = 1u << index;
    if (!(g.writable & bit)) {
      if (mprotect(g.data(index), StackGroup::bytes, PROT_READ | PROT_WRITE)) {
        if (!g.used) g.release();
        fail("cannot commit coroutine stack");
      }
      g.writable |= bit;
    }
    g.used |= bit;
    group = &g;
    cache = i < 2 && g.capacity == 1;
  }
  void* data() const { return group->data(index); }
  ~Stack() {
    if (!group) return;
    group->used &= ~(1u << index);
    if (!group->used && !cache) group->release();
  }
};

enum class Phase { Ready, Yielded, Waiting, Worker, Finished };
struct Job;
// Cooperative tasks always return to the scheduler on the same OS thread.
// A normal function call already spills caller-saved registers. Store the
// remaining ABI state on the outgoing stack, not in a per-job ucontext.
// Sanitizers, protected return stacks and other ABIs use libc below.
#if !defined(SJ_FIBER_ASAN) && !defined(SJ_USE_UCONTEXT) &&            \
    !defined(__CET__) && !defined(__arm64e__) &&                       \
    !defined(__ARM_FEATURE_GCS) && !defined(__SANITIZE_THREAD__) &&    \
    defined(__LP64__) && (defined(__linux__) || defined(__APPLE__)) && \
    (defined(__x86_64__) || defined(__aarch64__))
#define SJ_NATIVE_FIBER
struct Switch {
  void* sp = nullptr;
  void (*start)() = nullptr;
};

extern "C" void sj_context_swap(void** save, void* next, void (*start)());
#ifdef __APPLE__
#define SJ_SWAP_LABEL ".text\n.p2align 2\n_sj_context_swap:\n"
#else
#define SJ_SWAP_LABEL ".text\n.p2align 2\nsj_context_swap:\n"
#endif

#if defined(__x86_64__)
// SysV AMD64. Save the FP control words and all six nonvolatile GPRs.
// The initial call inherits the thread's FP environment and has a normal
// return address for the unwinder. The trampoline never returns here.
asm(SJ_SWAP_LABEL R"(
  pushq %rbp
  pushq %rbx
  pushq %r12
  pushq %r13
  pushq %r14
  pushq %r15
  subq $8, %rsp
  stmxcsr (%rsp)
  fnstcw 4(%rsp)
  movq %rsp, (%rdi)
  movq %rsi, %rsp
  testq %rdx, %rdx
  jnz 1f
  ldmxcsr (%rsp)
  fldcw 4(%rsp)
  addq $8, %rsp
  popq %r15
  popq %r14
  popq %r13
  popq %r12
  popq %rbx
  popq %rbp
  ret
1:
  xorq %rbp, %rbp
  call *%rdx
  ud2
)");
#else
// AAPCS64. x18 belongs to the platform. Save only the low halves of
// v8..v15, as required at a call boundary. SP stays 16-byte aligned.
asm(SJ_SWAP_LABEL R"(
  bti c
  stp x29, x30, [sp, #-176]!
  stp x19, x20, [sp, #16]
  stp x21, x22, [sp, #32]
  stp x23, x24, [sp, #48]
  stp x25, x26, [sp, #64]
  stp x27, x28, [sp, #80]
  stp d8, d9, [sp, #96]
  stp d10, d11, [sp, #112]
  stp d12, d13, [sp, #128]
  stp d14, d15, [sp, #144]
  mrs x3, fpcr
  mrs x4, fpsr
  stp x3, x4, [sp, #160]
  mov x3, sp
  str x3, [x0]
  mov sp, x1
  cbnz x2, 1f
  ldp x3, x4, [sp, #160]
  msr fpcr, x3
  msr fpsr, x4
  ldp d14, d15, [sp, #144]
  ldp d12, d13, [sp, #128]
  ldp d10, d11, [sp, #112]
  ldp d8, d9, [sp, #96]
  ldp x27, x28, [sp, #80]
  ldp x25, x26, [sp, #64]
  ldp x23, x24, [sp, #48]
  ldp x21, x22, [sp, #32]
  ldp x19, x20, [sp, #16]
  ldp x29, x30, [sp], #176
  ret
1:
  mov x29, xzr
  blr x2
  brk #0
)");
#endif
#undef SJ_SWAP_LABEL

static int switch_to(Switch& from, Switch& to) {
  sj_context_swap(&from.sp, to.sp, std::exchange(to.start, nullptr));
  return 0;
}
#else
using Switch = ucontext_t;
static int switch_to(Switch& from, Switch& to) {
  return swapcontext(&from, &to);
}
#endif

struct Context {
#ifdef SJ_FIBER_ASAN
  void* fake_stack = nullptr;
#endif
  Switch uc{};
  Stack region;
  std::vector<Value> saved;
  unsigned depth = 0;
};
struct Worker {
  Config config;
  std::unique_ptr<Heap> heap;
  std::unique_ptr<Runtime> vm;
  pthread_t tid{};
  bool started = false;
  std::atomic<bool> done{false};
  Value result{};
  std::optional<Issue> failure;
  int64_t start = 0, step = 0;
  size_t count = 0;
  Value items{};
  void join() noexcept {
    if (started) {
      pthread_join(tid, nullptr);
      started = false;
    }
  }
  ~Worker() { join(); }
};
struct Job {
  TaskState* owner;
  Job* parent;
  Value handle{}, closure{}, result{}, sent{};
  Instance* instance = nullptr;
  uint32_t fid = 0;
  std::vector<Value> argv;
  std::unique_ptr<Context> ctx;
  std::unique_ptr<Worker> worker;
  Phase phase = Phase::Ready;
  Time deadline = never;
  std::vector<Job*> waits;
  pollfd* fds = nullptr;
  size_t nfds = 0;
  bool auto_run = false, canceled = false, observed = false,
       waiting_all = false, yield_on_resume = false, notified = false,
       waits_yield = false;
  std::optional<Issue> failure;
  Job(TaskState* s, Job* p) : owner(s), parent(p) {}
  bool done() const { return canceled || phase == Phase::Finished; }
};
}  // namespace tasks

using namespace tasks;
std::span<const TaskSpec> task_specs() { return specs; }
bool validate_task(Text name, int count) {
  for (auto& x : specs)
    if (x.name == name) return count < 0 || (count >= x.min && count <= x.max);
  return false;
}

struct TaskState {
  Runtime& vm;
  Heap& h;
  std::shared_ptr<Shared> shared;
  // Destroy contexts before their stack mappings.
  std::vector<std::unique_ptr<StackGroup>> groups;
  std::vector<std::unique_ptr<Job>> jobs;
  std::vector<Value> pins;
  Switch root{};
#ifdef SJ_FIBER_ASAN
  void* fake_stack = nullptr;
  const void* native_base = nullptr;
  size_t native_size = 0;
#endif
  Job* current = nullptr;
  size_t cursor = 0;
  bool worker = false, stopping = false;
  static thread_local Job* entry;

  explicit TaskState(Runtime& r, std::shared_ptr<Shared> common = {})
      : vm(r),
        h(r.h),
        shared(common ? common : std::make_shared<Shared>()),
        worker(bool(common)) {}
  ~TaskState() { stop(); }
  Time deadline(Value ms) {
    auto n = h.as_uint(ms);
    if (n > 86400000) fail("timeout exceeds one day");
    return Clock::now() + std::chrono::milliseconds(n);
  }
  [[noreturn]] void raise(Text msg) {
    Issue e("E_TASK", string(msg));
    e.thrown = true;
    e.value = h.string(msg);
    throw e;
  }
  void roots(std::vector<Value>& dst) const {
    dst.insert(dst.end(), pins.begin(), pins.end());
    for (auto& p : jobs) {
      const auto& j = *p;
      dst.insert(dst.end(), {j.handle, j.closure, j.result, j.sent});
      if (j.failure) dst.push_back(j.failure->value);
      dst.insert(dst.end(), j.argv.begin(), j.argv.end());
      if (j.ctx)
        dst.insert(dst.end(), j.ctx->saved.begin(), j.ctx->saved.end());
    }
  }
  Job* find(Value value) const {
    auto k = h.opaque_kind(value);
    if (k != fiber_kind && k != worker_kind) return nullptr;
    auto i = h.as_uint(h.payload(value));
    if (i >= jobs.size() || jobs[i]->handle != value)
      fail("foreign task handle");
    return jobs[i].get();
  }
  Job& get(Value v) const {
    auto j = find(v);
    if (!j) fail("expected a task");
    return *j;
  }
  Job& make(Value closure, Args argv, bool native) {
    if (jobs.size() >= 16384) fail("task handle limit");
    auto j = std::make_unique<Job>(this, current);
    // A failed worker creation must never enqueue this call as a fiber.
    if (native) j->phase = Phase::Finished;
    j->closure = closure;
    j->argv.assign(argv.begin(), argv.end());
    j->handle =
        h.opaque(native ? worker_kind : fiber_kind, h.integer(jobs.size()));
    jobs.push_back(std::move(j));
    return *jobs.back();
  }
  // Only a root scheduler ever resumes a context. Swapping VM stacks
  // leaves each suspended invocation's argument spans valid and traceable.
  static void trampoline() {
    Job& j = *entry;
    auto& state = *j.owner;
    auto& vm = state.vm;
#ifdef SJ_FIBER_ASAN
    __sanitizer_finish_switch_fiber(nullptr, &state.native_base,
                                    &state.native_size);
#endif
    try {
      if (j.instance) {
        vm.stack = std::move(j.argv);
        j.result = vm.invoke(*j.instance, j.fid, 0, j.closure);
      } else
        j.result = vm.call_value(j.closure, j.argv);
    } catch (const Cancelled&) {
      j.canceled = true;
    } catch (Issue& e) {
      j.failure.emplace(std::move(e));
    } catch (const ValueError& e) {
      j.failure.emplace(e.code, e.what());
    } catch (const std::exception& e) {
      j.failure.emplace("E_INTERNAL", e.what(), true);
    } catch (...) {
      j.failure.emplace("E_INTERNAL", "task failed", true);
    }
    j.phase = Phase::Finished;
#ifdef SJ_FIBER_ASAN
    __sanitizer_start_switch_fiber(nullptr, state.native_base,
                                   state.native_size);
#endif
#ifdef SJ_NATIVE_FIBER
    switch_to(j.ctx->uc, state.root);
    __builtin_unreachable();
#else
    // uc_link returns to the last scheduler dispatch.
#endif
  }
  void initialize(Job& j) {
    size_t active = 0;
    for (auto& x : jobs) active += bool(x->ctx);
    if (active >= max_live) fail("too many active fibers");
    auto ctx = std::make_unique<Context>();
    ctx->region.acquire(groups, unsigned(active));
#ifdef SJ_NATIVE_FIBER
    ctx->uc.sp = static_cast<char*>(ctx->region.data()) + StackGroup::bytes;
    ctx->uc.start = &trampoline;
#else
    if (getcontext(&ctx->uc) != 0) fail("cannot initialize fiber");
    auto& uc = ctx->uc;
    uc.uc_link = &root;
    uc.uc_stack.ss_flags = 0;
    uc.uc_stack.ss_sp = ctx->region.data();
    uc.uc_stack.ss_size = StackGroup::bytes;
    makecontext(&uc, &trampoline, 0);
#endif
    j.ctx = std::move(ctx);
  }
  void dispatch(Job& j) {
    if (!j.ctx) {
      if (j.canceled) {
        j.phase = Phase::Finished;
        return;
      }
      initialize(j);
    }
    entry = current = &j;
    auto& ctx = *j.ctx;
    vm.stack.swap(ctx.saved);
    std::swap(vm.depth, ctx.depth);
#ifdef SJ_FIBER_ASAN
    __sanitizer_start_switch_fiber(&fake_stack, ctx.region.data(),
                                   StackGroup::bytes);
#endif
    int rc = switch_to(root, ctx.uc);
#ifdef SJ_FIBER_ASAN
    __sanitizer_finish_switch_fiber(fake_stack, nullptr, nullptr);
#endif
    vm.stack.swap(ctx.saved);
    std::swap(vm.depth, ctx.depth);
    current = nullptr;
    entry = nullptr;
    if (rc < 0) fail("fiber switch failed");
    if (j.phase == Phase::Finished) {
      j.ctx.reset();
      j.argv.clear();
      j.closure = {};
      j.sent = {};
      if (j.failure && j.failure->fatal && !stopping) throw *j.failure;
    }
  }
  void pause(Phase phase, Time time = never) {
    Job& j = *current;
    j.phase = phase;
    j.deadline = time;
#ifdef SJ_FIBER_ASAN
    __sanitizer_start_switch_fiber(&j.ctx->fake_stack, native_base,
                                   native_size);
#endif
    int rc = switch_to(j.ctx->uc, root);
#ifdef SJ_FIBER_ASAN
    __sanitizer_finish_switch_fiber(j.ctx->fake_stack, nullptr, nullptr);
#endif
    if (rc < 0) fail("fiber switch failed");
    j.deadline = never;
    if (j.canceled || stopping) throw Cancelled{};
  }
  void cancel(Job& initial) {
    std::vector<Job*> work{&initial};
    while (!work.empty()) {
      Job* j = work.back();
      work.pop_back();
      if (j->done() || j->worker) continue;
      j->canceled = true;
      j->phase = Phase::Ready;
      work.insert(work.end(), j->waits.begin(), j->waits.end());
      for (auto& p : jobs)
        if (p->parent == j) work.push_back(p.get());
    }
  }
  void stop() noexcept {
    if (stopping) return;
    stopping = true;
    if (!worker) {
      std::lock_guard guard(shared->lock);
      shared->stopping = true;
      shared->notify();
    }
    // Unwind every suspended C++ frame so that tool guards, locked
    // resources and temporary vectors are released on cancellation.
    for (auto& p : jobs)
      if (p->ctx) {
        p->canceled = true;
        try {
          dispatch(*p);
        } catch (...) {
        }
      }
    for (auto& p : jobs)
      if (p->worker) p->worker->join();
  }
  static bool ready(const Job* j) {
    return j->done() ||
           (j->worker && j->worker->done.load(std::memory_order_acquire));
  }
  void pump(Time until, std::span<Job*> awaited = {}, bool all = false) {
    vm.tick();
    auto now = Clock::now();
    Time wake = std::min(vm.opt.deadline, until);
    bool runnable = false, need_notify = false;
    std::vector<pollfd> fds;
    struct Range {
      Job* j;
      size_t start;
    };
    std::vector<Range> readers;
    for (auto& ptr : jobs) {
      Job& j = *ptr;
      if (j.phase == Phase::Worker && !ready(&j)) need_notify = true;
      if (j.phase == Phase::Waiting) {
        bool fulfilled =
            !j.waits.empty() &&
            (j.waiting_all
                 ? std::all_of(j.waits.begin(), j.waits.end(), ready)
                 : std::any_of(j.waits.begin(), j.waits.end(), ready));
        if (j.waits_yield && j.waits.front()->phase == Phase::Yielded)
          fulfilled = true;
        if (now >= j.deadline || fulfilled)
          j.phase = Phase::Ready;
        else {
          wake = std::min(wake, j.deadline);
          need_notify |= j.notified;
          if (j.nfds) {
            readers.push_back({&j, fds.size()});
            fds.insert(fds.end(), j.fds, j.fds + j.nfds);
          }
        }
      }
      runnable |= j.phase == Phase::Ready;
    }
    // A thread may have completed between wait() and the scan above.
    // Recheck only after deciding whether to monitor the wake pipe.
    if (!awaited.empty() &&
        (all ? std::all_of(awaited.begin(), awaited.end(), ready)
             : std::any_of(awaited.begin(), awaited.end(), ready)))
      return;
    if (need_notify && shared->reader.fd >= 0)
      fds.push_back({shared->reader.fd, POLLIN, 0});
    if (!runnable && fds.empty() && wake == never) raise("async deadlock");
    if (!runnable || !fds.empty()) {
      int rc = ::poll(fds.data(), fds.size(), runnable ? 0 : millis(wake));
      if (rc < 0) {
        if (errno == EINTR) return;
        fail("event poll failed");
      }
      for (auto [j, start] : readers) {
        for (size_t i = 0; i < j->nfds; i++)
          if ((j->fds[i].revents = fds[start + i].revents))
            j->phase = Phase::Ready;
      }
      if (need_notify && shared->reader.fd >= 0 && fds.back().revents) {
        shared->clear();
        for (auto& p : jobs)
          if (p->phase == Phase::Waiting && p->notified)
            p->phase = Phase::Ready;
      }
    }
    if (Clock::now() >= until) return;
    for (size_t n = jobs.size(); n; --n) {
      if (cursor >= jobs.size()) cursor = 0;
      auto& j = *jobs[cursor++];
      if (j.phase == Phase::Ready) {
        dispatch(j);
        return;
      }
    }
  }
  void sleep(Time until) {
    if (current) {
      pause(Phase::Waiting, until);
      return;
    }
    if (worker) {
      std::unique_lock guard(shared->lock);
      shared->ready.wait_until(guard, std::min(until, vm.opt.deadline),
                               [&] { return shared->stopping.load(); });
      vm.tick();
      return;
    }
    while (Clock::now() < until) pump(until);
  }
  void wait(std::vector<Job*> targets, bool all, Time until = never) {
    for (auto* j : targets) {
      if (j == current) raise("async deadlock");
      if (j->phase == Phase::Yielded) j->phase = Phase::Ready;
      j->yield_on_resume = false;
    }
    auto completed = [&] {
      return all ? std::all_of(targets.begin(), targets.end(), ready)
                 : std::any_of(targets.begin(), targets.end(), ready);
    };
    while (!completed() && Clock::now() < until) {
      if (current) {
        current->waiting_all = all;
        current->waits = targets;
        pause(Phase::Waiting, until);
        current->waits.clear();
      } else
        pump(until, targets, all);
    }
  }
  Value result(Job& j) {
    j.observed = true;
    if (j.worker) harvest(j);
    if (j.canceled) raise("task cancelled");
    if (j.failure) throw *j.failure;
    return j.result;
  }
  Value run_until(Time until, bool final = false) {
    std::vector<Job*> active;
    for (auto& p : jobs)
      if (p->auto_run && !p->done() && p.get() != current) {
        // A nested event loop must not wait on one of its own waiters.
        bool ancestor = false;
        for (auto j = current; j; j = j->parent) ancestor |= p.get() == j;
        if (!ancestor) active.push_back(p.get());
      }
    if (!active.empty()) wait(active, true, until);
    int completed = 0;
    for (auto j : active) completed += ready(j);
    if (final) {
      for (;;) {
        auto pending = std::find_if(jobs.begin(), jobs.end(), [](auto& j) {
          return j->auto_run && !j->done();
        });
        if (pending == jobs.end()) break;
        pump(never);
      }
      for (auto& p : jobs)
        if (p->failure && !p->observed && p->auto_run) throw *p->failure;
    }
    return h.integer(completed);
  }
  void harvest(Job& j);
  void start_worker(Job& j, int64_t start = 0, int64_t step = 0,
                    size_t count = 0, Value items = {});
  static void* worker_main(void* data);
  Value parallel(Args args);
  Value sync(Text name, Args args);
  Value builtin(Text name, Args args);
};
thread_local Job* TaskState::entry = nullptr;

namespace tasks {
// Import only data, not another VM's pointers. Preserve aliasing and cycles
// in ordinary graphs using source word handles as the identity map.
struct Import {
  Heap& to;
  Heap& from;
  std::map<uint32_t, Value> seen;
  Value copy(Value v, unsigned depth = 0) {
    if (depth > 256) fail("worker result too deeply nested");
    switch (from.kind(v)) {
      case Kind::Null:
        return {};
      case Kind::Bool:
        return to.boolean(from.as_bool(v));
      case Kind::Int:
      case Kind::U64:
      case Kind::I64: {
        auto t = from.numtype(v);
        if (t == Num::Int) return to.integer(from.as_int(v));
        return to.fixed(
            t, is_unsigned(t) ? from.as_uint(v) : uint64_t(from.as_int(v)));
      }
      case Kind::F64:
        if (from.numtype(v) == Num::F32)
          return to.real32(float(from.as_double(v)));
        return to.real(from.as_double(v));
      case Kind::Number:
        return to.number(from.as_string(v));
      case Kind::String:
        return to.string(from.as_string(v));
      default:
        break;
    }
    if (auto it = seen.find(v.bits); it != seen.end()) return it->second;
    auto k = from.kind(v);
    if (k == Kind::Opaque) {
      auto tag = from.opaque_kind(v);
      if (tag == atomic_kind || tag == mutex_kind || tag == cond_kind)
        return to.opaque(tag, copy(from.payload(v), depth + 1));
      fail("opaque worker result is not transferable");
    }
    if (from.raw(v)) fail("worker-owned buffers cannot escape");
    size_t n = from.size(v);
    if (k == Kind::Array) {
      auto t = from.array_type(v);
      auto out = t == "array" ? to.filled_array(n, {}) : to.typed_array(t, n);
      seen[v.bits] = out;
      for (size_t i = 0; i < n; i++)
        to.put(out, i, copy(from.at(v, i), depth + 1));
      return out;
    }
    auto out = to.object();
    seen[v.bits] = out;
    for (size_t i = 0; i < n; i++)
      to.append_member(out, copy(from.key_at(v, i), depth + 1),
                       copy(from.value_at(v, i), depth + 1));
    return out;
  }
};
}  // namespace tasks

void TaskState::start_worker(Job& j, int64_t start, int64_t step, size_t count,
                             Value items) {
  if (worker) fail("nested native workers are disabled");
  size_t busy = 0;
  for (auto& other : jobs) busy += bool(other->worker);
  if (busy >= max_workers) fail("join outstanding native workers first");
  shared->open_pipe();
  auto w = std::make_unique<Worker>();
  w->config.root = vm.cfg.root;
  // A worker gets an isolated heap and no authority to invoke host
  // callbacks or use the owner's IPC channel. Only sync cells and checked
  // raw regions cross the snapshot boundary by reference.
  auto capacity = std::min<size_t>(h.capacity(), 64u << 20);
  w->heap = h.snapshot(capacity);
  w->vm = std::make_unique<Runtime>(w->config, *w->heap, capacity);
  auto& child = *w->vm;
  child.opt = vm.opt;
  child.input = vm.input;
  child.args = vm.args;
  child.str_arg = vm.str_arg;
  child.instances = vm.instances;
  child.task_state = std::make_shared<TaskState>(child, shared);
  auto& roots = child.task_state->pins;
  roots.insert(roots.end(), {j.closure, items});
  roots.insert(roots.end(), j.argv.begin(), j.argv.end());
  w->start = start;
  w->step = step;
  w->count = count;
  w->items = items;
  j.worker = std::move(w);
  j.phase = Phase::Worker;
  int rc = pthread_create(&j.worker->tid, nullptr, worker_main, &j);
  if (rc) {
    j.worker.reset();
    j.phase = Phase::Finished;
    fail("cannot start native worker");
  }
  j.worker->started = true;
}
void* TaskState::worker_main(void* data) {
  auto& j = *static_cast<Job*>(data);
  auto& w = *j.worker;
  auto& child = *w.vm;
  auto& h = child.h;
  try {
    if (w.count) {
      int64_t value = w.start;
      for (size_t i = 0; i < w.count; i++) {
        if (!(i % 64)) child.tick();
        auto arg =
            w.items.bits ? h.at(w.items, size_t(value)) : h.integer(value);
        child.call_value(j.closure, std::array{arg});
        if (i + 1 < w.count && __builtin_add_overflow(value, w.step, &value))
          fail("parallel index overflow");
      }
    } else if (j.instance) {
      child.stack = j.argv;
      w.result = child.invoke(child.instances.at(j.instance->unit), j.fid, 0,
                              j.closure);
    } else
      w.result = child.call_value(j.closure, j.argv);
    child.drain_tasks(w.result);
  } catch (const Cancelled&) {
    w.failure.emplace("E_CANCELLED", "worker stopped");
  } catch (Issue& e) {
    w.failure.emplace(std::move(e));
  } catch (const ValueError& e) {
    w.failure.emplace(e.code, e.what());
  } catch (const std::exception& e) {
    w.failure.emplace("E_THREAD", e.what());
  } catch (...) {
    w.failure.emplace("E_THREAD", "worker failed");
  }
  child.stop_tasks();
  w.done.store(true, std::memory_order_release);
  child.task_state->shared->notify();
  return nullptr;
}
void TaskState::harvest(Job& j) {
  auto& w = *j.worker;
  w.join();
  auto& child = *w.vm;
  vm.steps += child.steps + child.jit.instructions;
  if (vm.opt.fuel && vm.steps > vm.opt.fuel)
    throw Issue("E_FUEL", "instruction budget exhausted", true);
  vm.write(child.output);
  tasks::Import importer{h, *w.heap, {}};
  if (w.failure) {
    j.failure = std::move(w.failure);
    if (j.failure->thrown) j.failure->value = importer.copy(j.failure->value);
  } else
    j.result = importer.copy(w.result);
  j.phase = Phase::Finished;
  j.worker.reset();
}
Value TaskState::parallel(Args args) {
  Value items = args.size() == 2 ? args[1] : Value{};
  int64_t first = 0, last = 0, step = 1;
  if (args.size() == 2) {
    if (h.kind(items) != Kind::Array) fail("parallel iteration requires array");
    last = int64_t(h.size(items));
  } else {
    first = h.as_int(args[1]);
    last = h.as_int(args[2]);
    step = h.as_int(args[3]);
  }
  if (!step) fail("zero parallel loop step");
  if (step > 0 ? first >= last : first <= last) return {};
  uint64_t width = step > 0 ? uint64_t(last) - uint64_t(first)
                            : uint64_t(first) - uint64_t(last);
  uint64_t stride = step > 0 ? uint64_t(step) : 0 - uint64_t(step);
  uint64_t count = 1 + (width - 1) / stride;
  if (count > 100000000) fail("parallel iteration limit");
  // Bound snapshots by the pool width, never by the number of iterations.
  size_t n = std::min<uint64_t>(
      count, std::clamp<long>(sysconf(_SC_NPROCESSORS_ONLN), 1, 4));
  std::vector<Job*> pending;
  for (size_t i = 0; i < n; i++) {
    auto begin = count * i / n, end = count * (i + 1) / n;
    auto& j = make(args[0], {}, true);
    int64_t start =
        std::bit_cast<int64_t>(uint64_t(first) + begin * uint64_t(step));
    start_worker(j, start, step, end - begin, items);
    pending.push_back(&j);
  }
  wait(pending, true);
  for (auto j : pending) result(*j);
  return {};
}

Value TaskState::sync(Text n, Args a) {
  if (n.starts_with("pthread_")) n.remove_prefix(8);
  if (n == "mutex_init") n = "mutex";
  if (n == "cond_init") n = "cond";
  if (n == "mutex_destroy") n = "mutex_free";
  if (n == "cond_destroy") n = "cond_free";
  if (n == "self") {
    auto self = pthread_self();
    uint64_t id = 0;
    std::memcpy(&id, &self, std::min(sizeof(self), sizeof(id)));
    return h.uinteger(id);
  }
  if (n == "yield") {
    sched_yield();
    return h.integer(0);
  }
  unsigned kind = n.starts_with("atomic")  ? atomic_kind
                  : n.starts_with("mutex") ? mutex_kind
                                           : cond_kind;
  auto& s = *shared;
  std::unique_lock guard(s.lock);
  if (n == "atomic" || n == "mutex" || n == "cond") {
    if (s.handles.size() >= 16384) fail("synchronization handle limit");
    auto p = std::make_unique<Shared::Sync>(kind);
    if (kind == atomic_kind) p->number = h.as_int(a[0]);
    auto v = h.opaque(kind, h.integer(s.handles.size()));
    s.handles.push_back(std::move(p));
    return v;
  }
  auto lookup = [&](Value v, unsigned expected) -> Shared::Sync& {
    if (h.opaque_kind(v) != expected) fail("invalid synchronization handle");
    auto i = h.as_uint(h.payload(v));
    if (i >= s.handles.size() || s.handles[i]->dead)
      fail("closed synchronization handle");
    return *s.handles[i];
  };
  auto& object = lookup(a[0], kind);
  if (n.ends_with("_free")) {
    if (object.held || !object.waiters.empty())
      fail("synchronization object busy");
    object.dead = true;
    s.notify();
    return h.integer(0);
  }
  if (kind == atomic_kind) {
    auto& value = object.number;
    if (n == "atomic_load") return h.integer(value.load());
    auto x = h.as_int(a[1]);
    if (n == "atomic_store") {
      value.store(x);
      return h.integer(x);
    }
    if (n == "atomic_exchange") return h.integer(value.exchange(x));
    if (n == "atomic_cas")
      return h.boolean(value.compare_exchange_strong(x, h.as_int(a[2])));
    auto delta = n == "atomic_sub" ? uint64_t(0) - uint64_t(x) : uint64_t(x);
    auto old = value.fetch_add(std::bit_cast<int64_t>(delta));
    return h.integer(std::bit_cast<int64_t>(uint64_t(old) + delta));
  }
  auto block = [&] {
    vm.tick();
    if (current) {
      s.open_pipe();
      current->notified = true;
      guard.unlock();
      try {
        pause(Phase::Waiting);
      } catch (...) {
        guard.lock();
        throw;
      }
      guard.lock();
      current->notified = false;
    } else
      s.ready.wait_until(guard, vm.opt.deadline);
    vm.tick();
  };
  auto acquire = [&](Shared::Sync& mu) {
    while (mu.held) block();
    if (mu.dead) fail("closed mutex");
    mu.held = true;
  };
  if (kind == mutex_kind) {
    if (n == "mutex_unlock") {
      if (!object.held) fail("unlocked mutex");
      object.held = false;
      s.notify();
    } else {
      if (n == "mutex_trylock" && object.held) return h.integer(EBUSY);
      acquire(object);
    }
  } else if (n == "cond_wait" || n == "cond_wait_async") {
    auto& mu = lookup(a[1], mutex_kind);
    if (!mu.held) fail("condition requires locked mutex");
    bool notified = false;
    object.waiters.push_back(&notified);
    mu.held = false;
    s.notify();
    try {
      while (!notified) block();
    } catch (...) {
      std::erase(object.waiters, &notified);
      throw;
    }
    std::erase(object.waiters, &notified);
    acquire(mu);
  } else {
    for (auto ptr : object.waiters)
      if (!*ptr) {
        *ptr = true;
        if (n == "cond_signal") break;
      }
    s.notify();
  }
  return h.integer(0);
}

Value TaskState::builtin(Text n, Args a) {
  if (n == "sleep_async" || n == "async_sleep" || n == "sleep_ms" ||
      n == "pthread_sleep_ms") {
    sleep(deadline(a[0]));
    return {};
  }
  if (n == "run_event_loop" || n == "async_run")
    return run_until(a.empty() ? never : deadline(a[0]));
  if (n == "async_pending") {
    int count = 0;
    for (auto& j : jobs) count += j->auto_run && !j->done();
    return h.integer(count);
  }
  if (n == "__parallel" || n == "__parallel_each") return parallel(a);
  if (n == "__spawn" || n == "pthread_spawn" || n == "pthread_create") {
    bool native = n != "__spawn";
    std::vector<Value> argv;
    if (a.size() == 2) {
      if (h.kind(a[1]) != Kind::Array || h.size(a[1]) > 65535)
        fail("expected argument array");
      for (size_t i = 0; i < h.size(a[1]); i++) argv.push_back(h.at(a[1], i));
    }
    auto& j = make(a[0], argv, native);
    if (native)
      start_worker(j);
    else
      j.auto_run = true;
    return j.handle;
  }
  if (n == "__await" || n == "join" || n == "pthread_join" ||
      n == "await_timeout" || n == "with_timeout") {
    auto j = find(a[0]);
    if (!j) {
      if (n == "__await") return a[0];
      fail("expected task or thread");
    }
    auto until = a.size() == 2 ? deadline(a[1]) : never;
    wait({j}, true, until);
    if (!ready(j)) {
      cancel(*j);
      raise("await timeout");
    }
    return result(*j);
  }
  if (n.starts_with("pthread_") || n.starts_with("atomic") ||
      n.starts_with("mutex") || n.starts_with("cond"))
    return sync(n, a);
  if (n == "__yield") {
    if (worker && !current) fail("pthread function cannot use 'yield'");
    if (!current) fail("yield outside coroutine");
    current->result = a[0];
    pause(current->yield_on_resume ? Phase::Yielded : Phase::Ready);
    return std::exchange(current->sent, Value{});
  }
  if (n == "resume" || n == "send") {
    auto& j = get(a[0]);
    if (j.worker || j.auto_run || j.phase != Phase::Yielded)
      fail("coroutine cannot be resumed");
    j.sent = a.size() == 2 ? a[1] : Value{};
    j.yield_on_resume = true;
    j.phase = Phase::Ready;
    if (current) {
      current->waits = {&j};
      current->waits_yield = true;
      while (j.phase != Phase::Yielded && !j.done()) pause(Phase::Waiting);
      current->waits.clear();
      current->waits_yield = false;
    } else
      while (j.phase != Phase::Yielded && !j.done()) pump(never);
    return j.done() ? result(j) : j.result;
  }
  if (n == "task_done" || n == "async_done" || n == "coroutine_done")
    return h.boolean(ready(&get(a[0])));
  if (n == "async_cancel" || n == "task_cancel") {
    auto& j = get(a[0]);
    if (ready(&j) || j.worker) return h.boolean(false);
    cancel(j);
    return h.boolean(true);
  }
  if (n == "await_all" || n == "async_all" || n == "await_any" ||
      n == "async_race" || n == "await_race") {
    if (h.kind(a[0]) != Kind::Array) fail("expected array of tasks");
    bool all = n.ends_with("_all");
    std::vector<Job*> pending;
    for (size_t i = 0; i < h.size(a[0]); i++)
      pending.push_back(&get(h.at(a[0], i)));
    if (!all && pending.empty()) fail("cannot race an empty array");
    wait(pending, all);
    if (!all)
      return result(**std::find_if(pending.begin(), pending.end(), ready));
    auto out = h.array();
    for (auto j : pending) h.push(out, result(*j));
    return out;
  }
  fail("unknown task operation");
}

static TaskState& scheduler(Runtime& r) {
  if (!r.task_state) r.task_state = std::make_shared<TaskState>(r);
  return *r.task_state;
}
bool Runtime::task_entry() const {
  return task_state && depth == 0 &&
         (task_state->current || task_state->worker);
}
Value Runtime::start_task(Instance& inst, uint32_t fid, size_t base,
                          Value closure) {
  auto& sched = scheduler(*this);
  auto& fn = inst.unit->module.functions.at(fid);
  auto argv = Args(stack).subspan(base);
  if (argv.size() < fn.min_arity || (!fn.variadic && argv.size() > fn.arity))
    throw ValueError("E_ARITY", "wrong task argument count");
  bool native = fn.flavor == Flavor::Pthread;
  auto& j = sched.make(closure, argv, native);
  j.instance = &inst;
  j.fid = fid;
  if (native)
    sched.start_worker(j);
  else if (fn.flavor == Flavor::Async)
    j.auto_run = true;
  else
    j.phase = Phase::Yielded;
  return j.handle;
}
Value Runtime::task_builtin(Text name, Args a) {
  // A synchronous socket does not need a job queue or worker wakeup
  // descriptors. Fibers on this runtime use the same socket namespace.
  if (name.starts_with("tcp_") || name.starts_with("sock_") ||
      name.starts_with("net_")) {
    if (!network) network = std::make_shared<Network>();
    return network->call(*this, name, a, task_state && task_state->current);
  }
  return scheduler(*this).builtin(name, a);
}
bool Runtime::is_async_task(Value v) const {
  return task_state && h.opaque_kind(v) == fiber_kind &&
         task_state->get(v).auto_run;
}
Text Runtime::task_type(Value v) const {
  switch (h.opaque_kind(v)) {
    case fiber_kind:
      return "coroutine";
    case worker_kind:
      return "int";
    case atomic_kind:
      return "atomic";
    case mutex_kind:
      return "mutex";
    case cond_kind:
      return "cond";

    default:
      return {};
  }
}
void Runtime::task_roots(std::vector<Value>& roots) const {
  if (task_state) task_state->roots(roots);
}
void Runtime::drain_tasks(Value result) {
  if (task_state) {
    task_state->pins.push_back(result);
    task_state->run_until(never, true);
  }
}
void Runtime::stop_tasks() noexcept {
  if (task_state) task_state->stop();
}
void Runtime::task_tick() {
  if (task_state->stopping || task_state->shared->stopping ||
      (task_state->current && task_state->current->canceled))
    throw Cancelled{};
}
void Runtime::socket_closed(int fd) {
  if (!task_state) return;
  // The OS can reuse this descriptor before a pending poll resumes.
  for (auto& p : task_state->jobs)
    if (p->phase == Phase::Waiting)
      for (size_t k = 0; k < p->nfds; k++)
        if (p->fds[k].fd == fd) {
          p->fds[k].revents = POLLNVAL;
          p->phase = Phase::Ready;
        }
}
int Runtime::cooperative_poll(pollfd* fds, size_t count, int timeout_ms) {
  if (!task_state || !task_state->current || timeout_ms == 0)
    return ::poll(fds, count, timeout_ms);
  auto& state = *task_state;
  auto& j = *state.current;
  for (size_t i = 0; i < count; i++) fds[i].revents = 0;
  j.fds = fds;
  j.nfds = count;
  state.pause(Phase::Waiting,
              timeout_ms < 0
                  ? never
                  : Clock::now() + std::chrono::milliseconds(timeout_ms));
  j.fds = nullptr;
  j.nfds = 0;
  int rc = 0;
  for (size_t i = 0; i < count; i++) rc += fds[i].revents != 0;
  return rc;
}
}  // namespace sj
