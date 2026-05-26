# Module 6: The io_uring Server — `uring.c`

The final implementation. One thread, no blocking, true async for both network AND disk. This module walks through the entire callback chain.

**File**: `uring.c`
**Concepts**: callback dispatch, multishot accept, chained async I/O

---

## 6.1 — Architecture Overview

```
                    ┌──────────────────────────────────────────────┐
                    │                 main()                        │
                    │  listen_socket()                              │
                    │  io_uring_queue_init(256)                     │
                    │  prep multishot_accept(on_accept)             │
                    │                                               │
                    │  for (;;)                                     │
                    │    io_uring_submit_and_wait(1)                │
                    │    for each CQE:                              │
                    │      ctx = cqe.user_data                     │
                    │      ctx->cb(ring, cqe, ctx->ud)  ← DISPATCH │
                    │      if !F_MORE: free(ctx)                   │
                    │    io_uring_cq_advance(count)                │
                    └──────────────────────────────────────────────┘
```

### The callback chain per connection

```
on_accept                                         Triggered by
    │                                             ─────────────
    │  allocate conn, schedule recv                multishot accept CQE
    ▼
on_recv ←──────────────┐                          recv CQE
    │                  │
    │ got \r\n\r\n?    │ no, more data needed
    │ YES              └── schedule another recv
    ▼
start_response                                    (called directly)
    │  parse request, open file
    │  build headers, schedule send
    ▼
on_write_headers ←─────┐                          send CQE
    │                   │
    │ all headers sent? │ no, partial write
    │ YES               └── schedule another send
    │
    │ file_eof? → on_close
    │ NO
    ▼
on_read_file ←─────────┐                          read CQE (from disk!)
    │                   │
    │ schedule send     │
    ▼                   │
on_write_file ──────────┘                          send CQE
    │
    │ all bytes sent? → schedule another read_file
    │ partial?        → schedule another send
    │ error?          → on_close

on_close                                           close CQE
    │  free conn
```

Every arrow is an **async operation** — the thread never blocks. This is the fundamental difference from epoll where `read(file_fd, ...)` blocks.

---

## 6.2 — The `conn` Structure

```c
struct conn {
  int conn_fd;          // socket fd
  int file_fd;          // file being served (-1 initially)

  char req[MAX_REQ_BUF];    // request accumulation (4 KB)
  size_t req_offset;

  char headers[512];         // response headers
  size_t headers_len, headers_offset;

  char buf[IO_BUF];         // file data buffer (16 KB)
  size_t buf_len, buf_offset;

  int file_eof;              // 1 if 404 or no file to send
};
```

### Difference from epoll's conn

The epoll server used a single `out[]` buffer for both headers and file data. The io_uring server uses **separate buffers** for headers (`headers[]`) and file data (`buf[]`). Why? Because io_uring operations are queued — we might still be sending headers when we want to start reading the file. Separate buffers avoid conflicts.

---

## 6.3 — `sqe_with_cb()` — The Submission Helper

```c
static struct io_uring_sqe *sqe_with_cb(struct io_uring *ring, ev_cb cb, void *ud) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
  if (!sqe) {
    io_uring_submit(ring);              // ring full → flush first
    sqe = io_uring_get_sqe(ring);
  }
  struct cb_ctx *ctx = malloc(sizeof(*ctx));
  ctx->cb = cb;
  ctx->ud = ud;
  ctx->ring = ring;
  io_uring_sqe_set_data(sqe, ctx);
  return sqe;
}
```

### What this does

1. Grab an empty SQE slot from the ring
2. If ring is full, flush pending SQEs to kernel and try again
3. Allocate a context with our callback and argument
4. Attach context as the SQE's user data
5. Return the SQE for the caller to fill in the operation

### Usage pattern

```c
// Every io_uring operation follows this pattern:
io_uring_prep_XXXX(sqe_with_cb(ring, MY_CALLBACK, my_data), ...args...);
//                  ^^^^^^^^^^^^                             ^^^^^^^^^^^
//                  get SQE + attach callback                operation-specific
```

