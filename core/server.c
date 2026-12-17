#define _GNU_SOURCE
#include "booking.h"
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { DEFAULT_WORKERS = 8, MAX_WORKERS = 64, SERVER_TIMEOUT_MS = 5000 };

typedef struct {
    pthread_mutex_t mutex;
    uint64_t total_requests;
    uint64_t held_count;
    uint64_t confirmed_count;
    uint64_t rejected_count;
    uint64_t checksum_errors;
    uint64_t active_workers;
} SharedStats;

typedef struct {
    uint64_t total_requests;
    uint64_t held_count;
    uint64_t confirmed_count;
    uint64_t rejected_count;
    uint64_t checksum_errors;
    uint64_t active_workers;
} StatsSnapshot;

static volatile sig_atomic_t stop_worker;
static volatile sig_atomic_t worker_listener = -1;
static SharedStats *shared_stats;
static const char *database_path;
static const char *auth_token;

static int stats_lock(SharedStats *stats) {
    int result = pthread_mutex_lock(&stats->mutex);
    if (result == EOWNERDEAD) {
        result = pthread_mutex_consistent(&stats->mutex);
        if (result != 0) (void)pthread_mutex_unlock(&stats->mutex);
        return result;
    }
    return result;
}

static void stats_unlock(SharedStats *stats) {
    (void)pthread_mutex_unlock(&stats->mutex);
}

static void stats_add(uint64_t *counter, uint64_t amount) {
    if (stats_lock(shared_stats) == 0) {
        *counter += amount;
        stats_unlock(shared_stats);
    }
}

static void stats_sub(uint64_t *counter, uint64_t amount) {
    if (stats_lock(shared_stats) == 0) {
        if (*counter >= amount) *counter -= amount;
        stats_unlock(shared_stats);
    }
}

static int stats_snapshot(StatsSnapshot *snapshot) {
    if (stats_lock(shared_stats) != 0) return -1;
    snapshot->total_requests = shared_stats->total_requests;
    snapshot->held_count = shared_stats->held_count;
    snapshot->confirmed_count = shared_stats->confirmed_count;
    snapshot->rejected_count = shared_stats->rejected_count;
    snapshot->checksum_errors = shared_stats->checksum_errors;
    snapshot->active_workers = shared_stats->active_workers;
    stats_unlock(shared_stats);
    return 0;
}

static void stop_worker_signal(int signal_number) {
    (void)signal_number;
    stop_worker = 1;
    int fd = worker_listener;
    worker_listener = -1;
    if (fd >= 0) close(fd);
}

static void send_error(int fd, uint16_t status, const char *message) {
    uint8_t payload[2 + 96];
    size_t message_length = message ? strlen(message) : 0;
    if (message_length > sizeof payload - 4) message_length = sizeof payload - 4;
    sp_put_u16(payload, status);
    sp_put_u16(payload + 2, (uint16_t)message_length);
    if (message_length) memcpy(payload + 4, message, message_length);
    (void)sp_send_packet(fd, SP_OP_ERROR_RESP, 0, payload,
                         (uint32_t)(4 + message_length));
}

static int authenticate_packet(int fd, const sp_packet *packet) {
    uint8_t response[2];
    int valid = packet->opcode == SP_OP_AUTH_REQ && packet->flags == 0 &&
                packet->length == SP_AUTH_TOKEN_SIZE;
    unsigned difference = 0;
    if (valid) {
        for (size_t i = 0; i < SP_AUTH_TOKEN_SIZE; i++)
            difference |= packet->payload[i] ^ (uint8_t)auth_token[i];
        valid = difference == 0;
    }
    sp_put_u16(response, valid ? SP_STATUS_OK : SP_STATUS_AUTH);
    if (sp_send_packet(fd, SP_OP_AUTH_RESP, 0, response, sizeof response) < 0)
        return 0;
    if (!valid) stats_add(&shared_stats->rejected_count, 1);
    return valid;
}

static int valid_seat(const char *key) {
    size_t length = strlen(key);
    if (length < 2 || length > 3 || key[0] < 'A' || key[0] > 'Z') return 0;
    for (size_t i = 1; i < length; i++)
        if (key[i] < '0' || key[i] > '9') return 0;
    return key[1] >= '1' && key[1] <= '9';
}

static int valid_token(const char *key) {
    if (strlen(key) != 32) return 0;
    for (size_t i = 0; i < 32; i++)
        if (!((key[i] >= '0' && key[i] <= '9') ||
              (key[i] >= 'a' && key[i] <= 'f'))) return 0;
    return 1;
}

