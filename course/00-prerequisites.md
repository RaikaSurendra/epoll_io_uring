# Module 0: Prerequisites & Environment Setup

## What you need to know before starting

This course assumes basic familiarity with:
- C programming (pointers, structs, memory allocation)
- The terminal / command line
- What a web server does at a high level

If any of the below concepts are unfamiliar, skim the linked resources first.

---

## 0.1 — The Unix "Everything is a File" Model

In Unix/Linux, almost everything is represented as a **file descriptor (fd)** — an integer that refers to an open resource:

| Resource | Example fd operations |
|----------|----------------------|
| Regular file on disk | `open()`, `read()`, `write()`, `close()` |
| Network socket | `socket()`, `read()`/`recv()`, `write()`/`send()`, `close()` |
| Pipe | `pipe()`, `read()`, `write()` |
| Terminal | stdin=0, stdout=1, stderr=2 |

**Key insight**: because sockets and files share the same `read()`/`write()` interface, we can write generic I/O code — but the *behavior* differs (blocking semantics, what "ready" means, etc.). This difference is the core of this entire course.

---

## 0.2 — How TCP Connections Work (Simplified)

```
Server                              Client
──────                              ──────
socket()    → creates fd
bind()      → assigns port
listen()    → marks fd as passive
                                    connect() → initiates handshake
accept()    → returns NEW fd        ← 3-way handshake completes
read()/recv()  ←──── data ────      write()/send()
write()/send() ──── data ────→      read()/recv()
close()                             close()
```

**Important**: `accept()` returns a *new* fd for each connection. The original "listen" fd stays open to accept more.

---

## 0.3 — HTTP/1.1 in 30 Seconds

HTTP is a text protocol over TCP. A minimal request/response:

```
→  GET /index.html HTTP/1.1\r\n
→  Host: localhost\r\n
→  \r\n                          ← empty line = end of headers

←  HTTP/1.1 200 OK\r\n
←  Content-Type: text/html\r\n
←  Connection: close\r\n
←  \r\n                          ← empty line = end of headers
←  <html>...</html>              ← body (the file contents)
```

Our servers only handle `GET`. The `\r\n\r\n` (CRLF CRLF) marks the end of request headers — that's what we scan for.

---

## 0.4 — Blocking vs Non-Blocking I/O

### Blocking (default)
```c
ssize_t n = read(fd, buf, sizeof(buf));
// Thread is SUSPENDED here until data arrives or error
```

### Non-blocking
```c
fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
ssize_t n = read(fd, buf, sizeof(buf));
// Returns immediately:
//   n > 0  → got data
//   n == 0 → connection closed (EOF)
//   n < 0 && errno == EAGAIN → no data available right now, try later
```

**Blocking** is simpler but ties up the thread. **Non-blocking** requires an event loop to know *when* to retry.

---

## 0.5 — Environment Setup

### Option A: Docker (recommended for macOS)

```bash
cd /path/to/epoll_iouring
docker build -t fileserver .
docker run --rm -it -p 8080:8080 -v $(pwd):/app fileserver bash
```

The `-v` flag mounts your source so edits on the host appear inside the container.

### Option B: Native Linux

```bash
sudo apt-get update -y
sudo apt-get install -y clang liburing-dev curl make
```

### Verify

```bash
make all
./sync_file_server &
curl localhost:8080/common.h   # should print the file contents
kill %1
```

---

## 0.6 — Key System Calls Reference Card

| Syscall | Header | What it does |
|---------|--------|-------------|
| `socket()` | `sys/socket.h` | Create a communication endpoint |
| `bind()` | `sys/socket.h` | Assign address to socket |
| `listen()` | `sys/socket.h` | Mark socket as passive (accepting) |
| `accept()` | `sys/socket.h` | Accept a connection, return new fd |
| `read()` / `recv()` | `unistd.h` / `sys/socket.h` | Read bytes from fd |
| `write()` / `send()` | `unistd.h` / `sys/socket.h` | Write bytes to fd |
| `open()` | `fcntl.h` | Open a file, return fd |
| `close()` | `unistd.h` | Close any fd |
| `fcntl()` | `fcntl.h` | Manipulate fd flags (e.g., O_NONBLOCK) |
| `epoll_create1()` | `sys/epoll.h` | Create epoll instance |
| `epoll_ctl()` | `sys/epoll.h` | Add/modify/remove watched fds |
| `epoll_wait()` | `sys/epoll.h` | Wait for events on watched fds |
| `io_uring_queue_init()` | `liburing.h` | Create io_uring ring buffer |

---

## Checkpoint ✅

Before proceeding, make sure you can answer:

1. What is a file descriptor?
2. What does `accept()` return and why is it different from the listen fd?
3. How does a client signal "end of HTTP headers"?
4. What does `EAGAIN` mean when reading a non-blocking fd?
5. Does `make all` succeed inside your Docker container?

**Next → [Module 1: The Shared Foundation](01-shared-foundation.md)**
