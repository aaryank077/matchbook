#include "proto.h"

#include <string.h>

#include "be.h"

int net_body_size(uint8_t type) {
    switch (type) {
        case NET_LOGIN: return NET_LOGIN_BODY;
        case NET_LOGIN_ACK: return NET_LOGIN_ACK_BODY;
        case NET_NEW_ORDER: return NET_NEW_ORDER_BODY;
        case NET_CANCEL: return NET_CANCEL_BODY;
        case NET_REPLACE: return NET_REPLACE_BODY;
        case NET_ORDER_ACK: return NET_ORDER_ACK_BODY;
        case NET_REJECT: return NET_REJECT_BODY;
        case NET_FILL: return NET_FILL_BODY;
        case NET_CANCEL_ACK: return NET_CANCEL_ACK_BODY;
        case NET_HEARTBEAT: return NET_HEARTBEAT_BODY;
        case NET_LOGOUT: return NET_LOGOUT_BODY;
        default: return -1;
    }
}

int net_is_sequenced(uint8_t type) {
    switch (type) {
        case NET_NEW_ORDER:
        case NET_CANCEL:
        case NET_REPLACE:
        case NET_ORDER_ACK:
        case NET_REJECT:
        case NET_FILL:
        case NET_CANCEL_ACK: return 1;
        default: return 0;
    }
}

uint32_t net_msg_seq(const net_msg *m) {
    switch (m->type) {
        case NET_NEW_ORDER: return m->u.new_order.seq;
        case NET_CANCEL: return m->u.cancel.seq;
        case NET_REPLACE: return m->u.replace.seq;
        case NET_ORDER_ACK: return m->u.order_ack.seq;
        case NET_REJECT: return m->u.reject.seq;
        case NET_FILL: return m->u.fill.seq;
        case NET_CANCEL_ACK: return m->u.cancel_ack.seq;
        default: return 0;
    }
}

/* Body decoders. b points at the first byte after the type; its size was already checked. */
static void decode_body(const uint8_t *b, net_msg *m) {
    switch (m->type) {
        case NET_LOGIN:
            memcpy(m->u.login.session_id, b, NET_SESSION_LEN);
            memcpy(m->u.login.secret, b + 8, NET_SECRET_LEN);
            m->u.login.next_expected_server_seq = get_be32(b + 24);
            break;
        case NET_LOGIN_ACK:
            m->u.login_ack.status = b[0];
            m->u.login_ack.next_expected_client_seq = get_be32(b + 1);
            m->u.login_ack.server_seq = get_be32(b + 5);
            break;
        case NET_NEW_ORDER:
            m->u.new_order.seq = get_be32(b);
            m->u.new_order.cl_ord_id = get_be64(b + 4);
            m->u.new_order.side = b[12];
            memcpy(m->u.new_order.symbol, b + 13, NET_SYMBOL_LEN);
            m->u.new_order.qty = get_be32(b + 21);
            m->u.new_order.price = (int64_t) get_be64(b + 25);
            m->u.new_order.tif = b[33];
            break;
        case NET_CANCEL:
            m->u.cancel.seq = get_be32(b);
            m->u.cancel.cl_ord_id = get_be64(b + 4);
            break;
        case NET_REPLACE:
            m->u.replace.seq = get_be32(b);
            m->u.replace.cl_ord_id = get_be64(b + 4);
            m->u.replace.new_cl_ord_id = get_be64(b + 12);
            m->u.replace.qty = get_be32(b + 20);
            m->u.replace.price = (int64_t) get_be64(b + 24);
            break;
        case NET_ORDER_ACK:
            m->u.order_ack.seq = get_be32(b);
            m->u.order_ack.cl_ord_id = get_be64(b + 4);
            m->u.order_ack.order_id = get_be64(b + 12);
            m->u.order_ack.ts_ns = get_be64(b + 20);
            break;
        case NET_REJECT:
            m->u.reject.seq = get_be32(b);
            m->u.reject.cl_ord_id = get_be64(b + 4);
            m->u.reject.reason = b[12];
            break;
        case NET_FILL:
            m->u.fill.seq = get_be32(b);
            m->u.fill.cl_ord_id = get_be64(b + 4);
            m->u.fill.exec_qty = get_be32(b + 12);
            m->u.fill.exec_price = (int64_t) get_be64(b + 16);
            m->u.fill.leaves_qty = get_be32(b + 24);
            m->u.fill.match_id = get_be64(b + 28);
            break;
        case NET_CANCEL_ACK:
            m->u.cancel_ack.seq = get_be32(b);
            m->u.cancel_ack.cl_ord_id = get_be64(b + 4);
            break;
        case NET_LOGOUT: m->u.logout.reason = b[0]; break;
        default: break; /* heartbeat: empty body */
    }
}

