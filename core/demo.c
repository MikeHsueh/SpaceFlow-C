#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { DEFAULT_CLIENTS = 128, DEFAULT_ROUNDS = 10, MAX_CLIENTS = 2048 };

typedef struct {
    int session;
    int user;
    const char *host;
    const char *seat;
    const char *secret;
    uint16_t port;
    int count;
    int budget;
    pthread_barrier_t *barrier;
    uint16_t status;
    char value[40];
    double latency_ms;
    int error;
} Client;

typedef struct {
    int winners;
    int alternatives;
    int rejected;
    int errors;
} RoundSummary;

static double elapsed_ms(const struct timespec *start, const struct timespec *end) {
    return (double)(end->tv_sec - start->tv_sec) * 1000.0 +
           (double)(end->tv_nsec - start->tv_nsec) / 1000000.0;
}

static int connect_authenticated(const char *host, uint16_t port, const char *secret) {
    int fd = sp_connect_tcp(host, port, SP_DEFAULT_TIMEOUT_MS);
    if (fd < 0) return -1;
    if (sp_client_auth(fd, secret) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int read_status_value(sp_packet *response, uint16_t expected_opcode,
                             uint16_t *status, char value[40]) {
    if (response->opcode == SP_OP_ERROR_RESP) {
        if (response->length >= 2) *status = sp_get_u16(response->payload);
        return 0;
    }
    if (response->opcode != expected_opcode || response->length < SP_RESULT_FIXED_SIZE) return 0;
    *status = sp_get_u16(response->payload);
    uint16_t value_length = sp_get_u16(response->payload + 2);
    if (value_length >= 40 || response->length != SP_RESULT_FIXED_SIZE + value_length) return 0;
    if (value_length) memcpy(value, response->payload + 4, value_length);
    value[value_length] = '\0';
    return 1;
}

static int send_booking(const char *host, uint16_t port, const char *secret,
                        uint16_t opcode, int session, int user, const char *key,
                        int count, int budget, uint16_t *status, char value[40]) {
    size_t key_length = strlen(key);
    size_t prefix = opcode == SP_OP_HOLD_REQ ? SP_HOLD_FIXED_SIZE : SP_ORDER_FIXED_SIZE;
    if (key_length > 39 || prefix + key_length > SP_MAX_PAYLOAD) return 0;
    uint8_t payload[64] = {0};
    sp_put_u32(payload, (uint32_t)session);
    sp_put_u32(payload + 4, (uint32_t)user);
    if (opcode == SP_OP_HOLD_REQ) {
        sp_put_u16(payload + 8, (uint16_t)count);
        sp_put_u32(payload + 10, (uint32_t)budget);
        sp_put_u16(payload + 14, (uint16_t)key_length);
    } else {
        sp_put_u16(payload + 8, (uint16_t)key_length);
    }
    memcpy(payload + prefix, key, key_length);

    int fd = connect_authenticated(host, port, secret);
    if (fd < 0) return 0;
    if (sp_send_packet(fd, opcode, 0, payload, (uint32_t)(prefix + key_length)) < 0) {
        close(fd);
        return 0;
    }
    sp_packet response;
    int received = sp_recv_packet(fd, &response);
    close(fd);
    if (received != SP_RECV_OK) {
        sp_packet_free(&response);
        return 0;
    }
    uint16_t expected = opcode == SP_OP_HOLD_REQ ? SP_OP_HOLD_RESP
                        : opcode == SP_OP_CONFIRM_REQ ? SP_OP_CONFIRM_RESP
                        : SP_OP_CANCEL_RESP;
    int ok = read_status_value(&response, expected, status, value);
    sp_packet_free(&response);
    return ok;
}

static void *compete(void *argument) {
    Client *client = argument;
    (void)pthread_barrier_wait(client->barrier);
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
        client->error = 1;
        return NULL;
    }
    client->status = SP_STATUS_INTERNAL;
    if (!send_booking(client->host, client->port, client->secret,
                      SP_OP_HOLD_REQ, client->session, client->user,
                      client->seat, client->count, client->budget,
                      &client->status, client->value)) {
        client->error = 1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end) < 0) {
        client->error = 1;
        return NULL;
    }
    client->latency_ms = elapsed_ms(&start, &end);
    return NULL;
}

