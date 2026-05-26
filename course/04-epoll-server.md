# Module 4: The epoll Server — `epoll.c`

Now we build a full HTTP file server using epoll. One thread, many connections, event-driven. This is the architecture that powers Nginx, Redis, and Node.js.

**File**: `epoll.c`
**Concepts**: event loop, state machine per connection, EPOLLIN ↔ EPOLLOUT switching

---

## 4.1 — Architecture Overview

```
                    ┌─────────────────────────────────┐
                    │           main()                 │
                    │  listen_socket → O_NONBLOCK      │
                    │  epoll_create1()                  │
                    │  epoll_ctl(ADD, listen_fd)        │
                    │                                   │
                    │  for (;;)                         │
                    │    epoll_step(listen_fd)          │
                    └─────────────────────────────────┘
                                  │
                    ┌─────────────▼─────────────────────┐
                    │        epoll_step()                │
                    │                                    │
                    │  epoll_wait() ← blocks until ready │
                    │  for each event:                   │
                    │    ┌─ data.ptr == NULL?             │
                    │    │  YES → accept() in loop       │
                    │    │        register new conn       │
                    │    │  NO  → EPOLLIN?               │
                    │    │        → on_readable(conn)     │
                    │    │        EPOLLOUT?               │
                    │    │        → on_writable(conn)     │
                    │    │        else → conn_close()     │
                    └────────────────────────────────────┘
```

### The state machine per connection

```
  ┌─────────┐   headers    ┌───────────────┐   all data   ┌───────┐
  │READING  │──complete───→│   WRITING     │───sent──────→│ CLOSE │
  │(EPOLLIN)│              │  (EPOLLOUT)   │              │       │
  └─────────┘              └───────────────┘              └───────┘
       │                         │
    error/EOF                 error/EOF
       │                         │
       └────────→ CLOSE ←────────┘
```

Each connection is in one of two states:
1. **Reading** (watched for EPOLLIN) — accumulating request headers
2. **Writing** (watched for EPOLLOUT) — sending headers + file body

---

## 4.2 — The `conn` Structure

```c
struct conn {
  int conn_fd;         // socket fd for this client
  int file_fd;         // fd of the file being served (-1 initially)

  char req[MAX_REQ_BUF];   // request accumulation buffer (4 KB)
  size_t req_offset;        // how many bytes we've read so far

  char out[IO_BUF];        // output buffer for headers + file chunks (16 KB)
  size_t out_offset, out_len;  // current position and total length in out[]
  int file_eof;             // 1 if file is done (or was 404)
};
```

Unlike the sync server where each thread has its own stack, here **all state lives in a heap-allocated struct**. This is the fundamental trade-off: threads give you implicit state (stack); event-driven requires explicit state.

### Comparison

| | Sync (threads) | epoll (event-driven) |
|---|---|---|
| State storage | Thread stack (implicit) | `struct conn` on heap (explicit) |
| Context switch | OS scheduler | Your event loop |
| Resumption | OS resumes your `read()` call | You check `req_offset` and resume manually |

---

## 4.3 — `main()` — Setting Up

```c
int main(int argc, char **argv) {
  uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
  int socket_fd = listen_socket(port);

  // Make listen socket non-blocking
  int sfl = fcntl(socket_fd, F_GETFL, 0);
  fcntl(socket_fd, F_SETFL, sfl | O_NONBLOCK);

  // Create epoll instance
  epoll_fd = epoll_create1(0);

  // Tell epoll to watch the listen socket for incoming connections
  struct epoll_event lev = {
    .events = EPOLLIN,
    .data.ptr = NULL,    // NULL = this is the listen socket
  };
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, socket_fd, &lev);

  for (;;)
    epoll_step(socket_fd);
}
```

### The `data.ptr = NULL` convention

We need to distinguish "this event is for the listen socket" from "this event is for a client connection." Since every client connection has a `struct conn*` in `data.ptr`, we use `NULL` to mean "this is the listen socket."

---

## 4.4 — `epoll_step()` — The Event Loop