net_result net_parse_frame(const uint8_t *buf, size_t n, size_t *frame_len, net_msg *out) {
    if (n < NET_LEN_FIELD) return NET_NEED_MORE;
    const uint16_t len = get_be16(buf);
    if (len == 0) return NET_E_LEN_ZERO;
    if (len > NET_MAX_LEN) return NET_E_LEN_MAX;
    if (n < NET_LEN_FIELD + 1) return NET_NEED_MORE;
    const int body = net_body_size(buf[NET_LEN_FIELD]);
    if (body < 0) return NET_E_TYPE;
    if (len != (uint16_t) (1 + body)) return NET_E_BODY_LEN;
    const size_t total = NET_LEN_FIELD + (size_t) len;
    if (n < total) return NET_NEED_MORE;
    memset(out, 0, sizeof *out);
    out->type = buf[NET_LEN_FIELD];
    decode_body(buf + NET_LEN_FIELD + 1, out);
    *frame_len = total;
    return NET_MSG;
}

size_t net_encode(const net_msg *m, uint8_t *out, size_t cap) {
    const int body = net_body_size(m->type);
    if (body < 0) return 0;
    const size_t total = NET_LEN_FIELD + 1 + (size_t) body;
    if (cap < total) return 0;
    put_be16(out, (uint16_t) (1 + body));
    out[NET_LEN_FIELD] = m->type;
    uint8_t *b = out + NET_LEN_FIELD + 1;
    switch (m->type) {
        case NET_LOGIN:
            memcpy(b, m->u.login.session_id, NET_SESSION_LEN);
            memcpy(b + 8, m->u.login.secret, NET_SECRET_LEN);
            put_be32(b + 24, m->u.login.next_expected_server_seq);
            break;
        case NET_LOGIN_ACK:
            b[0] = m->u.login_ack.status;
            put_be32(b + 1, m->u.login_ack.next_expected_client_seq);
            put_be32(b + 5, m->u.login_ack.server_seq);
            break;
        case NET_NEW_ORDER:
            put_be32(b, m->u.new_order.seq);
            put_be64(b + 4, m->u.new_order.cl_ord_id);
            b[12] = m->u.new_order.side;
            memcpy(b + 13, m->u.new_order.symbol, NET_SYMBOL_LEN);
            put_be32(b + 21, m->u.new_order.qty);
            put_be64(b + 25, (uint64_t) m->u.new_order.price);
            b[33] = m->u.new_order.tif;
            break;
        case NET_CANCEL:
            put_be32(b, m->u.cancel.seq);
            put_be64(b + 4, m->u.cancel.cl_ord_id);
            break;
        case NET_REPLACE:
            put_be32(b, m->u.replace.seq);
            put_be64(b + 4, m->u.replace.cl_ord_id);
            put_be64(b + 12, m->u.replace.new_cl_ord_id);
            put_be32(b + 20, m->u.replace.qty);
            put_be64(b + 24, (uint64_t) m->u.replace.price);
            break;
        case NET_ORDER_ACK:
            put_be32(b, m->u.order_ack.seq);
            put_be64(b + 4, m->u.order_ack.cl_ord_id);
            put_be64(b + 12, m->u.order_ack.order_id);
            put_be64(b + 20, m->u.order_ack.ts_ns);
            break;
        case NET_REJECT:
            put_be32(b, m->u.reject.seq);
            put_be64(b + 4, m->u.reject.cl_ord_id);
            b[12] = m->u.reject.reason;
            break;
        case NET_FILL:
            put_be32(b, m->u.fill.seq);
            put_be64(b + 4, m->u.fill.cl_ord_id);
            put_be32(b + 12, m->u.fill.exec_qty);
            put_be64(b + 16, (uint64_t) m->u.fill.exec_price);
            put_be32(b + 24, m->u.fill.leaves_qty);
            put_be64(b + 28, m->u.fill.match_id);
            break;
        case NET_CANCEL_ACK:
            put_be32(b, m->u.cancel_ack.seq);
            put_be64(b + 4, m->u.cancel_ack.cl_ord_id);
            break;
        case NET_LOGOUT: b[0] = m->u.logout.reason; break;
        default: break;
    }
    return total;
}