static int request_stats(const char *host, uint16_t port, const char *secret) {
    int fd = connect_authenticated(host, port, secret);
    if (fd < 0) {
        fprintf(stderr, "Could not connect or authenticate with seat-server: %s\n",
                strerror(errno));
        return 1;
    }
    if (sp_send_packet(fd, SP_OP_STATS_REQ, 0, NULL, 0) < 0) {
        close(fd);
        perror("send STATS_REQ");
        return 1;
    }
    sp_packet response;
    int received = sp_recv_packet(fd, &response);
    close(fd);
    if (received != SP_RECV_OK || response.opcode != SP_OP_STATS_RESP ||
        response.length != SP_STATS_PAYLOAD_SIZE || sp_get_u16(response.payload) != SP_STATUS_OK) {
        sp_packet_free(&response);
        fprintf(stderr, "Invalid STATS_RESP from seat-server.\n");
        return 1;
    }
    printf("IPC counters: total_requests=%llu held_count=%llu confirmed_count=%llu "
           "rejected_count=%llu checksum_errors=%llu active_workers=%llu\n",
           (unsigned long long)sp_get_u64(response.payload + 2),
           (unsigned long long)sp_get_u64(response.payload + 10),
           (unsigned long long)sp_get_u64(response.payload + 18),
           (unsigned long long)sp_get_u64(response.payload + 26),
           (unsigned long long)sp_get_u64(response.payload + 34),
           (unsigned long long)sp_get_u64(response.payload + 42));
    sp_packet_free(&response);
    return 0;
}

static int corrupt_check(const char *host, uint16_t port, const char *secret) {
    int fd = connect_authenticated(host, port, secret);
    if (fd < 0) {
        fprintf(stderr, "Could not connect or authenticate with seat-server.\n");
        return 1;
    }
    uint8_t *wire = NULL;
    size_t wire_length = 0;
    if (sp_encode_packet(SP_OP_STATS_REQ, 0, NULL, 0, &wire, &wire_length) < 0) {
        close(fd);
        return 1;
    }
    wire[8] ^= 0x01u;
    int sent = sp_send_all(fd, wire, wire_length);
    free(wire);
    if (sent < 0) {
        close(fd);
        perror("send corrupted packet");
        return 1;
    }
    sp_packet response;
    int received = sp_recv_packet(fd, &response);
    close(fd);
    if (received != SP_RECV_OK || response.opcode != SP_OP_ERROR_RESP ||
        response.length < 4 || sp_get_u16(response.payload) != SP_STATUS_CHECKSUM) {
        sp_packet_free(&response);
        fprintf(stderr, "Server did not reject corrupted CRC32 packet.\n");
        return 1;
    }
    printf("PASS CRC32 corrupted packet rejected with status=%s\n",
           sp_status_name(sp_get_u16(response.payload)));
    sp_packet_free(&response);
    return 0;
}

static int compare_double(const void *left, const void *right) {
    double a = *(const double *)left;
    double b = *(const double *)right;
    return (a > b) - (a < b);
}

static double percentile(const double *values, size_t count, double fraction) {
    size_t rank = (size_t)ceil(fraction * (double)count);
    if (rank == 0) rank = 1;
    if (rank > count) rank = count;
    return values[rank - 1];
}

