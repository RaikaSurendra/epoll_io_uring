# Linux I/O Models: A Hands-On Course

**Build the same HTTP file server three ways to master synchronous, epoll, and io_uring I/O.**

Based on [Phil Eaton's article](https://theconsensus.dev/p/2026/05/18/serving-files-three-ways.html).

---

## Course Structure

| Module | Title | Time | What You'll Learn |
|--------|-------|------|-------------------|
| **0** | [Prerequisites & Setup](00-prerequisites.md) | 30 min | File descriptors, TCP basics, HTTP, blocking vs non-blocking, Docker setup |
| **1** | [The Shared Foundation](01-shared-foundation.md) | 45 min | `common.h` line by line — sockets, HTTP parsing, MIME, response formatting |
| **2** | [The Synchronous Server](02-sync-server.md) | 60 min | `sync.c` — threads, blocking I/O, partial writes, SIGPIPE |
| **3** | [Understanding epoll](03-epoll-concepts.md) | 45 min | Readiness model, epoll API, the file limitation, non-blocking sockets |
| **4** | [The epoll Server](04-epoll-server.md) | 75 min | `epoll.c` — event loop, state machine, EPOLLIN/EPOLLOUT switching |
| **5** | [Understanding io_uring](05-iouring-concepts.md) | 60 min | Completion model, SQ/CQ rings, multishot, user data, batching |
| **6** | [The io_uring Server](06-iouring-server.md) | 90 min | `uring.c` — callback dispatch, async file I/O, full request lifecycle |
| **7** | [Comparison & What's Next](07-comparison-and-next.md) | 60 min | Benchmarking, enhancement ideas, real-world usage, further reading |

**Total: ~7-8 hours** (including exercises)

---

## Learning Path

```
Module 0 ─→ Module 1 ─→ Module 2 ─→ Module 3 ─→ Module 4 ─→ Module 5 ─→ Module 6 ─→ Module 7
 Setup       common.h     sync.c    epoll theory   epoll.c   uring theory   uring.c    Compare
                           ▲                         ▲                        ▲
                           │                         │                        │
                        Baseline              Readiness model          Completion model
```

Each module builds on the previous. The servers increase in complexity but solve the same problem.

---

## How to Use This Course

1. **Read the module** — each one explains the concepts and walks through code
2. **Read the source file** — open the `.c` file side by side with the module
3. **Build and run** — every module has build/test commands
4. **Do the exercises** — they reinforce understanding through modification
5. **Check the checkpoint** — verify you can answer the listed questions

---

## Quick Start

```bash
cd /path/to/epoll_iouring
docker build -t fileserver .
docker run --rm -it -p 8080:8080 -v $(pwd):/app fileserver bash
make all
./test.sh
```

---

## Files Reference

### Source Code
| File | Lines | Description |
|------|-------|-------------|
| `common.h` | ~90 | Shared utilities (socket, HTTP, MIME) |
| `sync.c` | ~120 | Thread-per-request server |
| `epoll_check.c` | ~25 | Proves epoll can't watch files |
| `epoll.c` | ~170 | Single-threaded epoll server |
| `uring.c` | ~220 | Single-threaded io_uring server |

### Course Materials
| File | Description |
|------|-------------|
| `course/SYLLABUS.md` | This file — course overview |
| `course/00-prerequisites.md` | Setup and foundational concepts |
| `course/01-shared-foundation.md` | common.h deep dive |
| `course/02-sync-server.md` | sync.c deep dive |
| `course/03-epoll-concepts.md` | epoll theory + limitation demo |
| `course/04-epoll-server.md` | epoll.c deep dive |
| `course/05-iouring-concepts.md` | io_uring theory |
| `course/06-iouring-server.md` | uring.c deep dive |
| `course/07-comparison-and-next.md` | Benchmarks, enhancements, further reading |

### Infrastructure
| File | Description |
|------|-------------|
| `Makefile` | Build all targets |
| `Dockerfile` | Ubuntu 24.04 + clang + liburing |
| `test.sh` | Smoke tests for all three servers |
| `index.html` | Test page served by `/` |
| `www/` | Additional test files |
