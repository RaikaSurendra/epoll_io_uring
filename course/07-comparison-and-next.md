# Module 7: Comparison, Benchmarking & What's Next

We've built three servers. Now let's put them side by side, measure them, and explore what's beyond.

---

## 7.1 — Three Architectures at a Glance

```
SYNC (thread-per-request)
══════════════════════════
Thread 1: accept → [blocked on read] → parse → [blocked on file read] → write → close
Thread 2: accept → [blocked on read] → parse → [blocked on file read] → write → close
Thread 3: ...
  ↑ OS scheduler decides who runs


EPOLL (readiness-driven, single thread)
═══════════════════════════════════════
     ┌─── epoll_wait() ◄──────────────────────────────┐
     │                                                  │
     ▼                                                  │
  event ready?                                         │
   ├─ listen: accept(), register new conn              │
   ├─ EPOLLIN: read(socket) — non-blocking             │
   ├─ EPOLLOUT: read(file) BLOCKING, write(socket)     │
   └─ error: close                                     │
     │                                                  │
     └──────────────────────────────────────────────────┘


IO_URING (completion-driven, single thread)
═══════════════════════════════════════════
     ┌─── submit_and_wait() ◄──────────────────────────┐
     │                                                  │
     ▼                                                  │
  CQE arrived?                                         │
   ├─ accept completed: schedule recv                  │
   ├─ recv completed: parse, schedule send             │
   ├─ send completed: schedule read(file)              │
   ├─ read(file) completed: schedule send              │
   └─ error: schedule close                            │
     │                                                  │
     └──────────── (all I/O done by kernel) ────────────┘
```

---

## 7.2 — Detailed Comparison

### Programming Model

| Aspect | sync | epoll | io_uring |
|--------|------|-------|----------|
| **Mental model** | Sequential code | State machine (explicit) | Callback chain (explicit) |
| **Connection state** | Thread stack | `struct conn` on heap | `struct conn` on heap |
| **Error handling** | Check return values | Check return + EAGAIN | Check `cqe->res` |
| **Code complexity** | ~80 lines | ~130 lines | ~180 lines |
| **Debugging** | Easy (gdb, stack traces) | Medium (state machine logic) | Hard (async, callbacks) |

### Performance Characteristics

| Aspect | sync | epoll | io_uring |
|--------|------|-------|----------|
| **Concurrency model** | 1 thread per conn | 1 thread, many conns | 1 thread, many conns |
| **Memory per conn** | ~1 MB (thread stack) | ~24 KB (struct conn) | ~24 KB (struct conn) |
| **10 connections** | Fine | Slight overhead | Slight overhead |
| **10,000 connections** | ~10 GB RAM, context switches | Fine | Fine |
| **Disk I/O** | Blocks thread | Blocks event loop | Non-blocking |
| **Syscalls per request** | ~10-12 | ~6-8 | ~2-3 (batched) |

### Syscall Breakdown (serving a 48 KB file)

```
sync (12 syscalls):
  accept, read(socket), open, read(file)×3, write(socket)×4, close×2

epoll (9 syscalls):
  epoll_wait, accept, epoll_ctl(ADD), epoll_wait, read(socket),
  epoll_ctl(MOD), epoll_wait, read(file)×3+write(socket)×4 [interleaved],
  close, epoll_ctl(DEL)

io_uring (2-3 submit_and_wait calls):
  All accept/recv/send/read/close are batched into ring submissions.
  Only io_uring_enter() syscalls are visible.
```

---

## 7.3 — Benchmarking Guide

### Setup

```bash
# Inside Docker container
make all

# Create test files of various sizes
echo "Hello" > tiny.txt                           # 6 bytes
dd if=/dev/urandom of=small.bin bs=1K count=4     # 4 KB
dd if=/dev/urandom of=medium.bin bs=1M count=1    # 1 MB
dd if=/dev/urandom of=large.bin bs=1M count=100   # 100 MB

# Install benchmarking tools
apt-get install -y apache2-utils wrk
```

### Test 1: Throughput with Apache Bench

```bash
for server in sync_file_server epoll_file_server uring_file_server; do
  echo ""
  echo "════════ $server ════════"
  ./$server 8080 &
  sleep 0.5

  echo "--- tiny file (6 B) ---"
  ab -n 10000 -c 50 http://localhost:8080/tiny.txt 2>&1 | grep -E "Requests|Transfer rate"

  echo "--- small file (4 KB) ---"
  ab -n 5000 -c 50 http://localhost:8080/small.bin 2>&1 | grep -E "Requests|Transfer rate"

  echo "--- medium file (1 MB) ---"
  ab -n 500 -c 50 http://localhost:8080/medium.bin 2>&1 | grep -E "Requests|Transfer rate"

  kill %1 2>/dev/null
  wait %1 2>/dev/null
done
```

### Test 2: High concurrency

```bash
for server in sync_file_server epoll_file_server uring_file_server; do
  echo "════════ $server, c=500 ════════"
  ./$server 8080 &
  sleep 0.5
  ab -n 10000 -c 500 http://localhost:8080/tiny.txt 2>&1 | grep -E "Requests|Failed|Time taken"
  kill %1 2>/dev/null
  wait %1 2>/dev/null
done
```

### What to look for

| Metric | What it tells you |
|--------|-------------------|
| **Requests per second** | Throughput — higher is better |
| **Time per request** | Latency — lower is better |
| **Failed requests** | Reliability under load |
| **Transfer rate** | Network throughput for large files |