static int run_round(int round_number, int clients_count, int session, int first_user,
                     const char *host, const char *seat, const char *secret,
                     uint16_t port, int count, int budget, Client *clients,
                     double *latencies, RoundSummary *summary) {
    pthread_t *threads = calloc((size_t)clients_count, sizeof *threads);
    if (!threads) return 0;
    pthread_barrier_t barrier;
    if (pthread_barrier_init(&barrier, NULL, (unsigned)clients_count) != 0) {
        free(threads);
        return 0;
    }
    memset(clients, 0, (size_t)clients_count * sizeof *clients);
    for (int i = 0; i < clients_count; i++) {
        clients[i].session = session;
        clients[i].user = first_user + i;
        clients[i].host = host;
        clients[i].seat = seat;
        clients[i].secret = secret;
        clients[i].port = port;
        clients[i].count = count;
        clients[i].budget = budget;
        clients[i].barrier = &barrier;
        int result = pthread_create(&threads[i], NULL, compete, &clients[i]);
        if (result != 0) {
            fprintf(stderr, "pthread_create failed at client %d: %s\n", i, strerror(result));
            _Exit(2);
        }
    }

    int winner_index = -1;
    for (int i = 0; i < clients_count; i++) {
        (void)pthread_join(threads[i], NULL);
        latencies[i] = clients[i].latency_ms;
        if (clients[i].error) {
            summary->errors++;
        } else if (clients[i].status == SP_STATUS_OK) {
            summary->winners++;
            winner_index = i;
        } else if (clients[i].status == SP_STATUS_ALTERNATIVE) {
            summary->alternatives++;
        } else {
            summary->rejected++;
        }
    }
    (void)pthread_barrier_destroy(&barrier);
    free(threads);

    int valid = summary->winners == 1 &&
                summary->alternatives == clients_count - 1 &&
                summary->rejected == 0 && summary->errors == 0;
    if (!valid) {
        printf("Round %02d: FAIL held=%d alternatives=%d rejected=%d errors=%d\n",
               round_number, summary->winners, summary->alternatives,
               summary->rejected, summary->errors);
        return 0;
    }

    Client *winner = &clients[winner_index];
    uint16_t status = SP_STATUS_INTERNAL;
    char ignored[40] = {0};
    if (!send_booking(host, port, secret, SP_OP_CANCEL_REQ, session,
                      winner->user, winner->value, 0, 0, &status, ignored) ||
        status != SP_STATUS_OK) {
        fprintf(stderr, "Could not release winning hold after round %d.\n", round_number);
        summary->errors++;
        printf("Round %02d: FAIL held=%d alternatives=%d rejected=%d errors=%d\n",
               round_number, summary->winners, summary->alternatives,
               summary->rejected, summary->errors);
        return 0;
    }
    printf("Round %02d: PASS held=%d alternatives=%d rejected=%d errors=%d\n",
           round_number, summary->winners, summary->alternatives,
           summary->rejected, summary->errors);
    return 1;
}

static void usage(const char *program) {
    fprintf(stderr,
        "Usage: %s --port PORT [--host IPv4] [--clients N] [--rounds N] "
        "[--sid N] [--seat ID] [--count 1|2] [--budget N] [--stats|--corrupt-check]\n",
        program);
}

static int parse_int(const char *text, int minimum, int maximum, int *value) {
    char *end = NULL;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (errno || !end || *end || parsed < minimum || parsed > maximum) return 0;
    *value = (int)parsed;
    return 1;
}

