---
name: Kotlin suspend model
overview: "Make an Ad task able to wait the way a Kotlin coroutine does: the task parks, the TaskScheduler worker does not. delay and join already do this. This plan adds the missing suspend points (sockets, DNS, TLS, files, mutex, channel), finishes evaluator continuations so those parks resume in any position, and leaves every existing blocking API unchanged."
todos:
  - id: eval-continuations
    content: "Wrap every evaluator position that can reach a park (if, while, for, assign, prefix, index, list, hash, member, kw args) and fix block resume so a third park in one block still continues"
    status: pending
  - id: scheduler-io
    content: "Add AdSuspendRequest::Kind::Io, a kqueue/epoll reactor, and a fixed-size IO pool. Both resume by enqueueing the task"
    status: pending
  - id: async-read-http
    content: "Add asyncReadHTTP. Same header string as readHTTP. Parks inside a task. readHTTP stays blocking and its function body stays untouched"
    status: pending
  - id: async-tcp
    content: "Add asyncConnect, asyncAccept, asyncRead, asyncSend, asyncSendAndReadBackHTTP on the reactor. Old methods stay blocking"
    status: pending
  - id: async-pool-jobs
    content: "Add asyncSendAndReadBackHTTPS, async DNS, and async file read/write as IO-pool jobs that park the task"
    status: pending
  - id: mutex-channel
    content: "Add a suspend Mutex and a suspend Channel. std::mutex and Environment's lock stay as they are"
    status: pending
  - id: tests
    content: "Park tests on ./main and ./main -vm. Blocking methods, __thread servers, and sleep stay blocking"
    status: pending
isProject: false
---

# Kotlin suspend model

## Goal

An Ad task should be able to wait without pinning a `TaskScheduler` worker, for every wait a Kotlin coroutine can suspend on. The task is the coroutine. There is no `suspend` keyword. Any function running inside `spawn` / `async def` may hit a parking method, and resumption continues that same call stack.

This is the same rule as Kotlin:

- `delay` parks. `Thread.sleep` blocks the physical thread. Ad already matches this: `delay` parks inside a task, `sleep` always calls `sleep_for`.
- `asyncReadHTTP` parks. `readHTTP` blocks the physical thread, including a pool worker.
- A parking method called from ordinary Ad code suspends the whole task. The caller does not write a callback.
- A blocking method inside a task still blocks. Kotlin does not intercept `Thread.sleep`, a blocking socket, or `synchronized`. This runtime will not intercept `sleep`, `readHTTP`, `read`, `accept`, `SSL_read`, or a C++ mutex.

[`docs/kotlin_threading_model_c7639cb6.plan.md`](kotlin_threading_model_c7639cb6.plan.md) is the work that already shipped: park on `delay` / `join` / `await`, VM frame snapshots, partial evaluator continuations. [`docs/kotlin_async_http_model.plan.md`](kotlin_async_http_model.plan.md) is the HTTP slice. This plan absorbs that slice and the rest of the suspend surface. Where the HTTP plan left a choice open, the decision is recorded here.

## Decisions

These are closed. Later phases implement them. They are not a menu.

1. **New methods park. Old methods block.** `readHTTP`, `read`, `send`, `accept`, `create_client`, `sendAndReadBackHTTP`, `sendAndReadBackHTTPS`, `sleep`, and file `read` / `write` keep today's blocking behavior on every thread, including inside a task. Each wait that should park is a new `async*` method. `MultiThreadedEchoServer`, `test300`, and `test301` keep calling `readHTTP` on `__thread`.
2. **Off a task, `async*` blocks.** Main, REPL, and `__thread` have no continuation to park. An `async*` call there runs the blocking equivalent on that thread and returns the same value, the way `delay` sleeps off-task. It does not error.
3. **Two waiters, not one.** A reactor (`kqueue` on Darwin, `epoll` on Linux) parks tasks on fd readiness. A fixed IO pool parks tasks while a thread runs a call that cannot be a readiness wait: `getaddrinfo`, OpenSSL, and whole-file read/write. The reactor does not replace the pool. The pool does not replace the reactor.
4. **No `suspend` modifier.** The VM snapshot already resumes through ordinary calls. A modifier would only reject parking calls outside a task, which decision 2 already defines by blocking instead.
5. **Ad code cannot invent a park reason.** Only C++ runtime methods throw `AdSuspendRequest`. That is `suspendCancellableCoroutine`: a library primitive, not a language feature. New parks are new runtime methods.
6. **No structured concurrency, `Flow`, `select`, actors, or `Dispatchers.Main`.** A `Mutex` and a `Channel` with `asyncLock` / `asyncSend` / `asyncReceive` are in scope. `select`, child-cancel scopes, and `coroutineScope` are not.
7. **`readHTTP`'s function body is not edited.** `asyncReadHTTP` is a separate function. It returns the same string: stop at `\r\n\r\n`, rewrite `\r\n` to `\n`, no `Content-Length` body. See D2 and D7 in the HTTP plan.