```c
static void epoll_step(int socket_fd) {
  struct epoll_event evs[64];
  int n = epoll_wait(epoll_fd, evs, 64, -1);   // -1 = wait forever
  for (int i = 0; i < n; i++) {
    if (evs[i].data.ptr == NULL) {
      // === Listen socket: accept new connections ===
      for (;;) {
        int conn_fd = accept(socket_fd, NULL, NULL);
        if (conn_fd < 0) break;  // EAGAIN = no more pending

        // Make connection non-blocking
        int cfl = fcntl(conn_fd, F_GETFL, 0);
        fcntl(conn_fd, F_SETFL, cfl | O_NONBLOCK);

        // Allocate per-connection state
        struct conn *c = calloc(1, sizeof(*c));
        c->conn_fd = conn_fd;
        c->file_fd = -1;

        // Watch for incoming data
        struct epoll_event ev = { .events = EPOLLIN, .data.ptr = c };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, conn_fd, &ev);
      }
      continue;
    }

    // === Client connection: handle read/write/error ===
    struct conn *c = evs[i].data.ptr;
    if (evs[i].events & EPOLLIN)
      on_readable(c);
    else if (evs[i].events & EPOLLOUT)
      on_writable(c);
    else
      conn_close(c);
  }
}
```

### Why accept in a loop?

The listen socket is non-blocking. If 5 clients connected simultaneously, we get one EPOLLIN event. We must loop `accept()` until it returns `-1` with `EAGAIN` to accept all of them.

### Why 64 events?

`epoll_wait` can return up to 64 events at once (our array size). If more are ready, we'll get them next iteration. 64 is a common practical choice — not too much stack, not too many iterations.

---

## 4.5 — `on_readable()` — Accumulating the Request

```c
static void on_readable(struct conn *c) {
  while (c->req_offset < sizeof(c->req)) {
    ssize_t r = read(c->conn_fd, c->req + c->req_offset,
                     sizeof(c->req) - c->req_offset);
    if (r == 0) { conn_close(c); return; }          // client disconnected
    if (r < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;                                       // no more data now — wait
      conn_close(c); return;                          // real error
    }
    c->req_offset += (size_t)r;
    if (memmem(c->req, c->req_offset, "\r\n\r\n", 4)) {
      start_response(c);                              // got all headers!
      return;
    }
  }
  conn_close(c);  // request too large
}
```

### Contrast with sync server

| Sync `parse_request()` | epoll `on_readable()` |
|---|---|
| One blocking `read()` call returns when data arrives | Multiple non-blocking `read()` calls, each returns immediately |
| Offset lives on the thread's stack | Offset lives in `c->req_offset` on the heap |
| Blocks the thread while waiting | Returns to event loop (serving other connections) |

---

## 4.6 — `start_response()` — Switching from Read to Write

```c
static void start_response(struct conn *c) {
  char path[1024];
  int rc = parse_http_get(c->req, c->req_offset, path, sizeof(path));

  if (rc < 0) {
    c->out_len = build_404(c->out, sizeof(c->out));
    c->out_offset = 0;
    c->file_eof = 1;
  } else {
    char full[2048];
    snprintf(full, sizeof(full), "%s%s", DOCROOT, path);
    c->file_fd = open(full, O_RDONLY);      // ← BLOCKING disk I/O
    if (c->file_fd < 0) {
      c->out_len = build_404(c->out, sizeof(c->out));
      c->out_offset = 0;
      c->file_eof = 1;
    } else {
      c->out_len = build_ok_headers(c->out, sizeof(c->out), mime_for(path));
      c->out_offset = 0;
    }
  }

  // KEY: switch from watching reads to watching writes
  struct epoll_event ev = { .events = EPOLLOUT, .data.ptr = c };
  epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c->conn_fd, &ev);
}
```

### The EPOLLIN → EPOLLOUT switch

This is a critical design pattern:
1. **Connection starts** → registered with `EPOLLIN` (we want to read the request)
2. **Request complete** → switch to `EPOLLOUT` via `EPOLL_CTL_MOD` (we want to write the response)

We don't write immediately because the socket might not be ready for writing. By switching to `EPOLLOUT`, epoll will notify us when the socket's send buffer has space.

---

## 4.7 — `on_writable()` — Sending the Response

