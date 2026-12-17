#define _POSIX_C_SOURCE 200809L
#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

uint16_t sp_get_u16(const uint8_t *value) {
    uint16_t net;
    memcpy(&net, value, sizeof net);
    return ntohs(net);
}

uint32_t sp_get_u32(const uint8_t *value) {
    uint32_t net;
    memcpy(&net, value, sizeof net);
    return ntohl(net);
}

uint64_t sp_get_u64(const uint8_t *value) {
    return ((uint64_t)sp_get_u32(value) << 32) | sp_get_u32(value + 4);
}

void sp_put_u16(uint8_t *out, uint16_t value) {
    uint16_t net = htons(value);
    memcpy(out, &net, sizeof net);
}

void sp_put_u32(uint8_t *out, uint32_t value) {
    uint32_t net = htonl(value);
    memcpy(out, &net, sizeof net);
}

void sp_put_u64(uint8_t *out, uint64_t value) {
    sp_put_u32(out, (uint32_t)(value >> 32));
    sp_put_u32(out + 4, (uint32_t)value);
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return crc;
}

static uint32_t packet_crc_parts(const uint8_t *header, const uint8_t *payload,
                                uint32_t length) {
    uint32_t crc = crc32_update(0xffffffffu, header, SP_CHECKSUM_OFFSET);
    if (length) crc = crc32_update(crc, payload, length);
    return ~crc;
}

static uint32_t packet_crc(const uint8_t *wire, uint32_t length) {
    return packet_crc_parts(wire, wire + SP_PAYLOAD_OFFSET, length);
}

int sp_set_socket_timeouts(int fd, int timeout_ms) {
    if (fd < 0 || timeout_ms <= 0) {
        errno = EINVAL;
        return -1;
    }
    struct timeval timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000
    };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0)
        return -1;
    return setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
}

int sp_connect_tcp(const char *host, uint16_t port, int timeout_ms) {
    if (!host || !*host || !port || timeout_ms <= 0) {
        errno = EINVAL;
        return -1;
    }
    char service[6];
    snprintf(service, sizeof service, "%u", (unsigned)port);
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo *addresses = NULL;
    int gai = getaddrinfo(host, service, &hints, &addresses);
    if (gai != 0) {
        errno = EHOSTUNREACH;
        return -1;
    }
    int connected = -1;
    int last_error = ECONNREFUSED;
    for (struct addrinfo *address = addresses; address; address = address->ai_next) {
        int fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0) {
            last_error = errno;
            continue;
        }
        if (sp_set_socket_timeouts(fd, timeout_ms) < 0) {
            last_error = errno;
            close(fd);
            continue;
        }
        int original_flags = fcntl(fd, F_GETFL, 0);
        if (original_flags < 0 || fcntl(fd, F_SETFL, original_flags | O_NONBLOCK) < 0) {
            last_error = errno;
            close(fd);
            continue;
        }
        int result = connect(fd, address->ai_addr, address->ai_addrlen);
        if (result < 0 && errno == EINPROGRESS) {
            struct pollfd wait_fd = {.fd = fd, .events = POLLOUT};
            result = poll(&wait_fd, 1, timeout_ms);
            if (result > 0) {
                socklen_t error_length = sizeof last_error;
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &last_error, &error_length) < 0)
                    last_error = errno;
                result = last_error == 0 ? 0 : -1;
            } else {
                last_error = result == 0 ? ETIMEDOUT : errno;
                result = -1;
            }
        } else if (result < 0) {
            last_error = errno;
        }
        if (result == 0 && fcntl(fd, F_SETFL, original_flags) == 0) {
            connected = fd;
            break;
        }
        if (result == 0) last_error = errno;
        close(fd);
    }
    freeaddrinfo(addresses);
    if (connected < 0) errno = last_error;
    return connected;
}

int sp_client_auth(int fd, const char *token) {
    if (!token || strlen(token) != SP_AUTH_TOKEN_SIZE) {
        errno = EINVAL;
        return -1;
    }
    if (sp_send_packet(fd, SP_OP_AUTH_REQ, 0, token, SP_AUTH_TOKEN_SIZE) < 0)
        return -1;
    sp_packet response;
    int result = sp_recv_packet(fd, &response);
    if (result != SP_RECV_OK) {
        sp_packet_free(&response);
        return -1;
    }
    int accepted = response.opcode == SP_OP_AUTH_RESP && response.flags == 0 &&
                   response.length == 2 &&
                   sp_get_u16(response.payload) == SP_STATUS_OK;
    sp_packet_free(&response);
    if (!accepted) errno = EACCES;
    return accepted ? 0 : -1;
}