## What already parks

| Wait | Kind | Waker | Where |
|---|---|---|---|
| `delay(ms)` inside a task | `Delay` | timer thread + min-heap | [`builtins.cpp`](../builtins.cpp) `delay_builtin` |
| `join` / `await` inside a task | `Join` | `finishTask` / `failTask` wakes the waiter list | [`task_scheduler.cpp`](../task_scheduler.cpp) |
| `delay` / `join` / `await` on main or `__thread` | none | the caller blocks (`sleep_for`, `future.get`) | same functions |

`AdSuspendRequest::Kind` is only `Delay` and `Join`. The worker loop parks those two and then calls `armResumeSlice`.

**VM.** [`vm/vm.cpp`](../vm/vm.cpp) `vm_drive_task` runs the task VM. On `AdSuspendRequest` it copies `frames`, `frames_index`, and the operand stack into the task, returns `Suspended`, and the scheduler parks. Resume restores the snapshot and pushes the resume value. A `delay` inside any nested Ad call already continues the whole stack. This is the Kotlin continuation. No new opcode is required for later parks: a runtime method throws, and the same snapshot runs.

**Evaluator.** Continuations are C++ lambdas wrapped by hand. They exist for:

- `let` RHS ([`evaluator.cpp`](../evaluator.cpp) `ST_LET_STATEMENT`)
- `return` value (`done_after`)
- infix left and right
- block statements, two nested catches deep
- call arguments, two nested catches deep
- the task slice entry (`runWorkSlice`)

They do not exist for `if`, `while`, `for`, assign, prefix, index, list and hash elements, member access, `+=`, or keyword arguments. `ApplyFunction` does not catch around the callee body. A park inside a callee still works when every frame above it is one of the wrapped nodes, because the throw walks out and the outer lambda resumes. A park in an unwrapped node loses the rest of that node.

Concrete hole: `EvalWhileExpression` evals the condition and the body with no `try`. A `delay` in the body throws to the enclosing block, whose resume starts at the *next statement after the while*. The rest of the loop is gone. The same is true for `EvalIfExpression`: a park in the condition resumes after the `if`, not inside the branch that was selected.

Second hole: a block's resumed loop only catches one more park. The third park in that continuation is a bare `Eval` ([`evaluator.cpp`](../evaluator.cpp) around the `k` loop inside the block resume). It escapes the lambda.

## What still blocks a worker

All of these run on whatever thread called them. Inside `spawn`, that thread is a pool worker.

| Ad call | Blocks in | Completes when |
|---|---|---|
| `sleep` | `sleep_for`, 50ms slices | the full duration |
| `create_client` | `getaddrinfo`, then `connect` | TCP connected. Implementation is `create_client2` |
| `accept` | `accept` | a client fd. The new object is `new`'d in C++; the caller adds it to the GC. Port on that object is hardcoded `5003` |
| `send` | one `write` of at most 1024 bytes | `write` returns. Longer strings are truncated by `snprintf` into `sendBuff` |
| `read` | `read` loop | a short read |
| `readHTTP` | `read` loop | bytes contain `\r\n\r\n`, then `\r\n` becomes `\n`. Body is only what arrived with the headers |
| `sendAndReadBackHTTP` | `write`, then `read` until `0` | peer closes |
| `sendAndReadBackHTTPS` | `SSL_connect`, `SSL_write`, `SSL_read` | TLS response consumed. The function also closes the fd |
| file `read` / `write` | `read_file_content` / `write_file_content` | the whole file |
| `Environment` mutex | `std::recursive_mutex` | the lock is released. This is internal, not an Ad API |