The returned SQE is immediately filled by `io_uring_prep_*`. Clean and composable.

---

## 6.4 — `main()` — The Event Loop

```c
int main(int argc, char **argv) {
    uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
    listen_fd = listen_socket(port);

    struct io_uring ring;
    io_uring_queue_init(256, &ring, 0);         // 256-entry ring

    // Kick off: accept connections forever (multishot)
    io_uring_prep_multishot_accept(
        sqe_with_cb(&ring, on_accept, NULL),
        listen_fd, NULL, NULL, 0
    );

    for (;;) {
        io_uring_submit_and_wait(&ring, 1);     // submit + wait for ≥1 CQE

        struct io_uring_cqe *cqe;
        unsigned head, count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            struct cb_ctx *ctx = io_uring_cqe_get_data(cqe);
            ctx->cb(ctx->ring, cqe, ctx->ud);   // DISPATCH
            if (!(cqe->flags & IORING_CQE_F_MORE))
                free(ctx);                        // not multishot → free
            count++;
        }
        io_uring_cq_advance(&ring, count);       // mark CQEs as consumed
    }
}
```

### Step by step

| Step | What happens |
|------|-------------|
| `io_uring_queue_init(256, &ring, 0)` | Create ring with 256 SQ slots. CQ is 2× by default (512). |
| `io_uring_prep_multishot_accept(...)` | Queue the initial "keep accepting" request |
| `io_uring_submit_and_wait(&ring, 1)` | Push all pending SQEs to kernel, block until ≥1 CQE ready |
| `io_uring_for_each_cqe(...)` | Iterate all ready CQEs (there might be several) |
| `ctx->cb(...)` | Call the callback we attached when submitting |
| `!F_MORE → free(ctx)` | For normal (oneshot) ops, free the context. Multishot keeps it. |
| `io_uring_cq_advance(&ring, count)` | Tell kernel "I processed N CQEs, you can reuse those slots" |

### Contrast with epoll's main loop

```
epoll:                              io_uring:
─────                               ────────
epoll_wait() → events               submit_and_wait() → CQEs
for each event:                     for each CQE:
  if listen → accept                  dispatch via callback
  if EPOLLIN → on_readable            (the operation was already done!)
  if EPOLLOUT → on_writable
```

epoll tells you "something is ready — go do I/O." io_uring tells you "I did the I/O — here's the result."

---

## 6.5 — `on_accept()` — New Connections

```c
static void on_accept(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  (void)ud;

  // Re-arm multishot if it stopped
  if (!(cqe->flags & IORING_CQE_F_MORE))
    io_uring_prep_multishot_accept(sqe_with_cb(ring, on_accept, NULL),
                                   listen_fd, NULL, NULL, 0);

  if (cqe->res < 0) return;   // accept error — skip

  // New connection! cqe->res IS the new fd.
  struct conn *c = calloc(1, sizeof(*c));
  c->conn_fd = cqe->res;
  c->file_fd = -1;

  // Schedule: receive the HTTP request into c->req
  io_uring_prep_recv(sqe_with_cb(ring, on_recv, c),
                     c->conn_fd, c->req, sizeof(c->req), 0);
}
```

### Key points

- **`cqe->res`** = the new connection fd (like `accept()` return value)
- **Multishot re-arm**: if `F_MORE` is clear, kernel stopped accepting → submit a new multishot accept
- **No `O_NONBLOCK` needed**: io_uring handles the I/O itself, so blocking mode is fine
- **Immediate chaining**: we immediately schedule `recv` for the new connection

### Contrast with epoll

```
epoll on_accept:                    io_uring on_accept:
  accept() → conn_fd    [syscall]     cqe->res = conn_fd  [no syscall]
  fcntl(O_NONBLOCK)     [syscall]     (not needed)
  calloc conn                          calloc conn
  epoll_ctl(ADD)         [syscall]     prep_recv            [just fills SQE]
  Total: 3 syscalls                    Total: 0 syscalls
```

