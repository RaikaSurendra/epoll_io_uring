/*
 * epoll_check.c — Demonstrates that epoll cannot watch regular files
 *
 * epoll_ctl(EPOLL_CTL_ADD) returns EPERM for regular files and directories.
 * This is why epoll-based servers still need blocking (or threaded) disk I/O.
 *
 * Build:  clang epoll_check.c -o epoll_check
 * Run:    ./epoll_check
 */
#include <fcntl.h>
#include <stdio.h>
#include <sys/epoll.h>

int main(int argc, char **argv) {
  int file_fd = open("common.h", O_RDONLY);
  if (file_fd < 0)
    return 1;

  int epoll_fd = epoll_create1(0);
  if (epoll_fd < 0)
    return 2;

  struct epoll_event ev = { .events = EPOLLIN, .data.fd = file_fd };
  int rc = epoll_ctl(epoll_fd, EPOLL_CTL_ADD, file_fd, &ev);
  if (rc < 0) {
    printf("epoll add common.h failed\n");
    return 3;
  }

  printf("epoll add common.h ok\n");
  return 0;
}