`__thread` is a real `std::thread`. It is Kotlin `thread { }`. It stays that way. Blocking on it is correct.

## Architecture

```mermaid
flowchart TB
  subgraph task [Ad task on a pool worker]
    Call["asyncReadHTTP / asyncLock / delay / join"]
  end
  Call --> Throw["throw AdSuspendRequest"]
  Throw --> Snap["VM snapshot or evaluator continuation"]
  Snap --> Kind{"Kind"}
  Kind -->|Delay| Timer[timer heap]
  Kind -->|Join| Waiters[task waiter list]
  Kind -->|Io readiness| Reactor["kqueue or epoll thread"]
  Kind -->|Io job| Pool["fixed IO pool"]
  Timer --> Enq[enqueue task]
  Waiters --> Enq
  Reactor --> Enq
  Pool --> Enq
  Enq --> Resume["armResumeSlice pushes the result and continues"]
```

The reactor thread and the IO-pool threads do not run Ad code and do not touch the evaluator or the VM. They enqueue the `AdScheduledTask`. The worker that picks it up resumes the continuation, as the timer thread already does for `delay`.

### `Kind::Io`

Add `AdSuspendRequest::Kind::Io` beside `Delay` and `Join`. The worker loop gains a third branch next to `parkOnDelay` and `parkOnJoin`.

Two shapes share the kind:

- **Readiness.** fd, interest (`Read`, `Write`, `Accept`), and the socket. The reactor registers the fd and, when `kevent` / `epoll_wait` reports it, enqueues the task. Resume performs one non-blocking attempt. It may park again with a bigger buffer. One readable event is not a finished HTTP message.
- **Job.** A `std::function` that runs on the IO pool and returns an `Ad_Object*` or an error. The pool thread enqueues the task with `pending_resume` or `pending_error` set. The carrier never `future.get`s the job.

`requestCancel` of a parked Io task drops the fd interest or abandons the job and fails the task with `"task cancelled"`, same as a parked `delay`. Abandoning a job does not mean the IO thread stops: a thread blocked in `read` or `getaddrinfo` runs to completion and its result is discarded if the task has already failed. A reactor registration can be removed immediately.

Destructor of `TaskScheduler` stops the reactor thread and the IO pool and fails parked Io tasks, the same way it stops the timer thread.

### Reactor

One thread, owned by `TaskScheduler`, separate from the delay timer. `kevent` and the timer heap do not share a wait.

- Darwin: `kqueue`. Linux: `epoll`. No libuv and no Asio.
- Only the reactor thread calls `kevent` / `epoll_wait`. Workers send register and deregister commands through a wakeup (`EVFILT_USER` on Darwin, `eventfd` on Linux).
- `O_NONBLOCK` is set for the duration of an `async*` call and cleared when that call completes, fails, or is cancelled. `readHTTP` and the other blocking methods must then block in `read` again on that fd. An IO-pool job never sets `O_NONBLOCK`.
- A socket is not used blocking and asynchronously at the same time. Overlap is a programming error. Clearing the flag at the end of the async call is what keeps a later `readHTTP` correct.

### IO pool

Fixed size, default `2 * hardware_concurrency`, override `ADLANG_IO_THREADS`. Unbounded thread-per-call is the overflow-pthread problem the scheduler already removed.

Off-task calls do not hop to this pool. They block in place.

### Resume value and GC

The partial bytes, the `SSL*`, and the job state are C++ data on the socket or on the suspend record, not `Ad_Object`s. The finished string or error is allocated on the task GC when the call completes, then `copy()`'d into the joiner, same as a `delay` result. The per-task heap already lives in `frontend_state` across a park. The socket object has to stay reachable from the continuation or from `kept_alive` for the whole wait.

`Ad_Socket_Object::copy` is still a stub. Do not copy a live socket across heaps. The task that owns the fd is the one that parks on it.