### Expected results (rough)

- **Tiny files, low concurrency**: all three similar
- **Tiny files, high concurrency**: sync falls behind (thread overhead)
- **Large files, any concurrency**: io_uring wins (async disk reads)
- **Many idle connections**: epoll and io_uring similar, sync exhausts threads

---

## 7.4 — What We Didn't Implement (Enhancements)

These are real optimizations used in production servers:

### Keep-Alive Connections

Our servers send `Connection: close` — one request per TCP connection. Real servers reuse connections:
```
Connection: keep-alive
```
This would require reading the next request on the same connection after sending the response.

### sendfile() / splice()

Instead of `read(file) → write(socket)` (copying data through userspace), `sendfile()` tells the kernel to send file data directly to the socket:
```c
sendfile(conn_fd, file_fd, &offset, count);  // zero-copy!
```
io_uring has `io_uring_prep_sendfile()` too.

### Content-Length Header

We skip `Content-Length` — browsers can still work because we close the connection after sending. But proper servers include it (requires `stat()` or `fstat()` to get file size).

### On-the-Fly Compression

```
Accept-Encoding: gzip
```
Compress the response body with zlib/gzip before sending. Reduces network transfer at the cost of CPU.

### Thread Pool for epoll Disk I/O

To fix epoll's blocking-disk-I/O problem without switching to io_uring:
```
epoll event loop → queue disk read to thread pool → thread does blocking read
                 → signals completion via eventfd → epoll picks it up
```
This is what libuv (Node.js's I/O library) does.

### io_uring SQPOLL

A mode where the kernel polls the submission queue in a dedicated kernel thread:
```c
io_uring_queue_init(256, &ring, IORING_SETUP_SQPOLL);
```
Eliminates even the `io_uring_submit()` syscall — true zero-syscall I/O after setup.

---

## 7.5 — Real-World Usage

| Software | I/O Model |
|----------|-----------|
| **Apache httpd** | Thread pool (sync-like) or event MPM (epoll) |
| **Nginx** | epoll (Linux), kqueue (BSD) |
| **Node.js / libuv** | epoll + thread pool for disk |
| **Redis** | epoll (single-threaded) |
| **Postgres** | Beginning io_uring support (not default) |
| **Tokio (Rust)** | epoll by default, io_uring via tokio-uring |
| **TigerBeetle** | io_uring as the foundation |

### io_uring Security Concerns

Google banned io_uring on production systems (2023) due to its large kernel attack surface. Docker blocks it by default via seccomp. The trade-off:
- **Performance**: io_uring is faster
- **Security**: io_uring exposes more kernel code to attackers
- **Maturity**: still relatively new, bugs being found

---

## 7.6 — Key Takeaways

1. **Sync is fine** for simple tools, low traffic, or when threads are cheap. Don't over-engineer.

2. **epoll is battle-tested** — the backbone of most high-performance Linux servers. Its limitation (no disk I/O) is worked around with thread pools in practice.

3. **io_uring is the future** — one API for everything, fewer syscalls, true async disk I/O. But it's complex and has security concerns.

4. **The progression** reflects a deeper truth:
   ```
   Blocking → Readiness notification → Completion notification
   (simple)    (event-driven)           (fully async)
   ```
   Each step trades simplicity for performance.

5. **State management** is the real complexity. Going from thread stacks to explicit state machines is the hardest part of event-driven programming.

---

## 7.7 — Further Reading

- **epoll man pages**: `man 7 epoll`, `man 2 epoll_ctl`, `man 2 epoll_wait`
- **io_uring guide**: [Efficient IO with io_uring](https://kernel.dk/io_uring.pdf) by Jens Axboe
- **liburing source**: https://github.com/axboe/liburing
- **C10K problem**: http://www.kegel.com/c10k.html
- **Beej's Guide to Network Programming**: https://beej.us/guide/bgnet/
- **The original article**: https://theconsensus.dev/p/2026/05/18/serving-files-three-ways.html

---

## Final Exercises 📝

### Exercise 1: Run the full benchmark suite

Run the benchmarks from Section 7.3. Record results in a table. Do they match predictions?

### Exercise 2: Add Content-Length

Modify all three servers to:
1. `fstat()` the file to get its size
2. Include `Content-Length: <size>\r\n` in the 200 response headers

Verify with: `curl -I localhost:8080/common.h` (should show Content-Length).

### Exercise 3: Add sendfile() to the sync server

Replace the `read(file) → write_all(socket)` loop in `sync.c` with a single `sendfile()` call. Benchmark the difference with a large file.

### Exercise 4: Add keep-alive

Modify the epoll server to support `Connection: keep-alive`:
- Don't close after sending the response
- Switch back to EPOLLIN to read the next request
- Close only on timeout or `Connection: close`

### Exercise 5: Make epoll disk I/O non-blocking

Add a thread pool to the epoll server:
- When `start_response()` needs to read a file, submit the read to a worker thread
- The worker thread reads the file and writes to an `eventfd`
- Register the `eventfd` with epoll
- When epoll signals the `eventfd`, continue sending the response

This replicates what libuv/Node.js does internally.

---

## Course Complete 🎉

You've built the same server three ways and understand:
- Why each approach exists
- What it's good at
- How the code maps to kernel APIs
- Where each one falls short

The best way to solidify this: **modify the code**. Add features, break things, benchmark, and read the man pages when confused.