static int decode_booking(const sp_packet *packet, Request *request) {
    size_t prefix;
    uint16_t key_length;
    if (packet->opcode == SP_OP_HOLD_REQ) {
        if (packet->length < SP_HOLD_FIXED_SIZE) return 0;
        request->session = (int)sp_get_u32(packet->payload);
        request->user = (int)sp_get_u32(packet->payload + 4);
        request->count = (int)sp_get_u16(packet->payload + 8);
        request->budget = (int)sp_get_u32(packet->payload + 10);
        key_length = sp_get_u16(packet->payload + 14);
        prefix = SP_HOLD_FIXED_SIZE;
        if (key_length < 2 || key_length > 3 ||
            packet->length != prefix + key_length) return 0;
        memcpy(request->action, "HOLD", 5);
    } else if (packet->opcode == SP_OP_CONFIRM_REQ ||
               packet->opcode == SP_OP_CANCEL_REQ) {
        if (packet->length < SP_ORDER_FIXED_SIZE) return 0;
        request->session = (int)sp_get_u32(packet->payload);
        request->user = (int)sp_get_u32(packet->payload + 4);
        key_length = sp_get_u16(packet->payload + 8);
        prefix = SP_ORDER_FIXED_SIZE;
        if (key_length != 32 || packet->length != prefix + key_length) return 0;
        if (packet->opcode == SP_OP_CONFIRM_REQ)
            memcpy(request->action, "CONFIRM", 8);
        else
            memcpy(request->action, "CANCEL", 7);
    } else {
        return 0;
    }
    if (key_length >= sizeof request->key || request->session <= 0 ||
        request->user <= 0) return 0;
    for (size_t i = 0; i < key_length; i++)
        if (packet->payload[prefix + i] == 0) return 0;
    memcpy(request->key, packet->payload + prefix, key_length);
    request->key[key_length] = '\0';
    if (packet->opcode == SP_OP_HOLD_REQ) {
        return request->count >= 1 && request->count <= 2 &&
               request->budget >= 0 && request->budget <= 99999 &&
               valid_seat(request->key);
    }
    return valid_token(request->key);
}

static uint16_t booking_status(Result result) {
    switch (result) {
        case OK: return SP_STATUS_OK;
        case STALE: return SP_STATUS_STALE;
        case CLOSED: return SP_STATUS_CLOSED;
        case LIMIT: return SP_STATUS_LIMIT;
        case NONE: return SP_STATUS_NONE;
        case BUSY_SEAT: return SP_STATUS_BUSY;
        default: return SP_STATUS_INTERNAL;
    }
}

static const char *booking_message(uint16_t status) {
    switch (status) {
        case SP_STATUS_AUTH: return "Authentication failed";
        case SP_STATUS_CHECKSUM: return "Packet checksum mismatch";
        case SP_STATUS_TIMEOUT: return "Request timed out";
        case SP_STATUS_INVALID: return "Invalid packet or request";
        case SP_STATUS_BUSY: return "Seat is unavailable";
        default: return "Service error";
    }
}

static void send_booking_response(int fd, uint16_t opcode, uint16_t status,
                                  const char *value) {
    uint8_t payload[2 + 40];
    size_t value_length = value ? strlen(value) : 0;
    if (value_length > sizeof payload - 4) value_length = sizeof payload - 4;
    sp_put_u16(payload, status);
    sp_put_u16(payload + 2, (uint16_t)value_length);
    if (value_length) memcpy(payload + 4, value, value_length);
    if (sp_send_packet(fd, opcode, 0, payload,
                       (uint32_t)(4 + value_length)) < 0)
        sp_log("WARN", "failed to send booking response: %s", strerror(errno));
}

static void handle_stats(int fd) {
    StatsSnapshot snapshot;
    if (stats_snapshot(&snapshot) < 0) {
        send_error(fd, SP_STATUS_INTERNAL, "IPC statistics unavailable");
        return;
    }
    uint8_t payload[SP_STATS_PAYLOAD_SIZE];
    sp_put_u16(payload, SP_STATUS_OK);
    sp_put_u64(payload + 2, snapshot.total_requests);
    sp_put_u64(payload + 10, snapshot.held_count);
    sp_put_u64(payload + 18, snapshot.confirmed_count);
    sp_put_u64(payload + 26, snapshot.rejected_count);
    sp_put_u64(payload + 34, snapshot.checksum_errors);
    sp_put_u64(payload + 42, snapshot.active_workers);
    (void)sp_send_packet(fd, SP_OP_STATS_RESP, 0, payload, sizeof payload);
}