## Phase 1 — Evaluator continuations

The VM does not need this phase. The evaluator does, or `./main` and `./main -vm` disagree as soon as a park sits in a loop or a branch.

Wrap `AdSuspendRequest` the same way `let` and infix already do, so resume re-enters the node instead of the statement after it:

| Node | Resume must |
|---|---|
| `if` | Re-eval the condition if it parked. If the condition finished, resume inside the branch that was taken, then produce the branch result |
| `while` | Resume inside the body or the condition, then go back to the condition. Do not skip to the statement after the loop. Honor `break`, `continue`, and `return` |
| `for` | Same, plus the iterator value for this step |
| assign | Finish the RHS, then store |
| prefix, `+=`, prefix/postfix increment | Finish the operand, then apply the operator |
| index | Finish the left or the index, then index |
| list / hash elements | Keep elements already evaluated, continue the rest, then build the object |
| member access | Finish the owner or the method arguments, then dispatch |
| keyword arguments | Same catch the positional arguments already have. Today the `kw_args` loop in `evalCallExpression` is outside the `try` |
| `ApplyFunction` | Let the throw propagate. Do not catch it there. Callers wrap |

Block and call-argument resumes must catch a park at every further statement or argument, not only one more time. The current second lambda evals the rest with a bare `Eval`. Replace that with the same wrap, or resume by re-entering `EvalBlockStatement` at a start index so the depth is not fixed at two.

Out of scope for this phase: rewriting the evaluator into a real CPS of every expression. The nodes above are the ones that can contain a call. A park in any of them has to come back to that node.

Tests for this phase use `delay` only, so they do not wait on the reactor:

- `delay` in a `while` body runs the remaining iterations.
- `delay` in an `if` condition still runs the chosen branch.
- `delay` three times in one block runs the statements after the third `delay`.
- `let x = foo()` where `foo` delays returns the value after the delay.
- The same four programs on `./main -vm`.

## Phase 2 — Scheduler Io, reactor, IO pool

No Ad-visible method yet, apart from what is needed to test the waiter. Land this before `asyncReadHTTP`, so the method is not written twice.

- `Kind::Io`, park list, wakeup fd, reactor thread, IO pool, cancel, destructor.
- A test-only or internal park that registers an fd and resumes when it is readable, plus a test that submits an IO-pool job and checks the pool worker is not the task worker.
- `task_cancel` of a readiness park removes the registration and fails the task.
- Metrics: a parked Io task is `Waiting`, same status `delay` uses. It is not `Running`.

## Phase 3 — `asyncReadHTTP`

First Ad method on the reactor. Specified in [`docs/kotlin_async_http_model.plan.md`](kotlin_async_http_model.plan.md). The rules that bind this phase:

- New runtime method on `OBJ_SOCKET`. Branches next to `readHTTP` in the evaluator member dispatch and in `call_runtime_bound_method`. Declaration in `socket_utils.h`. No opcode.
- `readHTTP` in `socket_utils.cpp` is not modified and is not called on the carrier by the async path.
- Result matches `readHTTP` for the same bytes.
- Inside a task: non-blocking `read` on `connfd`, park `Read` on `EAGAIN`, append to a `std::string` on the suspend state, park again until `\r\n\r\n` or `n <= 0`, then rewrite newlines and resume the string.
- Clear `O_NONBLOCK` when the call completes, the peer resets, the task is cancelled, or the socket is closed.
- Off a task: the blocking header loop, on that thread, without setting `O_NONBLOCK`.
- `close` while a task is parked in `asyncReadHTTP` fails that waiter and deregisters the fd.
- Bootstrap does not change `MultiThreadedEchoServer` to call it. A new example does.

Done for this phase: N tasks, N larger than the worker count, each blocked on a peer that waits ~200ms before sending headers, finish in about one wait on `./main` and `./main -vm`. A sibling `delay` runs during the wait. `readHTTP` from `spawn` still pins its worker. After `asyncReadHTTP` returns, `readHTTP` on that socket still blocks.

## Phase 4 — The rest of TCP

Each method is new. The current method stays blocking and keeps its completion rule, including the quirks.

