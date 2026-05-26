# Module 5: Understanding io_uring — Concepts

io_uring is Linux's modern async I/O interface. It solves epoll's two biggest limitations: disk I/O and syscall overhead. This module covers the theory before we walk through the server code.

**Concepts**: submission/completion queues, ring buffers, multishot, callback-via-userdata

---

## 5.1 — What io_uring Solves

Recall the two problems from epoll:

| Problem | epoll | io_uring |
|---------|-------|----------|
| Disk I/O | Cannot watch regular files (EPERM) | Handles files, sockets, timers — everything |
| Syscall overhead | 1 syscall per I/O operation | Batch N operations into 1 submit syscall |

### The key mental shift

```
epoll:     "Tell me when it's READY, I'll do the work."
io_uring:  "Here's the work. Do it for me. Tell me when it's DONE."
```

This is the **readiness vs completion** distinction. io_uring is a completion-based API — you describe the I/O you want, the kernel performs it, and you collect the results.

---

## 5.2 — The Ring Buffer Architecture

io_uring uses two ring buffers shared between userspace and the kernel:

```
   Userspace                          Kernel
  ┌──────────────────┐          ┌──────────────────┐
  │ Submission Queue  │ ──────→ │                    │
  │ (SQ)              │  submit │  Kernel processes  │
  │                   │         │  I/O requests      │
  │ [SQE][SQE][SQE]  │         │                    │
  └──────────────────┘          │                    │
                                │                    │
  ┌──────────────────┐          │                    │
  │ Completion Queue  │ ←────── │                    │
  │ (CQ)              │  done   │                    │
  │                   │         │                    │
  │ [CQE][CQE][CQE]  │         └──────────────────┘
  └──────────────────┘
```

### Terminology

| Term | Full Name | What It Is |
|------|-----------|------------|
| **SQ** | Submission Queue | Ring buffer where you push I/O requests |
| **SQE** | Submission Queue Entry | One I/O request (e.g., "read 4096 bytes from fd 7") |
| **CQ** | Completion Queue | Ring buffer where kernel pushes results |
| **CQE** | Completion Queue Entry | One I/O result (e.g., "read completed, got 4096 bytes") |

### Why ring buffers?

Ring buffers are **shared memory** between userspace and kernel. This avoids copying data back and forth on every operation. The kernel and userspace just update head/tail pointers — extremely efficient.

```
Ring buffer (simplified):

  tail                           head
   ↓                              ↓
  [SQE3][SQE4][SQE5][    ][    ][SQE1][SQE2]
                                 ↑ kernel reads from here
   ↑ you write new entries here
```

---

## 5.3 — The Lifecycle of an I/O Operation

```
Step 1: GET an SQE
   sqe = io_uring_get_sqe(&ring)     // grab an empty slot from the SQ
                                      // returns NULL if ring is full

Step 2: PREPARE the SQE
   io_uring_prep_recv(sqe, fd, buf, len, flags)  // fill in the operation details
   io_uring_sqe_set_data(sqe, my_context)         // attach your callback data

Step 3: SUBMIT
   io_uring_submit_and_wait(&ring, 1)  // push SQEs to kernel, wait for ≥1 CQE

Step 4: HARVEST completions
   io_uring_for_each_cqe(&ring, head, cqe) {
     struct my_ctx *ctx = io_uring_cqe_get_data(cqe);  // get your data back
     // cqe->res = result (bytes read, fd number, or negative errno)
     handle_completion(ctx, cqe->res);
   }
   io_uring_cq_advance(&ring, count);  // tell kernel we consumed N CQEs
```

### Key: CQEs are 1:1 with SQEs (usually)

Each SQE produces exactly one CQE — except for **multishot** operations where one SQE can produce many CQEs over time.

---

## 5.4 — Supported Operations

io_uring can do almost anything the kernel can do:

| Operation | prep function | Equivalent syscall |
|-----------|---------------|--------------------|
| Accept connection | `io_uring_prep_accept()` | `accept()` |
| Accept (multishot) | `io_uring_prep_multishot_accept()` | `accept()` × ∞ |
| Receive data | `io_uring_prep_recv()` | `recv()` |
| Send data | `io_uring_prep_send()` | `send()` |
| Read file | `io_uring_prep_read()` | `read()` / `pread()` |
| Write file | `io_uring_prep_write()` | `write()` / `pwrite()` |
| Close fd | `io_uring_prep_close()` | `close()` |
| Open file | `io_uring_prep_openat()` | `openat()` |
| Stat file | `io_uring_prep_statx()` | `statx()` |
| Timeout | `io_uring_prep_timeout()` | N/A |
| Link/chain | `io_uring_sqe_set_flags(IOSQE_IO_LINK)` | N/A |

The **universality** is io_uring's superpower — one API for everything.

---

## 5.5 — Multishot Accept

Normal (oneshot) accept:
```
Submit: "accept one connection on listen_fd"
Result: one CQE with the new conn_fd
        → must submit another accept SQE to get the next connection
```

Multishot accept:
```
Submit: "keep accepting connections on listen_fd forever"
Result: one CQE per connection, indefinitely
        → no need to resubmit (until IORING_CQE_F_MORE clears)
```

### The F_MORE flag

```c
io_uring_for_each_cqe(&ring, head, cqe) {
  // ...
  if (!(cqe->flags & IORING_CQE_F_MORE))
    free(ctx);  // multishot stopped — this was the last CQE
  // If F_MORE is set, more CQEs will come — don't free the context!
}
```

When `IORING_CQE_F_MORE` is set: multishot is still active, more completions coming.
When it's clear: multishot stopped (kernel ran out of resources, etc.) — re-arm it.