static void handle_request(int fd, sqlite3 *db, const sp_packet *packet) {
    stats_add(&shared_stats->total_requests, 1);
    if (packet->opcode == SP_OP_STATS_REQ) {
        if (packet->length != 0) {
            stats_add(&shared_stats->rejected_count, 1);
            send_error(fd, SP_STATUS_INVALID, booking_message(SP_STATUS_INVALID));
        } else {
            handle_stats(fd);
        }
        return;
    }

    Request request = {0};
    if (!decode_booking(packet, &request)) {
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_INVALID, booking_message(SP_STATUS_INVALID));
        return;
    }

    Reply reply;
    uint16_t response_opcode;
    if (packet->opcode == SP_OP_HOLD_REQ) {
        reply = reserve(db, &request);
        if (reply.code == BUSY_SEAT) {
            reply = suggest(db, &request);
            if (reply.code == OK) reply.code = BUSY_SEAT;
        }
        response_opcode = SP_OP_HOLD_RESP;
        if (reply.code == OK) stats_add(&shared_stats->held_count, 1);
        else stats_add(&shared_stats->rejected_count, 1);
    } else if (packet->opcode == SP_OP_CONFIRM_REQ) {
        reply = confirm(db, &request);
        response_opcode = SP_OP_CONFIRM_RESP;
        if (reply.code == OK) stats_add(&shared_stats->confirmed_count, 1);
        else stats_add(&shared_stats->rejected_count, 1);
    } else {
        reply = cancel(db, &request);
        response_opcode = SP_OP_CANCEL_RESP;
        if (reply.code != OK) stats_add(&shared_stats->rejected_count, 1);
    }

    uint16_t status = reply.code == BUSY_SEAT && reply.value[0]
                          ? SP_STATUS_ALTERNATIVE
                          : booking_status(reply.code);
    if (reply.code == ERROR_DB) {
        sp_log("ERROR", "SQLite request failed: %s", sqlite3_errmsg(db));
        send_error(fd, SP_STATUS_INTERNAL, booking_message(SP_STATUS_INTERNAL));
        return;
    }
    send_booking_response(fd, response_opcode, status, reply.value);
}

static void serve_connection(int fd, sqlite3 *db) {
    if (sp_set_socket_timeouts(fd, SERVER_TIMEOUT_MS) < 0) {
        close(fd);
        return;
    }
    sp_packet packet;
    int received = sp_recv_packet(fd, &packet);
    if (received == SP_RECV_ERROR && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_TIMEOUT, booking_message(SP_STATUS_TIMEOUT));
        close(fd);
        return;
    }
    if (received == SP_RECV_CHECKSUM_ERROR) {
        stats_add(&shared_stats->total_requests, 1);
        stats_add(&shared_stats->checksum_errors, 1);
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_CHECKSUM, booking_message(SP_STATUS_CHECKSUM));
        sp_packet_free(&packet);
        close(fd);
        return;
    }
    if (received != SP_RECV_OK) {
        if (received == SP_RECV_INVALID) {
            stats_add(&shared_stats->total_requests, 1);
            stats_add(&shared_stats->rejected_count, 1);
            send_error(fd, SP_STATUS_INVALID, booking_message(SP_STATUS_INVALID));
            sp_packet_free(&packet);
        }
        close(fd);
        return;
    }
    stats_add(&shared_stats->total_requests, 1);
    int authenticated = authenticate_packet(fd, &packet);
    sp_packet_free(&packet);
    if (!authenticated) {
        close(fd);
        return;
    }

    received = sp_recv_packet(fd, &packet);
    if (received == SP_RECV_ERROR && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        stats_add(&shared_stats->total_requests, 1);
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_TIMEOUT, booking_message(SP_STATUS_TIMEOUT));
        close(fd);
        return;
    }
    if (received == SP_RECV_CHECKSUM_ERROR) {
        stats_add(&shared_stats->total_requests, 1);
        stats_add(&shared_stats->checksum_errors, 1);
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_CHECKSUM, booking_message(SP_STATUS_CHECKSUM));
        sp_packet_free(&packet);
    } else if (received == SP_RECV_INVALID) {
        stats_add(&shared_stats->total_requests, 1);
        stats_add(&shared_stats->rejected_count, 1);
        send_error(fd, SP_STATUS_INVALID, booking_message(SP_STATUS_INVALID));
        sp_packet_free(&packet);
    } else if (received == SP_RECV_OK) {
        handle_request(fd, db, &packet);
        sp_packet_free(&packet);
    }
    close(fd);
}