int main(int argc, char **argv) {
    const char *host = "127.0.0.1";
    const char *seat = "A2";
    const char *secret = getenv("SPACEFLOW_CORE_KEY");
    int clients_count = DEFAULT_CLIENTS;
    int rounds = DEFAULT_ROUNDS;
    int session = 1;
    int count = 1;
    int budget = 4000;
    int port_value = 0;
    int stats_only = 0;
    int check_corrupt = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--stats")) stats_only = 1;
        else if (!strcmp(argv[i], "--corrupt-check")) check_corrupt = 1;
        else if (!strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!strcmp(argv[i], "--seat") && i + 1 < argc) seat = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            if (!parse_int(argv[++i], 1, 65535, &port_value)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--clients") && i + 1 < argc) {
            if (!parse_int(argv[++i], 1, MAX_CLIENTS, &clients_count)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) {
            if (!parse_int(argv[++i], 1, 1000, &rounds)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--sid") && i + 1 < argc) {
            if (!parse_int(argv[++i], 1, 999999999, &session)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--count") && i + 1 < argc) {
            if (!parse_int(argv[++i], 1, 2, &count)) { usage(argv[0]); return 2; }
        } else if (!strcmp(argv[i], "--budget") && i + 1 < argc) {
            if (!parse_int(argv[++i], 0, 99999, &budget)) { usage(argv[0]); return 2; }
        } else { usage(argv[0]); return 2; }
    }
    if (!port_value || !secret || strlen(secret) != SP_AUTH_TOKEN_SIZE ||
        (stats_only && check_corrupt)) {
        usage(argv[0]);
        return 2;
    }
    uint16_t port = (uint16_t)port_value;
    if (stats_only) return request_stats(host, port, secret);
    if (check_corrupt) return corrupt_check(host, port, secret);
    if (clients_count < 100) {
        fprintf(stderr, "The graded stress client requires at least 100 threads.\n");
        return 2;
    }
    if (strlen(seat) < 2 || strlen(seat) > 3) {
        fprintf(stderr, "Invalid seat id.\n");
        return 2;
    }

    Client *clients = calloc((size_t)clients_count, sizeof *clients);
    double *latencies = calloc((size_t)clients_count, sizeof *latencies);
    double *all_latencies = calloc((size_t)clients_count * (size_t)rounds,
                                   sizeof *all_latencies);
    if (!clients || !latencies || !all_latencies) {
        fprintf(stderr, "Not enough memory for stress clients.\n");
        free(clients);
        free(latencies);
        free(all_latencies);
        return 2;
    }
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC, &start) < 0) {
        perror("clock_gettime");
        free(clients);
        free(latencies);
        free(all_latencies);
        return 2;
    }
    int passed = 0;
    int rounds_run = 0;
    size_t succeeded = 0;
    size_t alternatives = 0;
    size_t rejected = 0;
    size_t errors = 0;
    for (int round = 0; round < rounds; round++) {
        int first_user = 10000 + round * clients_count;
        if (first_user < 1 || first_user > 999999999 - clients_count) break;
        RoundSummary summary = {0};
        int valid = run_round(round + 1, clients_count, session, first_user,
                              host, seat, secret, port, count, budget,
                              clients, latencies, &summary);
        rounds_run++;
        succeeded += (size_t)summary.winners;
        alternatives += (size_t)summary.alternatives;
        rejected += (size_t)summary.rejected;
        errors += (size_t)summary.errors;
        memcpy(all_latencies + (size_t)round * (size_t)clients_count, latencies,
               (size_t)clients_count * sizeof *latencies);
        if (valid) passed++;
        else break;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &end) < 0) {
        perror("clock_gettime");
        free(clients);
        free(latencies);
        free(all_latencies);
        return 2;
    }
    size_t total_requests = (size_t)rounds_run * (size_t)clients_count;
    double elapsed = elapsed_ms(&start, &end) / 1000.0;
    if (total_requests) qsort(all_latencies, total_requests, sizeof *all_latencies, compare_double);
    double total_latency = 0.0;
    for (size_t i = 0; i < total_requests; i++) total_latency += all_latencies[i];
    printf("\n=== SpaceFlow Stress Benchmark ===\n");
    printf("Concurrency: %d threads | rounds passed: %d/%d\n", clients_count, passed, rounds);
    printf("Total requests: %zu | succeeded: %zu | alternatives/rejected: %zu | errors/timeouts: %zu\n",
           total_requests, succeeded, alternatives + rejected, errors);
    printf("Throughput: %.2f hold requests/second\n",
           elapsed > 0.0 ? (double)total_requests / elapsed : 0.0);
    if (total_requests) {
        printf("Latency (ms): min=%.3f avg=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f\n",
               all_latencies[0], total_latency / (double)total_requests,
               percentile(all_latencies, total_requests, 0.50),
               percentile(all_latencies, total_requests, 0.95),
               percentile(all_latencies, total_requests, 0.99),
               all_latencies[total_requests - 1]);
    }
    free(clients);
    free(latencies);
    free(all_latencies);
    return passed == rounds ? 0 : 1;
}