---

## 6.6 — `on_recv()` — Reading the Request

```c
static void on_recv(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->req_offset += (size_t)cqe->res;

  if (memmem(c->req, c->req_offset, "\r\n\r\n", 4))
    start_response(ring, c);
  else if (c->req_offset >= sizeof(c->req))
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
  else
    io_uring_prep_recv(sqe_with_cb(ring, on_recv, c),
                       c->conn_fd, c->req + c->req_offset,
                       sizeof(c->req) - c->req_offset, 0);
}
```

### What's different from epoll

With epoll, **you** call `read()`. With io_uring, the kernel already called `recv()` for you — the data is in `c->req` and `cqe->res` tells you how many bytes.

The logic is the same: accumulate bytes, check for `\r\n\r\n`, either proceed or schedule more recv.

### Note the buffer pointer arithmetic

```c
c->req + c->req_offset       // where to put new data (after existing data)
sizeof(c->req) - c->req_offset  // remaining space
```

Each recv appends to the buffer, advancing `req_offset`.

---

## 6.7 — `start_response()` — Parse and Begin Sending

```c
static void start_response(struct io_uring *ring, struct conn *c) {
  char path[1024];
  int rc = parse_http_get(c->req, c->req_offset, path, sizeof(path));

  if (rc < 0) {
    c->headers_len = build_404(c->headers, sizeof(c->headers));
    c->file_eof = 1;
    io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                       c->conn_fd, c->headers, c->headers_len, 0);
    return;
  }

  char full[2048];
  snprintf(full, sizeof(full), "%s%s", DOCROOT, path);
  c->file_fd = open(full, O_RDONLY);     // NOTE: blocking open()

  if (c->file_fd < 0) {
    c->headers_len = build_404(c->headers, sizeof(c->headers));
    c->file_eof = 1;
  } else {
    c->headers_len = build_ok_headers(c->headers, sizeof(c->headers), mime_for(path));
  }

  io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                     c->conn_fd, c->headers, c->headers_len, 0);
}
```

### The one blocking call