static int worker_main(int listener, const char *path) {
    worker_listener = listener;
    struct sigaction action = {0};
    action.sa_handler = stop_worker_signal;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) < 0) return 2;
    signal(SIGINT, SIG_IGN);
    sigset_t term;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    if (sigprocmask(SIG_UNBLOCK, &term, NULL) < 0) return 2;

    sqlite3 *db = NULL;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        sp_log("ERROR", "worker cannot open database %s", path);
        sqlite3_close(db);
        return 2;
    }
    sqlite3_busy_timeout(db, 5000);
    stats_add(&shared_stats->active_workers, 1);
    sp_log("INFO", "worker pid=%ld ready", (long)getpid());

    while (!stop_worker) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR && stop_worker) break;
            if (errno == EINTR) continue;
            if (stop_worker || errno == EBADF || errno == EINVAL) break;
            sp_log("WARN", "worker pid=%ld accept: %s", (long)getpid(), strerror(errno));
            continue;
        }
        serve_connection(fd, db);
    }

    stats_sub(&shared_stats->active_workers, 1);
    sqlite3_close(db);
    if (worker_listener >= 0) close(listener);
    worker_listener = -1;
    sp_log("INFO", "worker pid=%ld stopped", (long)getpid());
    return 0;
}

static int open_listener(int *fd_out) {
    const char *setting = getenv("SPACEFLOW_CORE_PORT");
    char *end = NULL;
    long requested = setting && *setting ? strtol(setting, &end, 10) : 0;
    if ((setting && (!end || *end || requested < 0 || requested > 65535))) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((uint16_t)requested);
    if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0 ||
        listen(fd, 512) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    socklen_t size = sizeof address;
    if (getsockname(fd, (struct sockaddr *)&address, &size) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    *fd_out = fd;
    return (int)ntohs(address.sin_port);
}

static int parse_positive_env(const char *name, int fallback, int maximum) {
    const char *text = getenv(name);
    if (!text || !*text) return fallback;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (!end || *end || value < 1 || value > maximum) return -1;
    return (int)value;
}

static void stop_children(pid_t *workers, int count) {
    for (int i = 0; i < count; i++)
        if (workers[i] > 0) (void)kill(workers[i], SIGTERM);
    for (int i = 0; i < count; i++) {
        if (workers[i] <= 0) continue;
        while (waitpid(workers[i], NULL, 0) < 0 && errno == EINTR) {}
        workers[i] = 0;
    }
}

static void print_stats(const char *prefix) {
    StatsSnapshot snapshot;
    if (stats_snapshot(&snapshot) < 0) {
        sp_log("ERROR", "%s IPC statistics unavailable", prefix);
        return;
    }
    sp_log("INFO", "%s total_requests=%llu held_count=%llu confirmed_count=%llu "
           "rejected_count=%llu checksum_errors=%llu active_workers=%llu",
           prefix, (unsigned long long)snapshot.total_requests,
           (unsigned long long)snapshot.held_count,
           (unsigned long long)snapshot.confirmed_count,
           (unsigned long long)snapshot.rejected_count,
           (unsigned long long)snapshot.checksum_errors,
           (unsigned long long)snapshot.active_workers);
}

static int initialize_shared_stats(int *fd_out, char name[64]) {
    snprintf(name, 64, "/spaceflow_stats_%ld", (long)getpid());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)sizeof(SharedStats)) < 0) {
        int error = errno;
        close(fd);
        shm_unlink(name);
        errno = error;
        return -1;
    }
    shared_stats = mmap(NULL, sizeof(SharedStats), PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
    if (shared_stats == MAP_FAILED) {
        int error = errno;
        shared_stats = NULL;
        close(fd);
        shm_unlink(name);
        errno = error;
        return -1;
    }
    memset(shared_stats, 0, sizeof *shared_stats);
    pthread_mutexattr_t attributes;
    int result = pthread_mutexattr_init(&attributes);
    int attributes_ready = result == 0;
    if (result == 0) result = pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    if (result == 0) result = pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (result == 0) result = pthread_mutex_init(&shared_stats->mutex, &attributes);
    if (attributes_ready) (void)pthread_mutexattr_destroy(&attributes);
    if (result != 0) {
        munmap(shared_stats, sizeof(SharedStats));
        shared_stats = NULL;
        close(fd);
        shm_unlink(name);
        errno = result;
        return -1;
    }
    *fd_out = fd;
    return 0;
}