| New method | Parks on | Completes like |
|---|---|---|
| `asyncConnect` | `Write` after non-blocking `connect` returns `EINPROGRESS`, then `SO_ERROR` | `create_client2`'s connect, without DNS. DNS is phase 5 |
| `asyncAccept` | `Read` on `listenfd` | `accept_socket`. Returned object is registered with the task GC. The hardcoded port `5003` on the accepted object gets fixed here because this path constructs that object; `accept_socket` itself stays as it is |
| `asyncSend` | `Write` on `EAGAIN`, retaining the unsent tail | one logical send. Keep the 1024-byte cap unless a test needs a larger payload; if the cap is raised, raise it only on `asyncSend` |
| `asyncRead` | `Read` on `EAGAIN` | `read_socket`: stop on a short read |
| `asyncSendAndReadBackHTTP` | `Write` until the request is flushed, then `Read` until `0` | `sendAndReadBackHTTP` |

`asyncConnect` does not call `getaddrinfo`. The caller passes an address already resolved, or phase 5's `asyncCreateClient` does DNS on the IO pool and then calls this connect. Splitting them keeps the reactor out of the resolver.

Do not move `sock.ad` servers onto these methods. Add examples that `spawn` them.

## Phase 5 — DNS and TLS, on the IO pool

These stay blocking syscalls. The task parks, an IO-pool thread blocks.

- `asyncCreateClient(host, port)`: IO thread runs `getaddrinfo` and a blocking `connect`, or `getaddrinfo` plus phase 4's non-blocking connect. Prefer the second so only DNS occupies an IO thread. Resume the connected socket or an `Ad_Error_Object`.
- `asyncSendAndReadBackHTTPS`: IO thread runs today's `SSL_connect` / `SSL_write` / `SSL_read` sequence. Do not build a `SSL_ERROR_WANT_READ` state machine in this plan. The IO thread holds the `SSL*`. The task is parked for the whole handshake and body. Resume the response string. Closing the fd stays part of this call, because `sendAndReadBackHTTPS` closes it today and the async method matches it.
- Failures that today `perror` and return `nullptr` resume an `Ad_Error_Object` on the parked path. The blocking methods may keep `perror` until they are touched for another reason. Do not touch them just to unify errors.

A local TLS stub is the test. No call to `adrianus.ro`.

## Phase 6 — Files, on the IO pool

File methods read and write the entire contents in one call. There is no readiness loop worth a reactor.

- `asyncRead` and `asyncWrite` on `OBJ_FILE`, next to the current methods in both dispatchers.
- Inside a task: park, IO thread runs `read_file_content` / `write_file_content`, resume the string or `null`.
- Off a task: the current blocking function.
- Current `read` / `write` stay blocking, including inside a task.

## Phase 7 — Mutex and Channel

Kotlin `Mutex` and `Channel` park the coroutine. `std::mutex` and `Environment`'s `recursive_mutex` cannot. They stay internal and blocking. Do not try to park them.

Ad-level objects, both runtime builtins, both frontends:

- `mutex()` returns an `OBJ_MUTEX`. `asyncLock` parks the task if the mutex is held and resumes when the holder calls `unlock`. `unlock` from a task that does not hold it is an error. The lock is not reentrant. This is not `synchronized` and it does not guard existing unsynchronized lists or instance fields. Shared data races stay races unless the program locks.
- `channel(capacity)` returns an `OBJ_CHANNEL`. `asyncSend` parks when the buffer is full. `asyncReceive` parks when it is empty. Capacity 0 is a rendezvous: send and receive resume each other. `close` on the channel fails parked senders and wakes parked receivers with a closed error.

No `select`. No channel operators in the parser. Both are method calls, so the VM needs no opcode and the evaluator needs the phase 1 wrappers to use them inside `while`.

Cancel of a task parked on a mutex or a channel removes it from that waiter list and fails the task. The mutex stays locked if the cancelled task was the waiter, not the holder. If the cancelled task holds the lock, the lock stays held. Kotlin's `Mutex` cancels the waiter and unlocks only through `withLock`'s `finally`. Ad has no `finally`. Document that `unlock` is the caller's job, including on the error path. Do not unlock on cancel of the holder, because the critical section may have stopped halfway.