---

## 5.6 — The User Data Pattern

Every SQE has a 64-bit user data field. The kernel doesn't touch it — just gives it back in the corresponding CQE. This is how you know **what** completed.

### Our pattern: callback + argument

```c
typedef void (*ev_cb)(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);

struct cb_ctx {
  ev_cb cb;            // function to call on completion
  void *ud;            // argument to pass (usually struct conn*)
  struct io_uring *ring;
};
```

We attach this to every SQE:
```c
struct cb_ctx *ctx = malloc(sizeof(*ctx));
ctx->cb = on_recv;
ctx->ud = connection;
ctx->ring = &ring;
io_uring_sqe_set_data(sqe, ctx);
```

When the CQE arrives:
```c
struct cb_ctx *ctx = io_uring_cqe_get_data(cqe);
ctx->cb(ctx->ring, cqe, ctx->ud);   // dispatch!
free(ctx);
```

This turns io_uring into a callback-driven framework.

---

## 5.7 — Ring Overflow: What Happens When the SQ is Full?

```c
struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
if (!sqe) {
  // Ring is full! All 256 slots are occupied.
  io_uring_submit(&ring);           // flush pending to kernel
  sqe = io_uring_get_sqe(&ring);    // try again
}
```

The SQ has a fixed size (we chose 256 in `io_uring_queue_init(256, ...)`). If we fill it before submitting, `io_uring_get_sqe()` returns NULL.

**Production strategy**: keep an overflow queue in memory. Drain it in the main loop before adding new requests.

---

## 5.8 — CQE Result Field

`cqe->res` mirrors what the equivalent syscall would return:

| Operation | `cqe->res` meaning |
|-----------|--------------------|
| accept | New fd (>= 0) or negative errno |
| recv | Bytes received, 0 = EOF, negative = error |
| send | Bytes sent, negative = error |
| read | Bytes read, 0 = EOF, negative = error |
| close | 0 on success, negative = error |

Always check `cqe->res <= 0` to detect errors and EOF.

---

## 5.9 — io_uring vs epoll: Side by Side

### Accepting a connection

```
epoll:
  1. epoll_wait() returns EPOLLIN on listen_fd       [syscall]
  2. accept(listen_fd)                                 [syscall]
  3. epoll_ctl(ADD, new_conn_fd)                       [syscall]
  Total: 3 syscalls

io_uring (multishot):
  1. io_uring_submit_and_wait() — already submitted   [syscall]
  2. CQE arrives with new_conn_fd
  Total: 0 additional syscalls (batched with other work)
```

### Reading from a socket then writing to it

```
epoll:
  1. epoll_wait()     [syscall]
  2. read(conn_fd)    [syscall]
  3. epoll_ctl(MOD)   [syscall]  — switch to EPOLLOUT
  4. epoll_wait()     [syscall]
  5. write(conn_fd)   [syscall]
  Total: 5 syscalls

io_uring:
  1. submit recv SQE → submit_and_wait  [1 syscall, batched]
  2. CQE: recv done
  3. submit send SQE → submit_and_wait  [1 syscall, batched]
  4. CQE: send done
  Total: 2 syscalls (and these batch with other work)
```

---

## 5.10 — When NOT to Use io_uring

- **Security concerns**: Google banned it internally, Docker blocks it by default
- **Kernel version**: needs Linux 5.1+ (basic), 5.19+ (multishot accept)
- **Complexity**: significantly harder to debug than epoll
- **Low concurrency**: at 10 connections, the syscall savings are negligible
- **Portability**: Linux only (no macOS, no BSD, no Windows)

---

## Exercises 📝

### Exercise 1: Visualize the ring

Draw the state of the SQ and CQ at each step for this sequence:
1. `io_uring_queue_init(4, ...)` — ring with 4 slots
2. Submit: accept, recv, recv
3. Kernel completes: accept (conn_fd=5)
4. You harvest 1 CQE
5. Submit: send
6. Kernel completes: recv (32 bytes), send (32 bytes), recv (0 = EOF)
7. You harvest 3 CQEs

### Exercise 2: Count the syscalls

For serving a single 48 KB file (3 chunks of 16 KB):
- How many syscalls does the **sync** server make? (accept, read request, open, read×3 + write×4, close×2)
- How many does **epoll** make? (epoll_wait×?, accept, epoll_ctl, read, epoll_ctl, ...)
- How many does **io_uring** make? (submit_and_wait calls only)

### Exercise 3: Read the man page

```bash
man io_uring          # overview (if installed)
# Or online: https://man7.org/linux/man-pages/man7/io_uring.7.html
```

Focus on: "Submission Queue Polling" (SQPOLL) — a mode where the kernel polls the SQ without needing submit syscalls at all. We don't use it, but it's the ultimate zero-syscall mode.

### Exercise 4: Think about error handling

What happens if `malloc()` fails in `sqe_with_cb()`? What happens if `io_uring_get_sqe()` returns NULL even after a submit? How would you make the server more robust?

---

## Checkpoint ✅

You should now understand:

- [x] Completion-based I/O: you submit work, kernel does it, you get results
- [x] SQ (submission) and CQ (completion) ring buffers
- [x] SQE lifecycle: get → prep → set_data → submit → harvest CQE
- [x] Multishot: one SQE, many CQEs, `F_MORE` flag
- [x] User data: attach callbacks to SQEs, dispatch on CQEs
- [x] Ring overflow: `io_uring_get_sqe()` returns NULL when full
- [x] `cqe->res` mirrors the equivalent syscall return value
- [x] Why io_uring needs fewer syscalls than epoll

**Next → [Module 6: The io_uring Server](06-iouring-server.md)**
