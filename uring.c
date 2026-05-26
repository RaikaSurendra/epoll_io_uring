/*
 * uring.c — HTTP file server using io_uring
 *
 * Unlike epoll, io_uring performs the I/O for us: we submit requests
 * (accept, recv, send, read, close) and receive completion events.
 * Works for both network sockets AND regular files on disk.
 *
 * Key concepts:
 *   - Submission Queue (SQ):  we push I/O requests here
 *   - Completion Queue (CQ):  kernel pushes results here
 *   - multishot accept:       one SQE yields many CQEs (one per connection)
 *   - callback-via-user-data: we attach a (cb, arg) pair to each SQE
 *   - ring buffer overflow:   io_uring_get_sqe() returns NULL when full
 *
 * Build:  clang uring.c -o uring_file_server -luring
 * Run:    ./uring_file_server [port]
 * Test:   curl http://localhost:8080/common.h
 */
#include "common.h"
#include <liburing.h>

/* ── Callback type for completion events ── */
typedef void (*ev_cb)(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);

/* ── Context attached to every SQE via user data ── */
struct cb_ctx {
  ev_cb cb;
  void *ud;
  struct io_uring *ring;
};

/* ── Per-connection state ── */
struct conn {
  int conn_fd;
  int file_fd;

  char req[MAX_REQ_BUF];
  size_t req_offset;

  char headers[512];
  size_t headers_len, headers_offset;

  char buf[IO_BUF];
  size_t buf_len, buf_offset;

  int file_eof;
};

static int listen_fd;

/* ── Forward declarations ── */
static struct io_uring_sqe *sqe_with_cb(struct io_uring *ring, ev_cb cb, void *ud);
static void on_write_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);
static void on_close(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);
static void on_read_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud);

/*
 * sqe_with_cb: grab an SQE, attach a callback context.
 *
 * If the ring is full, flush it first. The context is freed in main's
 * CQE-processing loop (unless F_MORE is set for multishot).
 */
static struct io_uring_sqe *sqe_with_cb(struct io_uring *ring, ev_cb cb, void *ud) {
  struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
  if (!sqe) {
    io_uring_submit(ring);
    sqe = io_uring_get_sqe(ring);
  }
  struct cb_ctx *ctx = malloc(sizeof(*ctx));
  ctx->cb = cb;
  ctx->ud = ud;
  ctx->ring = ring;
  io_uring_sqe_set_data(sqe, ctx);
  return sqe;
}

/* ── on_close: cleanup connection ── */
static void on_close(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  (void)ring;
  (void)cqe;
  struct conn *c = ud;
  if (c->file_fd >= 0)
    close(c->file_fd);

  free(c);
}

/*
 * on_write_file: send file data to client, read more when buffer exhausted.
 *
 * This is the tail of the pipeline: read_file → write_file → read_file → …
 */
static void on_write_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_offset += (size_t)cqe->res;
  if (c->buf_offset < c->buf_len) {
    io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                       c->conn_fd, c->buf + c->buf_offset,
                       c->buf_len - c->buf_offset, 0);
    return;
  }
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}

/* ── on_read_file: got file data, schedule send to client ── */
static void on_read_file(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->buf_len = (size_t)cqe->res;
  c->buf_offset = 0;
  io_uring_prep_send(sqe_with_cb(ring, on_write_file, c),
                     c->conn_fd, c->buf, c->buf_len, 0);
}

/*
 * on_write_headers: finish sending headers, then start reading file body.
 *
 * If headers aren't fully sent yet, schedule another send.
 * Once headers are done, if file_eof is set (404), close.
 * Otherwise start the read_file → write_file pipeline.
 */
static void on_write_headers(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  struct conn *c = ud;
  if (cqe->res <= 0) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }

  c->headers_offset += (size_t)cqe->res;
  if (c->headers_offset < c->headers_len) {
    io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                       c->conn_fd, c->headers + c->headers_offset,
                       c->headers_len - c->headers_offset, 0);
    return;
  }
  if (c->file_eof) {
    io_uring_prep_close(sqe_with_cb(ring, on_close, c), c->conn_fd);
    return;
  }
  io_uring_prep_read(sqe_with_cb(ring, on_read_file, c),
                     c->file_fd, c->buf, sizeof(c->buf), -1);
}

/* ── start_response: parse request, open file, schedule header send ── */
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
  c->file_fd = open(full, O_RDONLY);
  if (c->file_fd < 0) {
    c->headers_len = build_404(c->headers, sizeof(c->headers));
    c->file_eof = 1;
  } else {
    c->headers_len = build_ok_headers(c->headers, sizeof(c->headers), mime_for(path));
  }
  io_uring_prep_send(sqe_with_cb(ring, on_write_headers, c),
                     c->conn_fd, c->headers, c->headers_len, 0);
}

/*
 * on_recv: accumulate request bytes, switch to response at "\r\n\r\n".
 *
 * io_uring already put the data into c->req for us;
 * cqe->res tells us how many bytes were received.
 */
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

/*
 * on_accept: new connection arrived (or multishot needs restart).
 *
 * Multishot accept produces one CQE per connection. If F_MORE is clear,
 * the multishot stopped and we re-arm it. cqe->res is the new conn fd.
 */
static void on_accept(struct io_uring *ring, struct io_uring_cqe *cqe, void *ud) {
  (void)ud;
  // Submit additional accept multishot if F_MORE is clear.
  if (!(cqe->flags & IORING_CQE_F_MORE))
    io_uring_prep_multishot_accept(sqe_with_cb(ring, on_accept, NULL),
                                   listen_fd, NULL, NULL, 0);

  if (cqe->res < 0)
    return;

  struct conn *c = calloc(1, sizeof(*c));
  c->conn_fd = cqe->res;
  c->file_fd = -1;
  io_uring_prep_recv(sqe_with_cb(ring, on_recv, c),
                     c->conn_fd, c->req, sizeof(c->req), 0);
}

/*
 * main: init ring, kick off multishot accept, loop over completions.
 *
 * The ring is initialized with 256 SQ entries. The main loop:
 *   1. submit pending SQEs and wait for at least 1 CQE
 *   2. iterate all ready CQEs, dispatch via callback
 *   3. free context unless F_MORE (multishot keeps firing)
 */
int main(int argc, char **argv) {
    uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 8080;
    listen_fd = listen_socket(port);

    struct io_uring ring;
    if (io_uring_queue_init(256, &ring, 0) < 0) {
        perror("queue_init");
        return 1;
    }
    fprintf(stderr, "uring server on :%u\n", port);

    io_uring_prep_multishot_accept(sqe_with_cb(&ring, on_accept, NULL),
                                   listen_fd, NULL, NULL, 0);
    for (;;) {
        io_uring_submit_and_wait(&ring, 1);

        struct io_uring_cqe *cqe;
        unsigned head, count = 0;
        io_uring_for_each_cqe(&ring, head, cqe) {
            struct cb_ctx *ctx = io_uring_cqe_get_data(cqe);
            ctx->cb(ctx->ring, cqe, ctx->ud);
            // F_MORE here implies multishot, so don't free the context.
            if (!(cqe->flags & IORING_CQE_F_MORE))
                free(ctx);
            count++;
        }
        io_uring_cq_advance(&ring, count);
    }
}
