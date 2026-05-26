# Module 3: Understanding epoll — Concepts & The Limitation Demo

Before diving into the epoll server, let's understand **what epoll is**, **why it exists**, and **what it cannot do**.

**Files**: `epoll_check.c`, `epoll.c` (we'll study `epoll.c` fully in Module 4)
**Concepts**: readiness notification, event-driven I/O, level vs edge triggering, epoll's file limitation

---

## 3.1 — The Problem epoll Solves

With the sync server, we need one thread per connection. What if we want one thread to handle *many* connections?

We can't just do this:
```c
// Broken: blocks on conn1, ignoring conn2
read(conn1, buf, sizeof(buf));
read(conn2, buf, sizeof(buf));
```

We need a way to ask: **"Which of these 1000 connections has data ready for me?"**

### The evolution of multiplexing on Linux

| API | Year | Limitations |
|-----|------|-------------|
| `select()` | 1983 (BSD) | Max 1024 fds, copies fd sets every call |
| `poll()` | 1986 (SVR3) | No fd limit, but scans all fds linearly |
| `epoll` | 2002 (Linux 2.5.44) | O(1) for readiness checks, kernel tracks state |

epoll is Linux's high-performance answer to the [C10K problem](https://en.wikipedia.org/wiki/C10k_problem) — handling 10,000+ concurrent connections.

---

## 3.2 — The epoll Mental Model

Think of epoll as a **notification service**:

```
You (programmer):  "Hey kernel, watch these 500 sockets for me."
Kernel:            "OK."
                   ... time passes ...
Kernel:            "Socket #42 and #187 are ready to read."
You:               read(42, ...)  read(187, ...)
You:               "Now also watch socket #501."
Kernel:            "OK."
```

### Three operations

```c
int epfd = epoll_create1(0);                      // Create the watcher
epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event);       // "Watch this fd"
epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &event);       // "Change what to watch for"
epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);         // "Stop watching this fd"
int n = epoll_wait(epfd, events, max_events, -1); // "Tell me what's ready"
```

### The `epoll_event` structure

```c
struct epoll_event {
  uint32_t events;    // EPOLLIN, EPOLLOUT, EPOLLERR, EPOLLHUP, ...
  epoll_data_t data;  // your context — a pointer, fd, or integer
};

typedef union epoll_data {
  void    *ptr;
  int      fd;
  uint32_t u32;
  uint64_t u64;
} epoll_data_t;
```

The `data` field is **your** data — epoll stores it and gives it back in completion events. This is how you know which connection an event belongs to.

---

## 3.3 — Readiness vs Completion

This is the **fundamental** distinction between epoll and io_uring:

| | epoll (readiness) | io_uring (completion) |
|---|---|---|
| **Notification says** | "fd is *ready* — go do I/O yourself" | "I/O is *done* — here's the result" |
| **Who does the I/O** | You (in userspace) | Kernel (on your behalf) |
| **Syscall pattern** | epoll_wait → read/write → epoll_wait | submit → wait → results arrive |

With epoll, when you get an EPOLLIN event for socket 42:
```c
// epoll said it's ready, so this read() should succeed immediately
ssize_t n = read(42, buf, sizeof(buf));
```

But "should succeed immediately" **only applies to sockets** — not disk files.

---

## 3.4 — The epoll File Limitation (epoll_check.c)

### The problem

```c
// This works:
epoll_ctl(epfd, EPOLL_CTL_ADD, socket_fd, &ev);   // ✓ sockets

// This FAILS with EPERM:
epoll_ctl(epfd, EPOLL_CTL_ADD, regular_file_fd, &ev);  // ✗ files
```

### Why?

epoll works by hooking into the kernel's "wait queue" mechanism for I/O. Regular files on disk don't have such a mechanism — when you `read()` a file, the kernel reads from the page cache or fetches from disk. There's no concept of "ready" for a disk file — it's always "ready" (the read just might take a while if the data isn't cached).

From the `epoll_ctl(2)` man page:
> **EPERM**: The target file fd does not support epoll. This error can occur if fd refers to, for example, a regular file or a directory.

### Proving it — `epoll_check.c`

```c
#include <fcntl.h>
#include <stdio.h>
#include <sys/epoll.h>

int main(int argc, char **argv) {
  int file_fd = open("common.h", O_RDONLY);
  if (file_fd < 0) return 1;

  int epoll_fd = epoll_create1(0);
  if (epoll_fd < 0) return 2;

  struct epoll_event ev = { .events = EPOLLIN, .data.fd = file_fd };
  int rc = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, file_fd, &ev);
  if (rc < 0) {
    printf("epoll add common.h failed\n");
    return 3;
  }

  printf("epoll add common.h ok\n");
  return 0;
}
```

### Run it

```bash
make epoll_check
./epoll_check
# Output: epoll add common.h failed
```

### What this means for our file server

In the epoll server, we can use epoll for **socket I/O** (accept, recv, send) but **disk I/O** (reading the file to serve) still blocks the event loop thread. For a true non-blocking solution with epoll, we'd need a **thread pool** for disk reads.

```
           epoll can help            epoll cannot help
           ─────────────            ──────────────────
           socket accept            file open()
           socket read/recv         file read()
           socket write/send        file stat()
```

---

## 3.5 — Level-Triggered vs Edge-Triggered

epoll supports two modes:

### Level-triggered (default)

"Keep telling me the fd is ready as long as there's data to read."

```c
// epoll_wait returns: fd 42 is readable
read(42, buf, 100);  // read some but not all
// Next epoll_wait STILL returns: fd 42 is readable (data remains)
```

### Edge-triggered (EPOLLET)

"Tell me ONCE when the fd *becomes* ready. Don't repeat."

```c
struct epoll_event ev = { .events = EPOLLIN | EPOLLET, ... };
// epoll_wait returns: fd 42 is readable
read(42, buf, 100);  // read some but not all
// Next epoll_wait will NOT report fd 42 again until NEW data arrives
// You must drain all data with a read loop until EAGAIN!
```

**Our server uses level-triggered** (the default) — simpler and safer. Edge-triggered is more efficient in theory but requires careful "drain until EAGAIN" loops.

---

## 3.6 — Non-Blocking Sockets

For epoll to work correctly, sockets must be **non-blocking**:

```c
int flags = fcntl(fd, F_GETFL, 0);      // get current flags
fcntl(fd, F_SETFL, flags | O_NONBLOCK); // add non-blocking flag
```

Why? Because even when epoll says a socket is "ready," the amount of data might be tiny. With blocking sockets, `read()` could still block waiting for more. With non-blocking sockets, `read()` returns `EAGAIN` when there's nothing more — letting us return to the event loop.

### The EAGAIN pattern

```c
ssize_t r = read(conn_fd, buf, sizeof(buf));
if (r < 0) {
  if (errno == EAGAIN || errno == EWOULDBLOCK)
    return;  // No data now — wait for next epoll event
  // Real error — close connection
}
```

`EAGAIN` and `EWOULDBLOCK` are the same on Linux but technically could differ on other systems. Check both.

---

## Exercises 📝

### Exercise 1: Run epoll_check

```bash
make epoll_check
./epoll_check
```
Verify it prints "epoll add common.h failed".

### Exercise 2: Check errno

Modify `epoll_check.c` to also print `perror("epoll_ctl")` after the failed `epoll_ctl()` call. You should see "Operation not permitted" (`EPERM`).

### Exercise 3: Try with a socket

Add this to `epoll_check.c` after the file test — create a socket and try adding it to epoll:
```c
int sock = socket(AF_INET, SOCK_STREAM, 0);
struct epoll_event ev2 = { .events = EPOLLIN, .data.fd = sock };
rc = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, sock, &ev2);
if (rc < 0) printf("epoll add socket failed\n");
else         printf("epoll add socket ok\n");
```
This should succeed — confirming epoll works for sockets but not files.

### Exercise 4: Think about it

If your epoll server needs to serve a 1 GB file, the `read(file_fd, ...)` call in the event loop will block for potentially hundreds of milliseconds. During that time, **no other connections can be served**. How would you fix this? (Hint: thread pool, or switch to io_uring.)

---

## Checkpoint ✅

You should now understand:

- [x] What problem epoll solves (multiplexing many fds in one thread)
- [x] The three epoll operations: create, ctl (add/mod/del), wait
- [x] **Readiness** notification: epoll tells you it's ready, you do the I/O
- [x] **epoll CANNOT watch regular files** — only sockets, pipes, etc.
- [x] Why sockets must be set to `O_NONBLOCK` for epoll
- [x] The `EAGAIN` pattern for non-blocking reads/writes
- [x] Level-triggered (default, simpler) vs edge-triggered (more efficient, harder)

**Next → [Module 4: The epoll Server](04-epoll-server.md)**
