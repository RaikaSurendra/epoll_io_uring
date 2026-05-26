# Serving Files Over HTTP: sync, epoll & io_uring

> Build the same HTTP file server three ways to understand Linux I/O models — from blocking threads to kernel-driven async.

Based on [Phil Eaton's article — *Serving files over HTTP three ways*](https://theconsensus.dev/p/2026/05/18/serving-files-three-ways.html).

---

## Table of Contents

- [Why This Project](#why-this-project)
- [The Three Servers](#the-three-servers)
- [Quick Start](#quick-start)
- [Build & Run](#build--run)
- [Architecture](#architecture)
- [Course Materials](#course-materials)
- [Comparison](#comparison)
- [Project Structure](#project-structure)
- [Credits & References](#credits--references)

---

## Why This Project

A file server is the perfect lens for studying I/O because it exercises **both network and disk I/O** in a small program. This repo implements the same server three ways, progressing from simple to sophisticated:

```
Blocking threads  →  Readiness notification (epoll)  →  Completion notification (io_uring)
```

Each step trades simplicity for performance and scalability. The code is intentionally minimal (~80–220 lines per server) so the I/O model differences are front and center.

---

## The Three Servers

| Server | File | I/O Model | Concurrency | Disk I/O | Lines |
|--------|------|-----------|-------------|----------|-------|
| **sync** | `sync.c` | Blocking | Thread per connection | Blocking | ~120 |
| **epoll** | `epoll.c` | Readiness-driven | Single thread, multiplexed | Blocking (epoll can't watch files) | ~170 |
| **io_uring** | `uring.c` | Completion-driven | Single thread, multiplexed | Truly async | ~220 |

Plus `epoll_check.c` — a 25-line proof that epoll returns `EPERM` for regular files.

---

## Quick Start

**Linux required** — `epoll` and `io_uring` are Linux-only. Use Docker on macOS/Windows:

```bash
# Clone
git clone https://github.com/RaikaSurendra/epoll_io_uring.git
cd epoll_io_uring

# Build & enter container
docker build -t fileserver .
docker run --rm -it -p 8080:8080 -v $(pwd):/app fileserver bash

# Inside container
make all
./test.sh          # smoke tests for all three servers
```

### Native Linux

```bash
sudo apt-get install -y clang liburing-dev make curl
make all
```

---

## Build & Run

```bash
make all                          # builds all four targets

./sync_file_server  [port]        # default 8080
./epoll_file_server [port]
./uring_file_server [port]

# Test
curl http://localhost:8080/common.h
curl http://localhost:8080/               # serves index.html
curl -I http://localhost:8080/nonexistent  # 404
```

### Smoke Tests

```bash
chmod +x test.sh && ./test.sh
```

Runs 3 tests (known file, 404, index.html) against each server.

---

## Architecture

### Shared Code — `common.h`

All servers share four utilities:

| Function | Purpose |
|----------|---------|
| `listen_socket(port)` | Create, bind, listen on a TCP socket |
| `parse_http_get()` | Extract path from `GET /path HTTP/1.1` |
| `mime_for()` | Map file extension to MIME type |
| `build_ok_headers()` / `build_404()` | Format HTTP response headers |

### 1. Synchronous — `sync.c`

```
main:    accept() → pthread_create(serve)
serve:   read(socket) → parse → open(file) → read(file) → write(socket) → close
```

One thread per connection. Everything blocks. Simple but doesn't scale — thousands of threads exhaust memory and the OS scheduler.

### 2. epoll — `epoll.c`

```
main:       listen_socket → O_NONBLOCK → epoll_create1 → register listen fd
loop:       epoll_wait() → for each event:
              listen fd → accept() in loop, register new conns
              EPOLLIN   → on_readable() — accumulate request
              EPOLLOUT  → on_writable() — send headers + file
```

Single thread handles all connections via readiness events. Sockets are non-blocking; epoll tells us when they're ready. **Disk I/O still blocks** — epoll can't monitor regular files (`EPERM`).

### 3. io_uring — `uring.c`

```
main:       listen_socket → io_uring_queue_init(256) → multishot accept
loop:       submit_and_wait(1) → for each CQE: dispatch via callback

Callback chain:
  on_accept → on_recv → start_response → on_write_headers
           → on_read_file ↔ on_write_file → on_close
```

We submit I/O requests (accept, recv, send, read, close) to the kernel and get completion events back. Works for **both sockets and files**. Multishot accept keeps accepting without re-submission.

---

## Course Materials

A structured **8-module course** is included in the `course/` directory — designed for self-paced learning with line-by-line walkthroughs, diagrams, exercises, and checkpoints.

**Start here → [`course/SYLLABUS.md`](course/SYLLABUS.md)**

| Module | Title | Time |
|--------|-------|------|
| 0 | Prerequisites & Environment Setup | 30 min |
| 1 | The Shared Foundation — `common.h` | 45 min |
| 2 | The Synchronous Server — `sync.c` | 60 min |
| 3 | Understanding epoll — Concepts | 45 min |
| 4 | The epoll Server — `epoll.c` | 75 min |
| 5 | Understanding io_uring — Concepts | 60 min |
| 6 | The io_uring Server — `uring.c` | 90 min |
| 7 | Comparison, Benchmarking & What's Next | 60 min |

Each module includes: code walkthroughs, ASCII architecture diagrams, contrast tables, hands-on exercises, and self-test checkpoints.

---

## Comparison

| Aspect | sync | epoll | io_uring |
|--------|------|-------|----------|
| **Syscalls per request** | ~10-12 | ~6-8 | ~2-3 (batched) |
| **Disk I/O** | Blocking | Blocking (`EPERM` on files) | Truly async |
| **Concurrency** | Thread per conn | Single thread, many conns | Single thread, many conns |
| **Memory per conn** | ~1 MB (thread stack) | ~24 KB (struct) | ~24 KB (struct) |
| **Complexity** | Low | Medium | High |
| **Best for** | Low traffic / prototyping | Network-heavy, many connections | High throughput, mixed I/O |

### Real-world usage

| Software | I/O Model |
|----------|-----------|
| Nginx | epoll (Linux), kqueue (BSD) |
| Redis | epoll (single-threaded) |
| Node.js / libuv | epoll + thread pool for disk |
| Postgres | io_uring support (not default) |
| TigerBeetle | io_uring as foundation |

---

## Project Structure

```
.
├── common.h            # Shared: socket setup, HTTP parsing, MIME, headers
├── sync.c              # Server 1: thread-per-request, blocking I/O
├── epoll_check.c       # Demo: epoll rejects regular files (EPERM)
├── epoll.c             # Server 2: single-threaded epoll event loop
├── uring.c             # Server 3: io_uring submission/completion queues
├── Makefile            # Build targets
├── Dockerfile          # Ubuntu 24.04 + clang + liburing-dev
├── test.sh             # Smoke tests for all servers
├── index.html          # Root test page
├── www/                # Additional test files
│   ├── index.html
│   └── hello.txt
├── course/             # 8-module self-paced course
│   ├── SYLLABUS.md
│   ├── 00-prerequisites.md
│   ├── 01-shared-foundation.md
│   ├── 02-sync-server.md
│   ├── 03-epoll-concepts.md
│   ├── 04-epoll-server.md
│   ├── 05-iouring-concepts.md
│   ├── 06-iouring-server.md
│   └── 07-comparison-and-next.md
└── README.md           # This file
```

---

## Credits & References

- **Article**: [Serving files over HTTP three ways](https://theconsensus.dev/p/2026/05/18/serving-files-three-ways.html) by Phil Eaton
- **io_uring guide**: [Efficient IO with io_uring](https://kernel.dk/io_uring.pdf) by Jens Axboe
- **liburing**: https://github.com/axboe/liburing
- **epoll**: `man 7 epoll`
- **C10K problem**: http://www.kegel.com/c10k.html
- **Beej's Network Guide**: https://beej.us/guide/bgnet/

---

## License

This project is for educational purposes. The original article content belongs to its author.