`open(full, O_RDONLY)` is still a blocking syscall. We could use `io_uring_prep_openat()` to make it async too, but the article keeps it simple. For most files, `open()` is fast (it's mostly metadata).

### What gets scheduled

After parsing, we schedule a `send` of the response headers. The actual file body will be sent later via the `on_write_headers → on_read_file → on_write_file` chain.

---

## 6.8 — `on_write_headers()` — Send Headers, Then Start File Pipeline

```c
static void on_write_headers(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->headers_offset += (size_t)cqe->res;

  if (c->headers_offset < c->headers_len) {
    // Partial send — send the rest
    io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                       c->conn_fd, c->headers + c->headers_offset,
                       c->headers_len - c->headers_offset, 0);
    return;
  }

  if (c->file_eof) {
    // 404 response — no body to send
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  // Headers fully sent — start reading the file
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}
```

### The transition point

Headers done → start the **read file → send data → read file → send data** loop. This is where io_uring shines — `io_uring_prep_read` on `c->file_fd` is truly async. The thread doesn't block.

---

## 6.9 — The File Pipeline: `on_read_file` ↔ `on_write_file`

```c
// File data arrived from disk
static void on_read_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {                    // EOF or error
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_len = (size_t)cqe->res;
  c->buf_offset = 0;
  // Schedule: send this chunk to the client
  io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                     c->conn_fd, c->buf, c->buf_len, 0);
}

// Chunk sent (or partially sent) to client
static void on_write_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_offset += (size_t)cqe->res;
  if (c->buf_offset < c->buf_len) {
    // Partial send — send the rest
    io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                       c->conn_fd, c->buf + c->buf_offset,
                       c->buf_len - c->buf_offset, 0);
    return;
  }

  // All sent — read next chunk from file
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}
```

### The ping-pong pattern

```
on_read_file:  disk → buf     then schedule send
on_write_file: buf → socket   then schedule read
               ↑                      │
               └──────────────────────┘
```

This loop continues until `on_read_file` gets `cqe->res <= 0` (EOF), at which point the connection is closed.

### Everything is async

Unlike epoll where `read(file_fd, ...)` blocks the event loop, here the kernel reads the file in the background. While this connection's file chunk is being read from disk, the server can process CQEs for **other** connections.

---

## 6.10 — `on_close()` — Cleanup

```c
static void on_close(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  (void)ring;
  (void)cqe;
  struct conn *c = ud;
  if (c->file_fd >= 0)
    close(c->file_fd);
  free(c);
}
```

Even `close()` goes through io_uring (via `io_uring_prep_close`). The callback does final cleanup — close the file fd (if open) and free the connection struct.

---

## 6.11 — Complete Data Flow for One Request

```
 Kernel (io_uring)              Main Loop                     State
 ──────────────────            ──────────                    ─────
 accept(listen_fd)=5   CQE →  on_accept(res=5)             new conn
                               prep_recv(fd=5, c->req)

 recv(fd=5)="GET..."   CQE →  on_recv(res=45)              c->req_offset=45
                               found \r\n\r\n
                               start_response()
                                 open("./common.h")=6
                                 build headers
                               prep_send(fd=5, headers)

 send(fd=5, headers)   CQE →  on_write_headers(res=75)     headers done
                               prep_read(fd=6, c->buf)

 read(fd=6, 16KB)      CQE →  on_read_file(res=2873)       file chunk
                               prep_send(fd=5, 2873 bytes)

 send(fd=5, 2873)      CQE →  on_write_file(res=2873)      chunk sent
                               prep_read(fd=6, c->buf)

 read(fd=6, 16KB)      CQE →  on_read_file(res=0)          EOF!
                               prep_close(fd=5)

 close(fd=5)           CQE →  on_close()                    free conn
```

Total syscalls from userspace: **just the `io_uring_submit_and_wait()` calls** — everything else happens inside the kernel.

---

## Hands-On Exercises 📝

### Exercise 1: Build and test

```bash
make uring_file_server
./uring_file_server 8080 &
curl -v localhost:8080/common.h
curl -v localhost:8080/nonexistent
kill %1
```

### Exercise 2: Benchmark all three

```bash
# Create a 1 MB test file
dd if=/dev/urandom of=testfile.bin bs=1M count=1

for server in sync_file_server epoll_file_server uring_file_server; do
  echo "=== $server ==="
  ./$server 8080 &
  sleep 0.3
  ab -n 2000 -c 100 http://localhost:8080/testfile.bin 2>&1 | grep "Requests per second"
  kill %1
  sleep 0.3
done
```

### Exercise 3: Trace io_uring syscalls

```bash
./uring_file_server 8080 &
strace -p $(pgrep uring_file) -e trace=io_uring_enter 2>&1 | head -20 &
curl localhost:8080/common.h
```

Notice how few syscalls there are compared to epoll's `strace` output.

### Exercise 4: Add request logging

In `on_recv`, after finding `\r\n\r\n` but before calling `start_response`, add:
```c
c->req[c->req_offset] = '\0';
fprintf(stderr, "Request:\n%s\n", c->req);
```

### Exercise 5: Make open() async

Replace the blocking `open(full, O_RDONLY)` in `start_response` with `io_uring_prep_openat`. You'll need a new callback `on_open_file` that receives the fd in `cqe->res` and then proceeds to build headers and schedule the send. This is a real refactoring challenge!

---

## Checkpoint ✅

You should now understand:

- [x] The callback-via-userdata dispatch pattern
- [x] How multishot accept works and when to re-arm
- [x] The `on_recv` accumulation loop (same logic as epoll, different mechanism)
- [x] The headers → read_file ↔ write_file pipeline
- [x] How partial sends are handled (re-schedule with offset)
- [x] Why disk reads are truly async with io_uring
- [x] The complete lifecycle of a single HTTP request through io_uring

**Next → [Module 7: Comparison, Benchmarking & What's Next](07-comparison-and-next.md)**
