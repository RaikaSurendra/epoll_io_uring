/*
 * epoll.c — Event-driven HTTP file server using epoll
 *
 * Single-threaded, non-blocking sockets. epoll notifies us when a socket
 * is ready for read or write. Disk I/O (read of file) is still blocking
 * because epoll cannot monitor regular files (returns EPERM).
 *
 * Key concepts:
 *   - epoll_create1()  → create an epoll instance
 *   - epoll_ctl()      → add/modify/remove fd watches
 *   - epoll_wait()     → block until events are ready
 *   - EPOLLIN/EPOLLOUT → read-ready vs write-ready
 *   - O_NONBLOCK       → non-blocking sockets so we never stall the loop
 *
 * Build:  clang epoll.c -o epoll_file_server
 * Run:    ./epoll_file_server [port]
 * Test:   curl http://localhost:8080/common.h
 */
#include "common.h"
#include <sys/epoll.h>

/* ── Per-connection state ── */
struct conn {
  int conn_fd;
  int file_fd;

  char req[MAX_REQ_BUF];
  size_t req_offset;

  char out[IO_BUF];
  size_t out_offset, out_len;
  int file_eof;
};

static int epoll_fd;

/* ── conn_close: remove from epoll, close fds, free memory ── */
static void conn_close(struct conn *c) {
  epoll_ctl(epoll_fd, EPOLL_CTL_DEL, c->conn_fd, NULL);
  close(c->conn_fd);
  if (c->file_fd >= 0)
    close(c->file_fd);

  free(c);
}

/* ── Forward declarations ── */
static void on_readable(struct conn *c);
static void on_writable(struct conn *c);

/* ── start_response: parse request, open file, switch to EPOLLOUT ── */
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
    c->file_fd = open(full, O_RDONLY);
    if (c->file_fd < 0) {
      c->out_len = build_404(c->out, sizeof(c->out));
      c->out_offset = 0;
      c->file_eof = 1;
    } else {
      c->out_len = build_ok_headers(c->out, sizeof(c->out), mime_for(path));
      c->out_offset = 0;
    }
  }
  struct epoll_event ev = { .events = EPOLLOUT, .data.ptr = c };
  epoll_ctl(epoll_fd, EPOLL_CTL_MOD, c->conn_fd, &ev);
}

/* ── on_readable: accumulate request bytes, kick off response at "\r\n\r\n" ── */
static void on_readable(struct conn *c) {
  while (c->req_offset < sizeof(c->req)) {
    ssize_t r = read(c->conn_fd, c->req + c->req_offset, sizeof(c->req) - c->req_offset);
    if (r == 0) {
      conn_close(c);
      return;
    }
    if (r < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;

      conn_close(c);
      return;
    }
    c->req_offset += (size_t)r;
    if (memmem(c->req, c->req_offset, "\r\n\r\n", 4)) {
      start_response(c);
      return;
    }
  }
  conn_close(c);
}

/*
 * on_writable: write pending data, then read next file chunk.
 *
 * Flow: headers → file chunks → close.
 * Disk read() is blocking — epoll can't help with regular files.
 */
static void on_writable(struct conn *c) {
  for (;;) {
    if (c->out_offset >= c->out_len) {
      if (c->file_eof) {
        conn_close(c);
        return;
      }

      ssize_t r = read(c->file_fd, c->out, sizeof(c->out));
      if (r <= 0) {
        conn_close(c);
        return;
      }

      c->out_offset = 0;
      c->out_len = (size_t)r;
    }
    ssize_t w = write(c->conn_fd, c->out + c->out_offset, c->out_len - c->out_offset);
    if (w < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;

      conn_close(c);
      return;
    }
    c->out_offset += (size_t)w;
  }
}

/*
 * epoll_step: wait for events, dispatch accept / read / write.
 *
 * - data.ptr == NULL  → this event is for the listen socket (accept)
 * - data.ptr != NULL  → this event is for a client connection
 */
static void epoll_step(int socket_fd) {
  struct epoll_event evs[64];
  int n = epoll_wait(epoll_fd, evs, 64, -1);
  for (int i = 0; i < n; i++) {
    if (evs[i].data.ptr == NULL) {
      // Event refers to socket. Accept any waiting connections.
      for (;;) {
        int conn_fd = accept(socket_fd, NULL, NULL);
        if (conn_fd < 0) {
          // Socket is non-blocking, so <0 means error or no more waiting connections.
          break;
        }

        int cfl = fcntl(conn_fd, F_GETFL, 0);
        fcntl(conn_fd, F_SETFL, cfl | O_NONBLOCK);
        struct conn *c = calloc(1, sizeof(*c));
        c->conn_fd = conn_fd;
        c->file_fd = -1;
        struct epoll_event ev = { .events = EPOLLIN, .data.ptr = c };
        epoll_ctl(epoll_fd, EPOLL_CTL_ADD, conn_fd, &ev);
      }
      continue;
    }

    // Event refers to a connection. Read from, write to, or close the connection.
    struct conn *c = evs[i].data.ptr;
    if (evs[i].events & EPOLLIN)
      on_readable(c);
    else if (evs[i].events & EPOLLOUT)
      on_writable(c);
    else
      conn_close(c);
  }
}

/* ── main: set up non-blocking listen socket, register with epoll, loop ── */
int main(int argc, char **argv) {
  uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
  int socket_fd = listen_socket(port);
  int sfl = fcntl(socket_fd, F_GETFL, 0);
  fcntl(socket_fd, F_SETFL, sfl | O_NONBLOCK);

  epoll_fd = epoll_create1(0);
  if (epoll_fd < 0) {
    perror("epoll_create1");
    return 1;
  }

  struct epoll_event lev = {
    .events = EPOLLIN,
    .data.ptr = NULL, // Our indication to ourselves this is the socket_fd not a conn_fd.
  };
  epoll_ctl(epoll_fd, EPOLL_CTL_ADD, socket_fd, &lev);
  fprintf(stderr, "epoll server on :%u\n", port);

  for (;;)
    epoll_step(socket_fd);
}
