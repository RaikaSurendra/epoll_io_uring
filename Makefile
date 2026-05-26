CC      = clang
CFLAGS  = -Wall -Wextra -O2 -g

all: sync_file_server epoll_check epoll_file_server uring_file_server

sync_file_server: sync.c common.h
	$(CC) $(CFLAGS) sync.c -o $@ -lpthread

epoll_check: epoll_check.c
	$(CC) $(CFLAGS) epoll_check.c -o $@

epoll_file_server: epoll.c common.h
	$(CC) $(CFLAGS) epoll.c -o $@

uring_file_server: uring.c common.h
	$(CC) $(CFLAGS) uring.c -o $@ -luring

clean:
	rm -f sync_file_server epoll_check epoll_file_server uring_file_server

.PHONY: all clean
