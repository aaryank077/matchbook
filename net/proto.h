/*
 * Order-entry wire protocol (see net/PROTOCOL.md for the tables and hex dumps).
 *
 * Every frame is a big-endian u16 length (the bytes after the length field),
 * a u8 type, then a fixed-size body for that type. A frame is at most
 * NET_MAX_FRAME bytes including the length field. Every message type has
 * exactly one valid length, so a frame whose length doesn't match its type is
 * a protocol error, the same rule the ITCH decoder applies.
 *
 * This layer only turns bytes into structs and back. Who may send what, and
 * when, is the session layer's job: the codec decodes server-to-client
 * messages too, so clients, the load generator and tests can share it.
 */
#ifndef MB_NET_PROTO_H
#define MB_NET_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define NET_MAX_FRAME 512                /* whole frame, length field included */
#define NET_LEN_FIELD 2
#define NET_MAX_LEN (NET_MAX_FRAME - NET_LEN_FIELD) /* largest legal length value */
#define NET_SYMBOL_LEN 8
#define NET_SESSION_LEN 8
#define NET_SECRET_LEN 16

typedef enum {
    NET_LOGIN = 'L',      /* C->S */
    NET_LOGIN_ACK = 'A',  /* S->C */
    NET_NEW_ORDER = 'O',  /* C->S */
    NET_CANCEL = 'X',     /* C->S */
    NET_REPLACE = 'R',    /* C->S */
    NET_ORDER_ACK = 'K',  /* S->C */
    NET_REJECT = 'J',     /* S->C */
    NET_FILL = 'F',       /* S->C */
    NET_CANCEL_ACK = 'C', /* S->C */
    NET_HEARTBEAT = 'H',  /* both, unsequenced */
    NET_LOGOUT = 'Q',     /* both, unsequenced */
} net_type;

/* Body sizes in bytes, after the type byte. */
enum {
    NET_LOGIN_BODY = 28,
    NET_LOGIN_ACK_BODY = 9,
    NET_NEW_ORDER_BODY = 34,
    NET_CANCEL_BODY = 12,
    NET_REPLACE_BODY = 32,
    NET_ORDER_ACK_BODY = 28,
    NET_REJECT_BODY = 13,
    NET_FILL_BODY = 36,
    NET_CANCEL_ACK_BODY = 12,
    NET_HEARTBEAT_BODY = 0,
    NET_LOGOUT_BODY = 1,
};

/* Reject.reason */
typedef enum {
    NET_REJ_PROTO = 1,         /* malformed frame or field; the session is closed */
    NET_REJ_SEQ_GAP = 2,       /* client seq skipped ahead; the session is closed */
    NET_REJ_BAD_SYMBOL = 3,
    NET_REJ_BAD_QTY = 4,
    NET_REJ_BAD_PRICE = 5,
    NET_REJ_UNKNOWN_ORDER = 6, /* cancel/replace of an order that isn't live */
    NET_REJ_RATE_LIMIT = 7,
    NET_REJ_BUSY = 8,          /* engine queue full (backpressure) */
    NET_REJ_INTERNAL = 9,
    NET_REJ_DUP_ID = 10,       /* cl_ord_id already used in this session */
} net_reject_reason;

/* LoginAck.status */
typedef enum {
    NET_LOGIN_OK = 0,
    NET_LOGIN_BAD_CREDENTIALS = 1,
    NET_LOGIN_ALREADY_LOGGED_IN = 2, /* the session is live on another connection */
    NET_LOGIN_GAP_TOO_OLD = 3,       /* missed server messages fell out of the replay ring */
    NET_LOGIN_SEQ_AHEAD = 4,         /* client expects a server seq the server never sent */
} net_login_status;

/* Logout.reason */
typedef enum {
    NET_LOGOUT_USER = 0,
    NET_LOGOUT_SHUTDOWN = 1,
    NET_LOGOUT_HEARTBEAT_TIMEOUT = 2,
    NET_LOGOUT_SLOW_CONSUMER = 3,
    NET_LOGOUT_PROTOCOL_ERROR = 4,
} net_logout_reason;

#define NET_SIDE_BUY 'B'
#define NET_SIDE_SELL 'S'
#define NET_TIF_DAY 'D'
#define NET_TIF_IOC 'I'