static int symbol_ok(const char s[NET_SYMBOL_LEN]) {
    size_t n = 0;
    while (n < NET_SYMBOL_LEN && s[n] != ' ') {
        const char c = s[n];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.')) return 0;
        n++;
    }
    if (n == 0) return 0;
    for (size_t i = n; i < NET_SYMBOL_LEN; i++) {
        if (s[i] != ' ') return 0; /* embedded space, or junk after the padding */
    }
    return 1;
}

uint8_t net_validate(const net_msg *m) {
    switch (m->type) {
        case NET_NEW_ORDER: {
            const net_new_order *o = &m->u.new_order;
            if (o->side != NET_SIDE_BUY && o->side != NET_SIDE_SELL) return NET_REJ_PROTO;
            if (o->tif != NET_TIF_DAY && o->tif != NET_TIF_IOC) return NET_REJ_PROTO;
            if (!symbol_ok(o->symbol)) return NET_REJ_BAD_SYMBOL;
            if (o->qty == 0) return NET_REJ_BAD_QTY;
            if (o->price <= 0) return NET_REJ_BAD_PRICE;
            return 0;
        }
        case NET_REPLACE:
            if (m->u.replace.qty == 0) return NET_REJ_BAD_QTY;
            if (m->u.replace.price <= 0) return NET_REJ_BAD_PRICE;
            if (m->u.replace.new_cl_ord_id == m->u.replace.cl_ord_id) return NET_REJ_DUP_ID;
            return 0;
        default: return 0;
    }
}

const char *net_result_str(net_result r) {
    switch (r) {
        case NET_NEED_MORE: return "NEED_MORE";
        case NET_MSG: return "MSG";
        case NET_E_LEN_ZERO: return "LEN_ZERO";
        case NET_E_LEN_MAX: return "LEN_MAX";
        case NET_E_TYPE: return "TYPE";
        case NET_E_BODY_LEN: return "BODY_LEN";
    }
    return "?";
}

const char *net_reject_str(uint8_t reason) {
    switch (reason) {
        case NET_REJ_PROTO: return "PROTO";
        case NET_REJ_SEQ_GAP: return "SEQ_GAP";
        case NET_REJ_BAD_SYMBOL: return "BAD_SYMBOL";
        case NET_REJ_BAD_QTY: return "BAD_QTY";
        case NET_REJ_BAD_PRICE: return "BAD_PRICE";
        case NET_REJ_UNKNOWN_ORDER: return "UNKNOWN_ORDER";
        case NET_REJ_RATE_LIMIT: return "RATE_LIMIT";
        case NET_REJ_BUSY: return "BUSY";
        case NET_REJ_INTERNAL: return "INTERNAL";
        case NET_REJ_DUP_ID: return "DUP_ID";
        default: return "?";
    }
}
