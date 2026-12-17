#ifndef SPACEFLOW_PROTOCOL_H
#define SPACEFLOW_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>

#define SP_HEADER_SIZE 12u
#define SP_LENGTH_OFFSET 0u
#define SP_OPCODE_OFFSET 4u
#define SP_FLAGS_OFFSET 6u
#define SP_CHECKSUM_OFFSET 8u
#define SP_PAYLOAD_OFFSET 12u
#define SP_MAX_PAYLOAD (64u * 1024u)
#define SP_AUTH_TOKEN_SIZE 32u
#define SP_HOLD_FIXED_SIZE 16u
#define SP_ORDER_FIXED_SIZE 10u
#define SP_RESULT_FIXED_SIZE 4u
#define SP_STATS_PAYLOAD_SIZE 50u
#define SP_DEFAULT_TIMEOUT_MS 5000

/* Wire header: length:u32, opcode:u16, flags:u16, CRC32:u32, then payload. */

enum sp_opcode {
    SP_OP_AUTH_REQ = 0x0001,
    SP_OP_AUTH_RESP = 0x8001,
    SP_OP_HOLD_REQ = 0x0010,
    SP_OP_HOLD_RESP = 0x8010,
    SP_OP_CONFIRM_REQ = 0x0011,
    SP_OP_CONFIRM_RESP = 0x8011,
    SP_OP_CANCEL_REQ = 0x0012,
    SP_OP_CANCEL_RESP = 0x8012,
    SP_OP_STATS_REQ = 0x0020,
    SP_OP_STATS_RESP = 0x8020,
    SP_OP_ERROR_RESP = 0x80ff
};

enum sp_status {
    SP_STATUS_OK = 0,
    SP_STATUS_ALTERNATIVE = 1,
    SP_STATUS_STALE = 2,
    SP_STATUS_CLOSED = 3,
    SP_STATUS_LIMIT = 4,
    SP_STATUS_NONE = 5,
    SP_STATUS_INVALID = 6,
    SP_STATUS_AUTH = 7,
    SP_STATUS_CHECKSUM = 8,
    SP_STATUS_TIMEOUT = 9,
    SP_STATUS_INTERNAL = 10,
    SP_STATUS_BUSY = 11
};

enum sp_receive_result {
    SP_RECV_ERROR = -1,
    SP_RECV_CHECKSUM_ERROR = -2,
    SP_RECV_INVALID = -3,
    SP_RECV_CLOSED = 0,
    SP_RECV_OK = 1
};

typedef struct {
    uint16_t opcode;
    uint16_t flags;
    uint32_t length;
    uint8_t *payload;
} sp_packet;

int sp_set_socket_timeouts(int fd, int timeout_ms);
int sp_connect_tcp(const char *host, uint16_t port, int timeout_ms);
int sp_client_auth(int fd, const char *token);
int sp_send_all(int fd, const void *buffer, size_t length);
int sp_recv_all(int fd, void *buffer, size_t length);
int sp_encode_packet(uint16_t opcode, uint16_t flags, const void *payload,
                     uint32_t length, uint8_t **wire, size_t *wire_length);
int sp_send_packet(int fd, uint16_t opcode, uint16_t flags,
                   const void *payload, uint32_t length);
int sp_recv_packet(int fd, sp_packet *packet);
void sp_packet_free(sp_packet *packet);

uint16_t sp_get_u16(const uint8_t *value);
uint32_t sp_get_u32(const uint8_t *value);
uint64_t sp_get_u64(const uint8_t *value);
void sp_put_u16(uint8_t *out, uint16_t value);
void sp_put_u32(uint8_t *out, uint32_t value);
void sp_put_u64(uint8_t *out, uint64_t value);
const char *sp_status_name(uint16_t status);
void sp_log(const char *level, const char *format, ...);

#endif