typedef struct net_login {
    char session_id[NET_SESSION_LEN];
    uint8_t secret[NET_SECRET_LEN];
    uint32_t next_expected_server_seq;
} net_login;

typedef struct net_login_ack {
    uint8_t status; /* net_login_status */
    uint32_t next_expected_client_seq;
    uint32_t server_seq; /* seq of the server's next sequenced message */
} net_login_ack;

typedef struct net_new_order {
    uint32_t seq;
    uint64_t cl_ord_id;
    uint8_t side; /* 'B' or 'S' */
    char symbol[NET_SYMBOL_LEN];
    uint32_t qty;
    int64_t price; /* 4 implied decimals */
    uint8_t tif;   /* 'D' or 'I' */
} net_new_order;

typedef struct net_cancel {
    uint32_t seq;
    uint64_t cl_ord_id;
} net_cancel;

typedef struct net_replace {
    uint32_t seq;
    uint64_t cl_ord_id;
    uint64_t new_cl_ord_id;
    uint32_t qty; /* new total open quantity */
    int64_t price;
} net_replace;

typedef struct net_order_ack {
    uint32_t seq;
    uint64_t cl_ord_id;
    uint64_t order_id;
    uint64_t ts_ns;
} net_order_ack;

typedef struct net_reject {
    uint32_t seq;
    uint64_t cl_ord_id; /* 0 when the reject isn't about an order */
    uint8_t reason;     /* net_reject_reason */
} net_reject;

typedef struct net_fill {
    uint32_t seq;
    uint64_t cl_ord_id;
    uint32_t exec_qty;
    int64_t exec_price;
    uint32_t leaves_qty;
    uint64_t match_id;
} net_fill;

typedef struct net_cancel_ack {
    uint32_t seq;
    uint64_t cl_ord_id;
} net_cancel_ack;

typedef struct net_logout {
    uint8_t reason; /* net_logout_reason */
} net_logout;

typedef struct net_msg {
    uint8_t type; /* net_type */
    union {
        net_login login;
        net_login_ack login_ack;
        net_new_order new_order;
        net_cancel cancel;
        net_replace replace;
        net_order_ack order_ack;
        net_reject reject;
        net_fill fill;
        net_cancel_ack cancel_ack;
        net_logout logout;
    } u;
} net_msg;

/* Results of net_parse_frame and net_reader_next. Errors are negative. */
typedef enum {
    NET_NEED_MORE = 0,    /* no complete frame yet */
    NET_MSG = 1,          /* one message decoded */
    NET_E_LEN_ZERO = -1,  /* length field is 0 */
    NET_E_LEN_MAX = -2,   /* length field above NET_MAX_LEN */
    NET_E_TYPE = -3,      /* unknown type byte */
    NET_E_BODY_LEN = -4,  /* length doesn't match the type's body size */
} net_result;

/* Body size for a type, or -1 if the type is unknown. */
int net_body_size(uint8_t type);

/*
 * Decodes the frame at the start of buf[0..n). On NET_MSG fills *out and sets
 * *frame_len to the bytes it used. Errors are reported as soon as the bytes
 * that prove them have arrived (the length field, then the type byte), without
 * waiting for the rest of the frame, so a peer can't make the server hold a
 * bogus frame open.
 */
net_result net_parse_frame(const uint8_t *buf, size_t n, size_t *frame_len, net_msg *out);

/* Encodes m as a frame into out. Returns the frame length, or 0 if the type is unknown or cap is too small. */
size_t net_encode(const net_msg *m, uint8_t *out, size_t cap);

/*
 * Field checks that don't need session or engine state, for client-to-server
 * order messages. Returns 0 if the message is acceptable, else a
 * net_reject_reason. A side or tif byte outside its enum is NET_REJ_PROTO.
 * Symbols must be 1 to 8 of [A-Z0-9.], left-aligned and space-padded.
 * Prices must be positive; whether a price is on the tick grid is the
 * gateway's call, per symbol.
 */
uint8_t net_validate(const net_msg *m);

/* Whether the message carries a session sequence number as its first body field. */
int net_is_sequenced(uint8_t type);
/* The seq of a sequenced message, 0 otherwise. */
uint32_t net_msg_seq(const net_msg *m);

const char *net_result_str(net_result r);
const char *net_reject_str(uint8_t reason);

#endif
