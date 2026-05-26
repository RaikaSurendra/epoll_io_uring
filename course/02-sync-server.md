# Module 2: The Synchronous Server — `sync.c`

The simplest possible HTTP file server. One thread per connection, everything blocks. This is our **baseline** — easy to understand, and the benchmark against which we measure the more complex approaches.

**File**: `sync.c`
**Concepts**: threads, blocking I/O, partial writes, SIGPIPE

---

## 2.1 — Architecture Overview

```
                    ┌─────────────┐
                    │   main()    │
                    │ accept loop │
                    └──────┬──────┘
                           │ new connection
                    ┌──────▼──────┐
                    │  pthread    │
                    │  _create()  │
                    └──────┬──────┘
                           │
              ┌────────────▼────────────────┐
              │        serve(conn)           │
              │                              │
              │  1. parse_request(conn)      │ ← blocking read from socket
              │     └─ read() in loop        │
              │     └─ scan for \r\n\r\n     │
              │                              │
              │  2. send_response(conn,path) │
              │     └─ open(file)            │ ← blocking open
              │     └─ write headers         │ ← blocking write to socket
              │     └─ read file + write     │ ← blocking read from disk
              │        in loop               │   + blocking write to socket
              │                              │
              │  3. close(conn)              │
              └──────────────────────────────┘
```

Every step blocks. The thread just waits. Simple, but each connection consumes a thread.

---

## 2.2 — The `write_all()` Helper

```c
static int write_all(int fd, const void *buf, size_t towrite) {
  const char *p = buf;
  while (towrite) {
    ssize_t w = write(fd, p, towrite);
    if (w < 0) {
      if (errno == EINTR) continue;   // signal interrupted — just retry
      return -1;                       // real error
    }
    p += w;
    towrite -= (size_t)w;
  }
  return 0;
}
```

### Why do we need this?

**`write()` can do a partial write.** If you ask to write 1000 bytes, the kernel might only accept 600 (buffer full, etc.) and return `w = 600`. You must advance your pointer and write the remaining 400.

```
write(fd, buf, 1000)  → returns 600   (sent bytes 0–599)
write(fd, buf+600, 400) → returns 400 (sent bytes 600–999)
```

### The EINTR pattern

Signals (like a timer or child process event) can interrupt `write()` mid-call. When that happens, `write()` returns `-1` with `errno == EINTR`. It's not a real error — just retry.

You'll see this `EINTR` retry pattern everywhere in Unix network code.

---

## 2.3 — Reading the Request: `parse_request()`

```c
static int parse_request(int conn, char *path, size_t path_size) {
  char req_buf[MAX_REQ_BUF];     // 4 KB on the stack
  size_t offset = 0;

  while (offset < sizeof(req_buf)) {
    ssize_t r = read(conn, req_buf + offset, sizeof(req_buf) - offset);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;                   // connection error
    }
    if (r == 0) return -1;        // client closed connection
    offset += (size_t)r;
    if (offset >= 4 && memmem(req_buf, offset, "\r\n\r\n", 4))
      break;                       // found end of headers
  }

  if (parse_http_get(req_buf, offset, path, path_size) < 0)
    return -2;                     // malformed request
  return 0;
}
```

### Key insight: TCP is a byte stream

TCP does not deliver "messages." If the client sends:
```
GET /index.html HTTP/1.1\r\nHost: localhost\r\n\r\n
```
Your first `read()` might return just `"GET /in"`. The next might return `"dex.html HTTP/1.1\r\n..."`. You must **accumulate** bytes and scan for the `\r\n\r\n` delimiter.

### `memmem()` — finding a needle in a haystack

`memmem(haystack, haystack_len, needle, needle_len)` searches for a byte sequence inside another. We look for `"\r\n\r\n"` (4 bytes) to know we've received all headers.

### Return values

| Return | Meaning | Server action |
|--------|---------|---------------|
| `0` | Parsed successfully, `path` filled in | Send the file |
| `-1` | Connection died mid-read | Do nothing, close |
| `-2` | Got headers but they're malformed | Send 404 |

---

## 2.4 — Sending the Response: `send_response()`

```c
static void send_response(int conn, const char *path) {
  char headers[512];
  int file_fd = -1;
  if (path != NULL) {
    char full[2048];
    snprintf(full, sizeof(full), "%s%s", DOCROOT, path);
    file_fd = open(full, O_RDONLY);     // try to open the file
  }

  if (file_fd < 0) {                    // file not found or path=NULL
    int header_length = build_404(headers, sizeof(headers));
    write_all(conn, headers, header_length);
    return;
  }

  // File exists — send 200 + headers
  int header_length = build_ok_headers(headers, sizeof(headers), mime_for(path));
  if (write_all(conn, headers, header_length) < 0) {
    close(file_fd);
    return;
  }

  // Stream file body in 16 KB chunks
  char body_buf[IO_BUF];
  for (;;) {
    ssize_t r = read(file_fd, body_buf, sizeof(body_buf));
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0) break;                   // EOF — entire file sent
    if (write_all(conn, body_buf, r) < 0)
      break;                              // client disconnected
  }
  close(file_fd);
}
```

### The file-streaming loop

```
┌──────────────────────────────────────────┐
│                                          │
│  read(file) ──16KB──→ write_all(socket)  │
│       │                     │            │
│       │ r == 0 (EOF)        │ error      │
│       ▼                     ▼            │
│     done                  break          │
└──────────────────────────────────────────┘
```