```c
static void on_writable(struct conn *c) {
  for (;;) {
    // If we've sent everything in the buffer...
    if (c->out_offset >= c->out_len) {
      if (c->file_eof) {
        conn_close(c);    // all done!
        return;
      }

      // Read next chunk from file (BLOCKING!)
      ssize_t r = read(c->file_fd, c->out, sizeof(c->out));
      if (r <= 0) { conn_close(c); return; }

      c->out_offset = 0;
      c->out_len = (size_t)r;
    }

    // Write as much as the socket will accept
    ssize_t w = write(c->conn_fd, c->out + c->out_offset,
                      c->out_len - c->out_offset);
    if (w < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;           // socket buffer full — wait for next EPOLLOUT
      conn_close(c); return;
    }
    c->out_offset += (size_t)w;
  }
}
```

### The dual-purpose `out[]` buffer

The `out[]` buffer is reused for both headers and file chunks:
1. First, headers are written into `out[]` by `start_response()`
2. After headers are sent, file data is read into `out[]` chunk by chunk
3. Each chunk is written to the socket, possibly in multiple partial writes

### Where epoll can't help

Notice `read(c->file_fd, ...)` — this is a **blocking disk read** inside our event loop. If the file is large or the disk is slow, this blocks all other connections. This is epoll's fundamental limitation for file serving.

---

## 4.8 — `conn_close()` — Cleanup

```c
static void conn_close(struct conn *c) {
  epoll_ctl(epoll_fd, EPOLL_CTL_DEL, c->conn_fd, NULL);  // stop watching
  close(c->conn_fd);
  if (c->file_fd >= 0)
    close(c->file_fd);
  free(c);
}
```

Three things: remove from epoll, close fds, free memory. Order matters — remove from epoll first so no events fire for a freed struct.

---

## 4.9 — Complete Data Flow

```
Client                        epoll Server (single thread)
──────                        ────────────────────────────
connect() ────────────────→   epoll_wait returns EPOLLIN on listen_fd
                              accept() → conn_fd
                              epoll_ctl(ADD, conn_fd, EPOLLIN)

GET /common.h...\r\n\r\n ──→ epoll_wait returns EPOLLIN on conn_fd
                              on_readable():
                                read(conn_fd) → accumulate in c->req
                                found \r\n\r\n → start_response()
                                  parse, open file
                                  build headers into c->out
                                  epoll_ctl(MOD, conn_fd, EPOLLOUT)

                         ←── epoll_wait returns EPOLLOUT on conn_fd
                              on_writable():
                                write(conn_fd, c->out) → send headers
                                read(file_fd, c->out)  → load chunk
                                write(conn_fd, c->out) → send chunk
                                ...repeat...
                                file EOF → conn_close()
```

---

## Hands-On Exercises 📝

### Exercise 1: Build and test

```bash
make epoll_file_server
./epoll_file_server 8080 &
curl -v localhost:8080/common.h
curl -v localhost:8080/nonexistent
kill %1
```

### Exercise 2: Observe single-threaded nature

```bash
./epoll_file_server 8080 &
ls /proc/$(pgrep epoll_file)/task/ | wc -l
# Should show 1 — just one thread
```

### Exercise 3: Benchmark and compare with sync

```bash
./epoll_file_server 8080 &
ab -n 5000 -c 200 http://localhost:8080/common.h
kill %1

./sync_file_server 8080 &
ab -n 5000 -c 200 http://localhost:8080/common.h
kill %1
```

Compare "Requests per second." epoll should handle higher concurrency better.

### Exercise 4: Trace events with strace

```bash
./epoll_file_server 8080 &
strace -p $(pgrep epoll_file) -e trace=epoll_wait,read,write,accept4 2>&1 | head -80 &
curl localhost:8080/common.h
```

Notice the pattern: `epoll_wait` → `accept4` → `epoll_wait` → `read` (socket) → `read` (file) → `write` (socket) → ...

### Exercise 5: Add logging

Add `fprintf(stderr, ...)` calls to each function (`on_readable`, `start_response`, `on_writable`, `conn_close`) to trace the lifecycle of a single request.

---

## Checkpoint ✅

You should now understand:

- [x] The event loop pattern: `epoll_wait` → dispatch → repeat
- [x] How state is maintained in `struct conn` instead of thread stacks
- [x] The `EPOLLIN → EPOLLOUT` switch when transitioning from read to write
- [x] Why `data.ptr = NULL` distinguishes the listen socket from connections
- [x] The accept loop pattern for non-blocking listen sockets
- [x] How partial non-blocking writes work with `EAGAIN`
- [x] **Limitation**: file reads still block the event loop

**Next → [Module 5: Understanding io_uring](05-iouring-concepts.md)**