static void cleanup_shared_stats(int fd, const char *name) {
    if (shared_stats) {
        (void)pthread_mutex_destroy(&shared_stats->mutex);
        (void)munmap(shared_stats, sizeof(SharedStats));
        shared_stats = NULL;
    }
    if (fd >= 0) close(fd);
    if (name && *name) (void)shm_unlink(name);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 2) {
        fprintf(stderr, "Usage: seat-server DATABASE_PATH\n");
        return 2;
    }
    database_path = argv[1];
    auth_token = getenv("SPACEFLOW_CORE_KEY");
    if (!auth_token || strlen(auth_token) != SP_AUTH_TOKEN_SIZE) {
        fprintf(stderr, "SPACEFLOW_CORE_KEY must contain exactly 32 bytes.\n");
        return 2;
    }
    int worker_count = parse_positive_env("SPACEFLOW_WORKERS", DEFAULT_WORKERS, MAX_WORKERS);
    if (worker_count < 1) {
        fprintf(stderr, "SPACEFLOW_WORKERS must be between 1 and %d.\n", MAX_WORKERS);
        return 2;
    }

    int listener = -1;
    int port = open_listener(&listener);
    if (port < 0) {
        perror("open_listener");
        return 2;
    }
    int shm_fd = -1;
    char shm_name[64] = {0};
    if (initialize_shared_stats(&shm_fd, shm_name) < 0) {
        perror("shm_open/mmap/mutex");
        close(listener);
        return 2;
    }

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    sigaddset(&signals, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &signals, NULL) < 0) {
        perror("sigprocmask");
        cleanup_shared_stats(shm_fd, shm_name);
        close(listener);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    pid_t *workers = calloc((size_t)worker_count, sizeof *workers);
    if (!workers) {
        cleanup_shared_stats(shm_fd, shm_name);
        close(listener);
        return 2;
    }
    int started = 0;
    for (; started < worker_count; started++) {
        pid_t pid = fork();
        if (pid < 0) break;
        if (pid == 0) {
            free(workers);
            close(shm_fd);
            _exit(worker_main(listener, database_path));
        }
        workers[started] = pid;
    }
    if (started != worker_count) {
        sp_log("ERROR", "could not create all %d worker processes", worker_count);
        stop_children(workers, started);
        free(workers);
        close(listener);
        print_stats("[ipc-summary]");
        cleanup_shared_stats(shm_fd, shm_name);
        return 2;
    }

    struct timespec pause = {.tv_sec = 0, .tv_nsec = 10000000L};
    int ready = 0;
    for (int attempt = 0; attempt < 500; attempt++) {
        StatsSnapshot snapshot;
        if (stats_snapshot(&snapshot) == 0 && snapshot.active_workers == (uint64_t)worker_count) {
            ready = 1;
            break;
        }
        pid_t dead = waitpid(-1, NULL, WNOHANG);
        if (dead > 0) {
            for (int i = 0; i < worker_count; i++)
                if (workers[i] == dead) workers[i] = 0;
            break;
        }
        nanosleep(&pause, NULL);
    }
    if (!ready) {
        sp_log("ERROR", "workers did not become ready");
        stop_children(workers, worker_count);
        free(workers);
        close(listener);
        print_stats("[ipc-summary]");
        cleanup_shared_stats(shm_fd, shm_name);
        return 2;
    }

    sp_log("INFO", "master pid=%ld listening on 127.0.0.1:%d workers=%d shm=%s",
           (long)getpid(), port, worker_count, shm_name);
    printf("%d\n", port);
    int received_signal = 0;
    int wait_result = 0;
    do {
        wait_result = sigwait(&signals, &received_signal);
    } while (wait_result == EINTR);
    int graceful = wait_result == 0 &&
                   (received_signal == SIGINT || received_signal == SIGTERM);
    if (received_signal == SIGCHLD) {
        int status;
        pid_t dead;
        while ((dead = waitpid(-1, &status, WNOHANG)) > 0) {
            for (int i = 0; i < worker_count; i++)
                if (workers[i] == dead) workers[i] = 0;
            sp_log("ERROR", "worker pid=%ld exited unexpectedly", (long)dead);
        }
    }
    close(listener);
    stop_children(workers, worker_count);
    print_stats(graceful ? "[ipc-summary] graceful shutdown"
                         : "[ipc-summary] worker failure shutdown");
    free(workers);
    cleanup_shared_stats(shm_fd, shm_name);
    sp_log("INFO", "master stopped; shared memory unlinked and workers reaped");
    return graceful ? 0 : 1;
}
