FROM ubuntu:24.04

RUN apt-get update -y && \
    apt-get install -y clang liburing-dev curl make && \
    apt-get clean

WORKDIR /app
COPY . .

# Build all three servers
RUN make all

# Default: run the sync server (override with docker run ... ./epoll_file_server etc.)
EXPOSE 8080
CMD ["./sync_file_server", "8080"]