int sp_send_all(int fd, const void *buffer, size_t length) {
    const uint8_t *bytes = buffer;
    size_t sent = 0;
    while (sent < length) {
        ssize_t count = send(fd, bytes + sent, length - sent, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        sent += (size_t)count;
    }
    return 0;
}

int sp_recv_all(int fd, void *buffer, size_t length) {
    uint8_t *bytes = buffer;
    size_t received = 0;
    while (received < length) {
        ssize_t count = recv(fd, bytes + received, length - received, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count == 0) {
            if (received == 0) return SP_RECV_CLOSED;
            errno = ECONNRESET;
            return SP_RECV_ERROR;
        }
        if (count < 0) return SP_RECV_ERROR;
        received += (size_t)count;
    }
    return SP_RECV_OK;
}

int sp_encode_packet(uint16_t opcode, uint16_t flags, const void *payload,
                     uint32_t length, uint8_t **wire, size_t *wire_length) {
    if (!wire || !wire_length || flags != 0 || length > SP_MAX_PAYLOAD ||
        (length && !payload)) {
        errno = EINVAL;
        return -1;
    }
    size_t total = SP_HEADER_SIZE + (size_t)length;
    uint8_t *packet = calloc(1, total);
    if (!packet) return -1;
    sp_put_u32(packet + SP_LENGTH_OFFSET, length);
    sp_put_u16(packet + SP_OPCODE_OFFSET, opcode);
    sp_put_u16(packet + SP_FLAGS_OFFSET, flags);
    if (length) memcpy(packet + SP_PAYLOAD_OFFSET, payload, length);
    sp_put_u32(packet + SP_CHECKSUM_OFFSET, packet_crc(packet, length));
    *wire = packet;
    *wire_length = total;
    return 0;
}

int sp_send_packet(int fd, uint16_t opcode, uint16_t flags,
                   const void *payload, uint32_t length) {
    uint8_t *wire = NULL;
    size_t wire_length = 0;
    if (sp_encode_packet(opcode, flags, payload, length, &wire, &wire_length) < 0)
        return -1;
    int result = sp_send_all(fd, wire, wire_length);
    free(wire);
    return result;
}

int sp_recv_packet(int fd, sp_packet *packet) {
    if (!packet) {
        errno = EINVAL;
        return SP_RECV_ERROR;
    }
    memset(packet, 0, sizeof *packet);
    uint8_t header[SP_HEADER_SIZE];
    int result = sp_recv_all(fd, header, sizeof header);
    if (result != SP_RECV_OK) return result;
    packet->length = sp_get_u32(header + SP_LENGTH_OFFSET);
    packet->opcode = sp_get_u16(header + SP_OPCODE_OFFSET);
    packet->flags = sp_get_u16(header + SP_FLAGS_OFFSET);
    if (packet->length > SP_MAX_PAYLOAD) return SP_RECV_INVALID;
    if (packet->length) {
        packet->payload = malloc(packet->length);
        if (!packet->payload) return SP_RECV_ERROR;
        result = sp_recv_all(fd, packet->payload, packet->length);
        if (result != SP_RECV_OK) {
            sp_packet_free(packet);
            return result == SP_RECV_CLOSED ? SP_RECV_ERROR : result;
        }
    }
    uint32_t expected = sp_get_u32(header + SP_CHECKSUM_OFFSET);
    uint32_t actual = packet_crc_parts(header, packet->payload, packet->length);
    if (expected != actual) return SP_RECV_CHECKSUM_ERROR;
    return packet->flags == 0 ? SP_RECV_OK : SP_RECV_INVALID;
}

void sp_packet_free(sp_packet *packet) {
    if (!packet) return;
    free(packet->payload);
    memset(packet, 0, sizeof *packet);
}

const char *sp_status_name(uint16_t status) {
    switch (status) {
        case SP_STATUS_OK: return "OK";
        case SP_STATUS_ALTERNATIVE: return "ALTERNATIVE";
        case SP_STATUS_STALE: return "STALE";
        case SP_STATUS_CLOSED: return "CLOSED";
        case SP_STATUS_LIMIT: return "LIMIT";
        case SP_STATUS_NONE: return "NONE";
        case SP_STATUS_INVALID: return "INVALID";
        case SP_STATUS_AUTH: return "AUTH";
        case SP_STATUS_CHECKSUM: return "CHECKSUM";
        case SP_STATUS_TIMEOUT: return "TIMEOUT";
        case SP_STATUS_BUSY: return "BUSY";
        default: return "INTERNAL";
    }
}

void sp_log(const char *level, const char *format, ...) {
    char message[1024];
    char line[1200];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(message, sizeof message, format, args);
    va_end(args);
    if (n < 0) return;
    int size = snprintf(line, sizeof line, "[spaceflow][%s] %s\n",
                        level ? level : "INFO", message);
    if (size < 0) return;
    size_t length = (size_t)size < sizeof line ? (size_t)size : sizeof line - 1;
    (void)write(STDERR_FILENO, line, length);
}
