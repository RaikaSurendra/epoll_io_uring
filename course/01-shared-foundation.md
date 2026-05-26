# Module 1: The Shared Foundation — `common.h`

All three servers share the same plumbing. Before writing any server logic, we build four reusable utilities. This module walks through each one line by line.

**File**: `common.h`
**Concepts**: TCP sockets, HTTP parsing, MIME types, header formatting

---

## 1.1 — Creating a Listening Socket: `listen_socket()`

### The Code

```c
static inline int listen_socket(uint16_t port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);          // 1
  if (fd < 0) { perror("socket"); exit(1); }

  int yes = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));  // 2

  struct sockaddr_in addr = {0};                      // 3
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);          // 4
  addr.sin_port = htons(port);                        // 5

  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {   // 6
    perror("bind"); exit(1);
  }
  if (listen(fd, 128) < 0) { perror("listen"); exit(1); }       // 7
  return fd;
}
```

### Line-by-Line

| # | What | Why |
|---|------|-----|
| 1 | `socket(AF_INET, SOCK_STREAM, 0)` | Create a TCP (stream) socket for IPv4 |
| 2 | `SO_REUSEADDR` | Allow rebinding to the same port immediately after restart (avoids "Address already in use") |
| 3 | `{0}` zero-initializer | Ensures all fields start at 0 — defensive programming |
| 4 | `htonl(INADDR_ANY)` | Listen on all network interfaces. `htonl` = host-to-network-long (endianness conversion) |
| 5 | `htons(port)` | Convert port to network byte order. `htons` = host-to-network-short |
| 6 | `bind()` | Associate the socket with our address + port |
| 7 | `listen(fd, 128)` | Mark as passive, allow up to 128 pending connections in the backlog queue |

### Mental Model

```
socket() → bind(port) → listen(backlog) → [ready for accept()]
   │           │              │
   fd        address       passive mode
```

### Experiment 🔬

```bash
# Run the sync server, then in another terminal:
ss -tlnp | grep 8080     # shows the listening socket
cat /proc/$(pgrep sync)/fd/  # see all open file descriptors
```

---

## 1.2 — Parsing HTTP GET Requests: `parse_http_get()`

### The Code

```c
static inline int parse_http_get(const char *req, size_t len, char *out, size_t n) {
  if (len < 5 || strncmp(req, "GET ", 4) != 0) return -1;  // 1

  const char *p = req + 4;                                    // 2
  const char *sp = memchr(p, ' ', len - 4);                   // 3
  if (!sp) return -1;

  size_t plen = (size_t)(sp - p);                             // 4
  if (plen == 0 || plen >= n) return -1;
  if (p[0] != '/') return -1;                                 // 5

  memcpy(out, p, plen);                                       // 6
  out[plen] = 0;

  if (plen == 1) {                                            // 7
    if (n < sizeof("/index.html")) return -1;
    memcpy(out, "/index.html", sizeof("/index.html"));
  }
  return 0;
}
```

### Line-by-Line

| # | What | Why |
|---|------|-----|
| 1 | Check minimum length + "GET " prefix | Reject anything that isn't a GET request |
| 2 | `p = req + 4` | Skip past "GET " to the start of the path |
| 3 | `memchr(p, ' ', ...)` | Find the space after the path (before "HTTP/1.1") |
| 4 | `sp - p` | Pointer arithmetic = length of the path string |
| 5 | `p[0] != '/'` | Paths must start with `/` — basic validation |
| 6 | `memcpy` + null terminate | Copy path into caller's buffer |
| 7 | Path is just `"/"` | Default to `/index.html` |

### What it parses

```
"GET /common.h HTTP/1.1\r\nHost: ...\r\n\r\n"
     ^^^^^^^^^ 
     this part → out = "/common.h"
```

### Edge cases NOT handled (intentionally)

- Query strings (`/page?id=5`)
- URL decoding (`%20` → space)
- Path traversal (`/../../../etc/passwd`) — **security risk in production!**
- POST, PUT, DELETE, etc.

---

## 1.3 — MIME Type Mapping: `mime_for()`

```c
static inline const char *mime_for(const char *path) {
  const char *dot = strrchr(path, '.');   // find LAST dot
  if (!dot) return "application/octet-stream";
  if (!strncmp(dot, ".html", sizeof(".html"))) return "text/html";
  if (!strncmp(dot, ".css",  sizeof(".css")))  return "text/css";
  // ... more extensions ...
  return "application/octet-stream";       // fallback
}
```

### Why this matters

Browsers use the `Content-Type` header to decide how to render a response:
- `text/html` → render as web page
- `text/plain` → show as text
- `application/octet-stream` → offer download

`strrchr` finds the **last** dot, so `archive.tar.gz` → `.gz`, not `.tar`.

---

## 1.4 — Building HTTP Responses

### Success (200 OK)

```c
static inline int build_ok_headers(char *buf, size_t n, const char *mime) {
  return snprintf(buf, n,
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: %s\r\n"
    "Connection: close\r\n"
    "\r\n", mime);
}
```

### Not Found (404)

```c
static inline int build_404(char *buf, size_t n) {
  return snprintf(buf, n,
    "HTTP/1.1 404 Not Found\r\n"
    "Content-Type: text/plain\r\n"
    "Connection: close\r\n"
    "\r\n"
    "404 Not Found\n");
}
```

### Key details

- **`Connection: close`** — tells the client we'll close after sending. Simplifies our server (no keep-alive handling).
- **`\r\n\r\n`** at the end — marks the boundary between headers and body.
- **`snprintf` returns** the number of bytes written — we use this as the header length to know how much to send.
- The 404 response **includes a body** ("404 Not Found\n") in the same buffer as headers.

---

## 1.5 — Constants

```c
#define DOCROOT    "./"      // serve files from current directory
#define MAX_REQ_BUF  4096    // max HTTP request header size (4 KB)
#define IO_BUF     16384     // file read/write buffer (16 KB)
```

- **DOCROOT**: the server serves files relative to where it's launched
- **MAX_REQ_BUF**: most HTTP requests have headers well under 4 KB
- **IO_BUF**: 16 KB is a sweet spot — large enough for efficiency, small enough per connection

---

## Exercises 📝

1. **Add a MIME type**: Add support for `.svg` files (`image/svg+xml`). Create a test `.svg` file and verify the correct Content-Type header:
   ```bash
   curl -I localhost:8080/test.svg   # -I shows headers only
   ```

2. **Trace the parse**: For the request `"GET /www/hello.txt HTTP/1.1\r\nHost: localhost\r\n\r\n"`, manually trace through `parse_http_get` and write down the value of every variable at each step.

3. **Buffer overflow thinking**: What happens if someone sends a path longer than 1024 bytes? Trace through the code and find where it's caught.

4. **Security exercise**: Why is serving `DOCROOT = "./"` with no path validation dangerous? What request could an attacker send to read `/etc/passwd`?

---

## Checkpoint ✅

You should now understand:

- [x] How a TCP server socket is created and prepared
- [x] What `SO_REUSEADDR`, `htonl`, `htons` do
- [x] How we extract the file path from an HTTP GET request
- [x] Why `Connection: close` simplifies the server
- [x] What `snprintf` returns and why we care

**Next → [Module 2: The Synchronous Server](02-sync-server.md)**