## Cancellation, close, and process exit

One rule for every kind: `task_cancel` fails a parked task immediately and removes its waker (timer generation, join waiter, fd interest, IO job result, mutex waiter, channel waiter). A running task still only notices at the next `ad_task_checkpoint` or the next park, which is the cooperative cancel that `delay` already has.

`TaskScheduler` destruction fails every parked task and joins the timer thread, the reactor thread, and the IO pool. It does not block forever on an IO thread stuck in a remote `read`. Those threads are detached from destruction only if they cannot be joined within the existing shutdown. Prefer making the test peers local and short so shutdown joins. If an IO thread cannot be interrupted, record it as a known limit of phase 5 and phase 6 rather than adding `pthread_cancel`.

## Explicitly unchanged

- `sleep`, `__thread`, `thread_utils`, and every current socket and file method.
- `readHTTP`'s source, its header-only stop, and its newline rewrite.
- The 1024-byte `send` cap on the blocking `send`.
- No HTTP/2, chunked reader, redirects, connection pool, or `Content-Length` body loop.
- No `suspend` keyword, no `withContext`, no `select`, no `coroutineScope`, no `Flow`.
- No parking of `std::mutex`, `Environment`, or `future.get` inside the scheduler.
- `accept_socket`'s hardcoded port, until `asyncAccept` constructs its own client object.

## Tests

Every phase runs on `./main` and `./main -vm`. Peers are local.

- Phase 1: the four `delay` position tests above.
- Phase 3: 200 concurrent `asyncReadHTTP` against a peer that waits 200ms, wall clock near one wait, sibling `delay` completes during it. `readHTTP` from `spawn` still takes N times the wait if N workers are pinned. Existing `__thread` socket examples still pass.
- Phase 4: `asyncAccept` plus `asyncSend` on one task, `asyncConnect` plus `asyncSendAndReadBackHTTP` on many tasks, same timing shape.
- Phase 5: one HTTPS round trip through `asyncSendAndReadBackHTTPS` to a local TLS stub. One `asyncCreateClient` to `127.0.0.1` so DNS is the local resolver, not a remote host.
- Phase 6: `asyncRead` of a file that exists, and a spawn that calls the blocking file `read` still blocks that worker.
- Phase 7: two tasks, one holds `asyncLock` across a `delay`, the other enters only after `unlock`. A rendezvous channel exchanges one value with both tasks parked at once.
- Regression that must keep passing: `test_spawn_async.ad`, a `__thread` `sleep` example, `requests.ad` `get3` from the main thread, `MultiThreadedEchoServer` still calling `readHTTP`.

## Order

1. Phase 1 evaluator wraps, proven with `delay`.
2. Phase 2 reactor and IO pool, no Ad API except what the C++ tests call.
3. Phase 3 `asyncReadHTTP`.
4. Phase 4 TCP methods.
5. Phase 5 DNS and HTTPS on the IO pool.
6. Phase 6 files on the IO pool.
7. Phase 7 mutex and channel.
8. Note in [`docs/vm-documentation.md`](vm-documentation.md) §14 and the threading section: which methods park inside a task, which methods block, and that the VM snapshot is the continuation.

Do not start phase 3 before phase 2. Do not implement `asyncReadHTTP` by calling blocking `readHTTP` on the carrier.

## Done when

- A task can `delay`, `join`, `asyncReadHTTP`, `asyncConnect`, `asyncAccept`, `asyncSend`, `asyncRead`, `asyncSendAndReadBackHTTP`, `asyncSendAndReadBackHTTPS`, `asyncCreateClient`, `asyncRead` / `asyncWrite` a file, `asyncLock`, and `asyncSend` / `asyncReceive` on a channel without pinning a `TaskScheduler` worker for the wait.
- The same programs pass on the evaluator and the VM, including a park inside `while` and `if`.
- Every method that existed before this plan still blocks, including inside a task.
- `__thread` servers are unchanged.
- HTTPS, DNS, and files occupy an IO-pool thread while they run. TCP waits occupy an fd registration and no thread.
- `Thread.sleep`'s Ad equivalent, `sleep`, still blocks the physical thread.