We read the file in 16 KB chunks and write each chunk to the socket. We never load the entire file into memory — this works for files of any size.

### Path construction

```c
snprintf(full, sizeof(full), "%s%s", DOCROOT, path);
// DOCROOT = "./"
// path   = "/common.h"
// full   = ".//common.h"   ← double slash is fine, OS normalizes it
```

---

## 2.5 — Thread Management in `main()`

```c
int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);                           // 1

  uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
  int sfd = listen_socket(port);

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);  // 2

  for (;;) {
    int conn = accept(sfd, NULL, NULL);                // 3
    if (conn < 0) {
      if (errno == EINTR) continue;
      perror("accept"); break;
    }

    pthread_t tid;
    if (pthread_create(&tid, &attr, serve, (void *)(intptr_t)conn) != 0) {  // 4
      perror("pthread_create");
      close(conn);
    }
  }
  pthread_attr_destroy(&attr);
  return 0;
}
```

### Annotated

| # | What | Why |
|---|------|-----|
| 1 | `signal(SIGPIPE, SIG_IGN)` | When you write to a closed socket, the OS sends SIGPIPE (which kills the process by default). Ignoring it makes `write()` return `-1` with `errno=EPIPE` instead — much easier to handle. |
| 2 | `PTHREAD_CREATE_DETACHED` | Detached threads clean up after themselves. No need to `pthread_join()` — we don't care about the return value. |
| 3 | `accept(sfd, NULL, NULL)` | Blocks until a client connects. Returns a new fd for that connection. `NULL, NULL` means we don't care about the client's address. |
| 4 | `(void *)(intptr_t)conn` | Trick to pass an integer through a `void*` argument. `intptr_t` ensures the cast is safe on both 32-bit and 64-bit systems. |

### The `serve()` entry point

```c
static void *serve(void *arg) {
  int conn = (int)(intptr_t)arg;    // cast back to int
  char path[1024];
  int rc = parse_request(conn, path, sizeof(path));
  if (rc == 0)       send_response(conn, path);
  else if (rc == -1) {}                // connection died — nothing to do
  else if (rc == -2) send_response(conn, NULL);  // bad request → 404

  close(conn);
  return NULL;
}
```

---

## 2.6 — Data Flow Diagram

```
Client                          Server Thread
──────                          ─────────────
connect() ──────────────────→   accept() returns conn fd
                                pthread_create(serve, conn)

GET /common.h HTTP/1.1\r\n
Host: localhost\r\n
\r\n  ──────────────────────→   read() × N → parse_http_get()
                                open("./common.h")

                            ←── HTTP/1.1 200 OK\r\n
                                Content-Type: text/plain\r\n
                                Connection: close\r\n
                                \r\n

                            ←── [16 KB chunk 1]
                            ←── [16 KB chunk 2]
                            ←── [remaining bytes]

                            ←── close(conn)
```

---

## 2.7 — Limitations of This Model

### Problem 1: Thread-per-connection doesn't scale

| Connections | Threads | ~Memory (1 MB stack each) |
|-------------|---------|---------------------------|
| 100 | 100 | ~100 MB |
| 10,000 | 10,000 | ~10 GB |
| 100,000 | N/A | system limit hit |

### Problem 2: Context switching overhead

When the OS has thousands of threads, it spends significant time switching between them (saving/restoring registers, TLB flushes, cache invalidation).

### Problem 3: No I/O batching

Each `read()` and `write()` is a separate syscall — a context switch into and out of kernel mode. At high request rates, syscall overhead adds up.

### When sync IS fine

- Internal tools, dev servers, low-traffic APIs
- When simplicity matters more than throughput
- When you need threads anyway for CPU-bound work

---

## Hands-On Exercises 📝

### Exercise 1: Build and test
```bash
make sync_file_server
./sync_file_server 8080 &
curl -v localhost:8080/common.h     # -v shows request/response headers
curl -v localhost:8080/nonexistent  # should get 404
kill %1
```

### Exercise 2: Observe threads
```bash
./sync_file_server 8080 &
# In another terminal, keep a connection open:
curl --no-buffer localhost:8080/common.h &
# Check thread count:
ls /proc/$(pgrep sync_file)/task/ | wc -l
```

### Exercise 3: Stress test
```bash
# Install ab (Apache Bench):
apt-get install -y apache2-utils
./sync_file_server 8080 &
# 1000 requests, 100 concurrent:
ab -n 1000 -c 100 http://localhost:8080/common.h
kill %1
```
Note the "Requests per second" and "Time per request" — we'll compare with epoll and io_uring later.

### Exercise 4: Trace syscalls
```bash
./sync_file_server 8080 &
strace -f -p $(pgrep sync_file) -e trace=read,write,accept4,open 2>&1 | head -50 &
curl localhost:8080/common.h
```
Count how many syscalls one request generates.

---

## Checkpoint ✅

You should now understand:

- [x] Why `write_all()` loops — partial writes are normal
- [x] Why we ignore `SIGPIPE`
- [x] Why we scan for `\r\n\r\n` in a read loop (TCP is a byte stream)
- [x] How threads are created per-connection and why they're detached
- [x] The `(void*)(intptr_t)` cast pattern for passing ints to threads
- [x] Why this model doesn't scale to thousands of connections

**Next → [Module 3: Understanding epoll](03-epoll-concepts.md)**
