#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

clients=${STRESS_CLIENTS:-128}
rounds=${STRESS_ROUNDS:-10}
SPACEFLOW_DATA=$(mktemp -d)
export SPACEFLOW_DATA
unset SPACEFLOW_PORT SPACEFLOW_TTL
export SPACEFLOW_CORE_KEY=spaceflow-demo-token-32-byte-key
export SPACEFLOW_WORKERS=${SPACEFLOW_WORKERS:-8}
export SPACEFLOW_CORE_PORT=0
port_file="$SPACEFLOW_DATA/port"
server_log="$SPACEFLOW_DATA/server.log"
server_pid=

stop_server() {
    [[ -z "$server_pid" ]] && return 0
    kill -TERM "$server_pid" 2>/dev/null || true
    local status=0
    wait "$server_pid" || status=$?
    server_pid=
    return "$status"
}

cleanup() {
    local result=$?
    stop_server || true
    if ((result)); then
        [[ ! -f "$server_log" ]] || cat "$server_log" >&2
    fi
    rm -rf "$SPACEFLOW_DATA"
}
trap cleanup EXIT

./seed-db "$SPACEFLOW_DATA/bookings.sqlite3"
./seat-server "$SPACEFLOW_DATA/bookings.sqlite3" >"$port_file" 2>"$server_log" &
server_pid=$!
port=
for _ in {1..200}; do
    kill -0 "$server_pid" 2>/dev/null || {
        echo "seat-server exited before becoming ready" >&2
        exit 1
    }
    if [[ -s "$port_file" ]]; then
        read -r port < "$port_file"
        [[ "$port" =~ ^[0-9]+$ ]] && break
    fi
    sleep 0.05
done
if [[ ! "$port" =~ ^[0-9]+$ ]]; then
    echo "seat-server did not publish a TCP port" >&2
    exit 1
fi

./stress-client --host 127.0.0.1 --port "$port" \
    --clients "$clients" --rounds "$rounds" --sid 1 --seat A2 --count 1 --budget 4000
./stress-client --host 127.0.0.1 --port "$port" --corrupt-check
./stress-client --host 127.0.0.1 --port "$port" --stats

shm_name=$(sed -n 's/.* shm=\([^ ]*\).*/\1/p' "$server_log" | head -n 1)
stop_server
grep -q 'active_workers=0' "$server_log" || {
    echo "Graceful shutdown did not report zero active workers" >&2
    exit 1
}
grep -q 'shared memory unlinked and workers reaped' "$server_log" || {
    echo "Master did not report worker reaping and IPC cleanup" >&2
    exit 1
}
if [[ -n "$shm_name" && -e "/dev/shm/${shm_name#/}" ]]; then
    echo "Shared-memory object was not unlinked: $shm_name" >&2
    exit 1
fi
echo "PASS prefork shutdown, zero active workers, and shared-memory cleanup"
cat "$server_log"
