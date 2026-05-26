#!/usr/bin/env bash
# test.sh — Quick smoke tests for all three servers
#
# Usage (inside the Docker container or a Linux box):
#   chmod +x test.sh && ./test.sh

set -euo pipefail

PORT=8080
PASS=0
FAIL=0

run_test() {
  local name="$1" binary="$2"
  echo "━━━ Testing $name ━━━"
  ./"$binary" "$PORT" &
  local pid=$!
  sleep 0.3

  # Test 1: fetch a known file
  local body
  body=$(curl -s "http://localhost:$PORT/common.h")
  if echo "$body" | grep -q "#pragma once"; then
    echo "  ✓ GET /common.h returned expected content"
    PASS=$((PASS + 1))
  else
    echo "  ✗ GET /common.h failed"
    FAIL=$((FAIL + 1))
  fi

  # Test 2: 404 for missing file
  local status
  status=$(curl -s -o /dev/null -w "%{http_code}" "http://localhost:$PORT/no_such_file.xyz")
  if [ "$status" = "404" ]; then
    echo "  ✓ GET /no_such_file.xyz returned 404"
    PASS=$((PASS + 1))
  else
    echo "  ✗ GET /no_such_file.xyz returned $status (expected 404)"
    FAIL=$((FAIL + 1))
  fi

  # Test 3: index.html via /
  body=$(curl -s "http://localhost:$PORT/")
  if echo "$body" | grep -q "It works"; then
    echo "  ✓ GET / served www/index.html"
    PASS=$((PASS + 1))
  else
    echo "  ✗ GET / did not serve index.html"
    FAIL=$((FAIL + 1))
  fi

  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  echo ""
}

run_test "sync (thread-per-request)" sync_file_server
run_test "epoll (event-driven)"      epoll_file_server
run_test "io_uring"                  uring_file_server

echo "═══════════════════════"
echo "Results: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ] && exit 0 || exit 1
