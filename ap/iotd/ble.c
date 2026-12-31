/* Bluetooth: BGAPI over CPC endpoint 2 (or HCI over endpoint 14 with thread_ble), advertisements out as
 * newline-delimited JSON.
 *
 * BGAPI framing (little-endian 4-byte header, then payload):
 *   byte 0: msg_type (0x00 command/response, 0x80 event) | device_type 0x20 | len bits 10..8
 *   byte 1: len bits 7..0
 *   byte 2: class
 *   byte 3: method
 * The ids below are the GSDK 4.4.0 / Bluetooth 7.0 values from sl_bt_api.h written as
 * the 32-bit little-endian header with a zero length.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "iotd.h"

#define BGAPI_ID_MASK                 0xFFFF00F8u
#define CMD_SYSTEM_HELLO              0x00010020u
#define CMD_SYSTEM_GET_VERSION        0x1B010020u
#define CMD_SCANNER_SET_PARAMETERS    0x06050020u
#define CMD_SCANNER_START             0x03050020u
#define CMD_SCANNER_STOP              0x05050020u
#define EVT_SYSTEM_BOOT               0x000100A0u
#define EVT_SYSTEM_ERROR              0x060100A0u
#define EVT_SCANNER_LEGACY_REPORT     0x000500A0u
#define EVT_SCANNER_EXTENDED_REPORT   0x020500A0u

/* Scan settings: active scanning so scan responses arrive, 1M PHY, observation
 * mode (every advertiser, not only discoverable ones). Units of 0.625 ms.
 * Bluetooth alone always listens (window == interval). Zigbee or Thread beside it
 * shares the one 2.4 GHz front end, time-sliced by the RAIL scheduler: a scan that
 * never pauses leaves the 802.15.4 side no time to receive, so it hears nobody.
 * Then the window is 30 ms in every 100 ms. */
#define SCAN_MODE_ACTIVE      1
#define SCAN_INTERVAL         0x00A0  /* 100 ms */
#define SCAN_WINDOW_ALONE     0x00A0
#define SCAN_WINDOW_SHARED    0x0030
#define SCAN_PHY_1M           1
#define SCAN_DISCOVER_OBSERVE 2

/* HCI (the ot-rcp-ble image's Bluetooth controller on CPC endpoint 14): one H4 packet per CPC frame, the packet type
 * byte first. The controller is set up one command at a time, each sent after the previous one completed. */
#define H4_COMMAND 0x01
#define H4_ACL     0x02
#define H4_EVENT   0x04
#define HCI_OP(ogf, ocf)            ((uint16_t)((ogf) << 10 | (ocf)))
#define HCI_RESET                   HCI_OP(0x03, 0x0003)
#define HCI_SET_EVENT_MASK          HCI_OP(0x03, 0x0001)
#define HCI_READ_BD_ADDR            HCI_OP(0x04, 0x0009)
#define HCI_LE_SET_EVENT_MASK       HCI_OP(0x08, 0x0001)
#define HCI_LE_SET_SCAN_PARAMETERS  HCI_OP(0x08, 0x000B)
#define HCI_LE_SET_SCAN_ENABLE      HCI_OP(0x08, 0x000C)
#define HCI_LE_SET_EXT_SCAN_PARAMETERS HCI_OP(0x08, 0x0041)
#define HCI_LE_SET_EXT_SCAN_ENABLE  HCI_OP(0x08, 0x0042)
#define HCI_EVT_COMMAND_COMPLETE    0x0E
#define HCI_EVT_COMMAND_STATUS      0x0F
#define HCI_EVT_HARDWARE_ERROR      0x10
#define HCI_EVT_LE_META             0x3E
#define HCI_LE_ADVERTISING_REPORT   0x02
#define HCI_LE_EXT_ADVERTISING_REPORT 0x0D
#define HCI_STATUS_UNKNOWN_COMMAND  0x01
#define HCI_COMMAND_TIMEOUT_MS      2000

/* The scanner's set-up over BGAPI: one command at a time, each sent after the radio answered the previous one. More at
 * once can lose one, and a lost scanner_start leaves the radio silent. */
static const uint32_t scan_steps[] = { CMD_SYSTEM_GET_VERSION, CMD_SCANNER_STOP, CMD_SCANNER_SET_PARAMETERS, CMD_SCANNER_START };
#define SCAN_STEPS                  ((int)(sizeof(scan_steps) / sizeof(scan_steps[0])))
#define SCAN_COMMAND_TIMEOUT_MS     2000

#define MAX_CLIENTS      16
#define CLIENT_BUF       (128 * 1024)
#define EP_RETRY_MS      500
#define STATS_PERIOD_MS  60000

static struct {
    int listen_fd;
    int listen_idx;
    struct client clients[MAX_CLIENTS];
    int client_idx[MAX_CLIENTS];
    struct uplink up;            /* ble_connect */
    int up_idx;
    cpc_endpoint_t ep;
    int ep_fd;
    int ep_idx;
    bool ep_open;
    unsigned ep_generation;
    uint64_t ep_next_try;
    bool ep_failure_logged;
    uint64_t stats_at;
    unsigned long adverts, legacy, extended, boots, events_other, dropped;
    uint16_t scan_window;        /* SCAN_WINDOW_* */
    bool scan_paused;            /* ble_scan_pause: no scan is set up until ble_scan_resume */
    int stops_pending;           /* scanner_stop commands the radio has not answered */
    int scan_step;               /* index into scan_steps of the command awaiting its answer; -1: none */
    uint64_t scan_sent_at;
    bool hci;                    /* thread_ble: HCI on endpoint 14 instead of BGAPI on endpoint 2 */
    int hci_step;                /* index into the set-up sequence; -1: scanning (or not started) */
    bool hci_legacy;             /* the controller refused the extended scan commands */
    uint16_t hci_pending;        /* opcode awaiting its completion; 0: none */
    uint64_t hci_sent_at;
    uint8_t rx[SL_CPC_READ_MINIMUM_SIZE];
} B;

static int clients_connected(void)
{
    int n = uplink_up(&B.up);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        n += B.clients[i].fd >= 0;
    }
    return n;
}

static int bgapi_send(uint32_t id, const uint8_t *payload, size_t len)
{
    uint8_t buf[4 + 64];
    if (len > 64) {
        return -1;
    }
    uint32_t hdr = id | ((uint32_t)(len & 0xFF) << 8) | ((uint32_t)(len >> 8) & 7);
    buf[0] = (uint8_t)hdr;
    buf[1] = (uint8_t)(hdr >> 8);
    buf[2] = (uint8_t)(hdr >> 16);
    buf[3] = (uint8_t)(hdr >> 24);
    memcpy(buf + 4, payload, len);
    ssize_t w = cpc_write_endpoint(B.ep, buf, 4 + len, CPC_ENDPOINT_WRITE_FLAG_NONE);
    if (w != (ssize_t)(4 + len)) {
        LOGE("ble: cpc_write_endpoint: %zd", w);
        link_request_down("ble write failed");
        return -1;
    }
    log_hex(LVL_DEBUG, "ble: tx", buf, 4 + len);
    return 0;
}

static void scan_stop(void)
{
    if (bgapi_send(CMD_SCANNER_STOP, NULL, 0) == 0) {
        B.stops_pending++;
    }
}

static void scan_send_step(uint64_t now)
{
    B.scan_sent_at = now;
    switch (scan_steps[B.scan_step]) {
    case CMD_SCANNER_STOP:
        scan_stop(); /* harmless if not scanning */
        break;
    case CMD_SCANNER_SET_PARAMETERS: {
        uint8_t p[5] = { SCAN_MODE_ACTIVE, SCAN_INTERVAL & 0xFF, SCAN_INTERVAL >> 8,
                         B.scan_window & 0xFF, B.scan_window >> 8 };
        bgapi_send(CMD_SCANNER_SET_PARAMETERS, p, sizeof(p));
        break;
    }
    case CMD_SCANNER_START: {
        uint8_t s[2] = { SCAN_PHY_1M, SCAN_DISCOVER_OBSERVE };
        bgapi_send(CMD_SCANNER_START, s, sizeof(s));
        break;
    }
    default:
        bgapi_send(scan_steps[B.scan_step], NULL, 0);
        break;
    }
}

static void scan_setup(uint64_t now)
{
    if (B.scan_paused) {
        return;
    }
    LOGI("ble: configuring scanner: active, 1M PHY, interval %u window %u (x0.625 ms), observation",
         SCAN_INTERVAL, B.scan_window);
    B.stops_pending = 0;
    B.scan_step = 0;
    scan_send_step(now);
}

/* The radio answered a command: send the next one of the set-up. */
static void scan_answered(uint64_t now, uint32_t id)
{
    if (B.scan_step < 0 || scan_steps[B.scan_step] != id) {
        return;
    }
    if (++B.scan_step == SCAN_STEPS) {
        B.scan_step = -1;
        return;
    }
    scan_send_step(now);
}

void ble_scan_pause(void)
{
    if (B.scan_paused || B.hci || !B.ep_open) {
        return;
    }
    B.scan_paused = true;
    B.scan_step = -1;
    scan_stop();
}

bool ble_scan_paused(void)
{
    return !B.ep_open || B.stops_pending == 0;
}

void ble_scan_resume(void)
{
    if (!B.scan_paused) {
        return;
    }
    B.scan_paused = false;
    if (B.ep_open) {
        scan_setup(now_ms());
    }
}

static int hci_send(uint16_t op, const uint8_t *payload, size_t len)
{
    uint8_t buf[4 + 16];
    if (len > 16) {
        return -1;
    }
    buf[0] = H4_COMMAND;
    buf[1] = (uint8_t)op;
    buf[2] = (uint8_t)(op >> 8);
    buf[3] = (uint8_t)len;
    memcpy(buf + 4, payload, len);
    ssize_t w = cpc_write_endpoint(B.ep, buf, 4 + len, CPC_ENDPOINT_WRITE_FLAG_NONE);
    if (w != (ssize_t)(4 + len)) {
        LOGE("ble: cpc_write_endpoint: %zd", w);
        link_request_down("ble write failed");
        return -1;
    }
    log_hex(LVL_DEBUG, "ble: hci tx", buf, 4 + len);
    return 0;
}

static void put_le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/* The HCI set-up sequence, the same scan as the BGAPI path: reset, events (LE Meta; the LE advertising and extended
 * advertising reports), the controller's address for the log, then active scanning on 1M without duplicate
 * filtering, extended where the controller has it. */
static void hci_send_step(uint64_t now)
{
    uint8_t p[16];
    size_t n = 0;
    uint16_t op;
    switch (B.hci_step) {
    case 0:
        op = HCI_RESET;
        break;
    case 1:
        op = HCI_SET_EVENT_MASK;
        put_le64(p, 0x20001FFFFFFFFFFFull); /* the default mask plus bit 61, LE Meta */
        n = 8;
        break;
    case 2:
        op = HCI_LE_SET_EVENT_MASK;
        put_le64(p, (1u << (HCI_LE_ADVERTISING_REPORT - 1)) | (1u << (HCI_LE_EXT_ADVERTISING_REPORT - 1)));
        n = 8;
        break;
    case 3:
        op = HCI_READ_BD_ADDR;
        break;
    case 4:
        if (B.hci_legacy) {
            op = HCI_LE_SET_SCAN_PARAMETERS;
            uint8_t q[7] = { SCAN_MODE_ACTIVE, SCAN_INTERVAL & 0xFF, SCAN_INTERVAL >> 8, B.scan_window & 0xFF,
                             B.scan_window >> 8, 0 /* own address public */, 0 /* accept all */ };
            memcpy(p, q, sizeof(q));
            n = sizeof(q);
        } else {
            op = HCI_LE_SET_EXT_SCAN_PARAMETERS;
            uint8_t q[8] = { 0 /* own address public */, 0 /* accept all */, 0x01 /* 1M */, SCAN_MODE_ACTIVE,
                             SCAN_INTERVAL & 0xFF, SCAN_INTERVAL >> 8, B.scan_window & 0xFF, B.scan_window >> 8 };
            memcpy(p, q, sizeof(q));
            n = sizeof(q);
        }
        break;
    case 5:
        if (B.hci_legacy) {
            op = HCI_LE_SET_SCAN_ENABLE;
            uint8_t q[2] = { 1, 0 /* report duplicates */ };
            memcpy(p, q, sizeof(q));
            n = sizeof(q);
        } else {
            op = HCI_LE_SET_EXT_SCAN_ENABLE;
            uint8_t q[6] = { 1, 0 /* report duplicates */, 0, 0 /* no duration */, 0, 0 /* no period */ };
            memcpy(p, q, sizeof(q));
            n = sizeof(q);
        }
        break;
    default:
        B.hci_step = -1;
        B.hci_pending = 0;
        return;
    }
    B.hci_pending = op;
    B.hci_sent_at = now;
    hci_send(op, p, n);
}

static void hci_setup(uint64_t now)
{
    LOGI("ble: configuring the HCI controller: active scanning, 1M PHY, interval %u window %u (x0.625 ms)",
         SCAN_INTERVAL, B.scan_window);
    B.hci_step = 0;
    B.hci_legacy = false;
    hci_send_step(now);
}

/* The completion (or failed status) of the pending set-up command. */
static void hci_completed(uint64_t now, uint16_t op, unsigned status, const uint8_t *rp, size_t rlen)
{
    if (op != B.hci_pending || B.hci_step < 0) {
        return;
    }
    B.hci_pending = 0;
    if (status != 0) {
        if (B.hci_step == 4 && !B.hci_legacy && status == HCI_STATUS_UNKNOWN_COMMAND) {
            LOGI("ble: no extended scanning in this controller, scanning with the legacy commands");
            B.hci_legacy = true;
            hci_send_step(now);
            return;
        }
        if (B.hci_step >= 4) {
            LOGE("ble: HCI command 0x%04x failed with status 0x%02x: not scanning", op, status);
            B.hci_step = -1;
            return;
        }
        LOGW("ble: HCI command 0x%04x failed with status 0x%02x", op, status);
    } else if (op == HCI_READ_BD_ADDR && rlen >= 6) {
        LOGI("ble: HCI controller address %02x:%02x:%02x:%02x:%02x:%02x", rp[5], rp[4], rp[3], rp[2], rp[1], rp[0]);
    }
    if (B.hci_step == 5) {
        LOGI("ble: scanning (%s HCI scan)", B.hci_legacy ? "legacy" : "extended");
        B.hci_step = -1;
        return;
    }
    B.hci_step++;
    hci_send_step(now);
}

static void ep_close(void)
{
    if (B.ep_open) {
        cpc_close_endpoint(&B.ep);
        B.ep_open = false;
        B.ep_fd = -1;
        B.scan_step = -1;
    }
}

static void ep_try_open(uint64_t now)
{
    if (B.ep_open || !link_up() || now < B.ep_next_try) {
        return;
    }
    int id = B.hci ? IOTD_BLE_HCI_ENDPOINT : IOTD_BLE_ENDPOINT;
    int fd = cpc_open_endpoint(link_handle(), &B.ep, (uint8_t)id, 1);
    if (fd < 0) {
        if (!B.ep_failure_logged) {
            LOGI("ble: open endpoint %d failed: %d, retrying", id, fd);
            B.ep_failure_logged = true;
        }
        B.ep_next_try = now + EP_RETRY_MS;
        return;
    }
    B.ep_fd = fd;
    B.ep_open = true;
    B.stops_pending = 0;
    B.ep_failure_logged = false;
    B.ep_generation = link_generation();
    LOGI("ble: endpoint %d open (fd %d)", id, fd);
    if (B.hci) {
        hci_setup(now);
    } else {
        scan_setup(now);
    }
}

int ble_init(const struct config *c)
{
    memset(&B, 0, sizeof(B));
    B.hci = c->thread_enabled && c->thread_ble;
    B.scan_window = c->zigbee_enabled || c->thread_enabled ? SCAN_WINDOW_SHARED : SCAN_WINDOW_ALONE;
    B.hci_step = -1;
    B.scan_step = -1;
    B.ep_fd = -1;
    B.listen_idx = -1;
    B.ep_idx = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_init(&B.clients[i], CLIENT_BUF);
        B.client_idx[i] = -1;
    }
    uplink_init(&B.up, CLIENT_BUF, c->ble_connect, "ble");
    B.up_idx = -1;
    B.listen_fd = -1;
    if (c->ble_port > 0) {
        B.listen_fd = net_listen(c->ble_port);
        if (B.listen_fd < 0) {
            return -1;
        }
        LOGI("ble: advertisement stream on TCP port %d", c->ble_port);
    }
    if (B.up.to[0]) {
        LOGI("ble: advertisement stream to %s", B.up.to);
    } else if (B.listen_fd < 0 && c->api_port <= 0) {
        LOGE("ble: ble_port and api_port are 0 and there is no ble_connect: nowhere to send advertisements");
        return -1;
    }
    return 0;
}

void ble_link_down(void)
{
    ep_close();
    B.ep_next_try = 0;
}

static void broadcast(uint64_t now, const char *line, size_t n)
{
    if (uplink_up(&B.up)) {
        unsigned before = B.up.c.dropped;
        if (client_queue(&B.up.c, (const uint8_t *)line, n, true) < 0 || client_flush(&B.up.c) < 0) {
            uplink_close(&B.up, now, "closed", false);
        } else if (B.up.c.dropped != before) {
            B.dropped += B.up.c.dropped - before;
            if ((B.up.c.dropped & (B.up.c.dropped - 1)) == 0) {
                LOGW("ble: stream to %s is slow, %u records dropped so far", B.up.to, B.up.c.dropped);
            }
        }
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &B.clients[i];
        if (c->fd < 0) {
            continue;
        }
        unsigned before = c->dropped;
        if (client_queue(c, (const uint8_t *)line, n, true) < 0 || client_flush(c) < 0) {
            LOGI("ble: client fd %d closed", c->fd);
            client_close(c);
            continue;
        }
        if (c->dropped != before) {
            B.dropped += c->dropped - before;
            if ((c->dropped & (c->dropped - 1)) == 0) { /* log at 1, 2, 4, 8, ... */
                LOGW("ble: client fd %d is slow, %u records dropped so far", c->fd, c->dropped);
            }
        }
    }
}

static const char *b2s(bool b) { return b ? "true" : "false"; }

/* Emit one JSON record. addr is the 6-byte little-endian bd_addr. */
static void emit_record(uint64_t now, uint8_t flags, const uint8_t *addr, uint8_t addr_type, int8_t rssi,
                        uint8_t channel, bool extended, int tx_power, int data_status, const uint8_t *data,
                        size_t dlen)
{
    char line[1024];
    size_t off = 0;
    off += (size_t)snprintf(line + off, sizeof(line) - off,
                            "{\"ts_ms\":%llu,\"address\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"address_type\":%u,"
                            "\"rssi\":%d,\"channel\":%u,\"connectable\":%s,\"scannable\":%s,\"directed\":%s,"
                            "\"scan_response\":%s,\"extended\":%s",
                            (unsigned long long)now, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], addr_type,
                            rssi, channel, b2s(flags & 1), b2s(flags & 2), b2s(flags & 4), b2s(flags & 8),
                            b2s(extended));
    if (extended) {
        off += (size_t)snprintf(line + off, sizeof(line) - off, ",\"tx_power\":%d,\"data_status\":%d", tx_power,
                                data_status);
    }
    off += (size_t)snprintf(line + off, sizeof(line) - off, ",\"data\":\"");
    for (size_t i = 0; i < dlen && off + 4 < sizeof(line); i++) {
        off += (size_t)snprintf(line + off, sizeof(line) - off, "%02x", data[i]);
    }
    off += (size_t)snprintf(line + off, sizeof(line) - off, "\"}\n");
    if (off >= sizeof(line)) {
        return;
    }
    B.adverts++;
    broadcast(now, line, off);
    api_advert(now, addr, addr_type, rssi, data, dlen);
}

static void handle_message(uint64_t now, uint32_t id, const uint8_t *p, size_t len)
{
    switch (id) {
    case EVT_SYSTEM_BOOT:
        B.boots++;
        if (len >= 8) {
            LOGI("ble: system_boot: Bluetooth stack %u.%u.%u build %u", p[0] | (p[1] << 8), p[2] | (p[3] << 8),
                 p[4] | (p[5] << 8), p[6] | (p[7] << 8));
        } else {
            LOGI("ble: system_boot");
        }
        B.stops_pending = 0;
        scan_setup(now);
        break;
    case EVT_SCANNER_LEGACY_REPORT:
        /* flags(1) addr(6) addr_type(1) bonding(1) rssi(1) channel(1) target(6) target_type(1) data(1+n) */
        if (len >= 19 && len >= 19u + p[18]) {
            B.legacy++;
            emit_record(now, p[0], p + 1, p[7], (int8_t)p[9], p[10], false, 0, 0, p + 19, p[18]);
        } else {
            LOGW("ble: short legacy report (%zu bytes)", len);
        }
        break;
    case EVT_SCANNER_EXTENDED_REPORT:
        /* legacy fields (18) adv_sid(1) primary_phy(1) secondary_phy(1) tx_power(1) periodic_interval(2)
         * data_completeness(1) counter(1) data(1+n) */
        if (len >= 27 && len >= 27u + p[26]) {
            B.extended++;
            emit_record(now, p[0], p + 1, p[7], (int8_t)p[9], p[10], true, (int8_t)p[21], p[24], p + 27, p[26]);
        } else {
            LOGW("ble: short extended report (%zu bytes)", len);
        }
        break;
    case EVT_SYSTEM_ERROR:
        LOGW("ble: system_error reason 0x%04x", len >= 2 ? (p[0] | (p[1] << 8)) : 0);
        break;
    case CMD_SYSTEM_GET_VERSION:
        /* responses start with the 16-bit sl_status_t result, events do not */
        if (len >= 10) {
            LOGI("ble: NCP Bluetooth stack %u.%u.%u build %u", p[2] | (p[3] << 8), p[4] | (p[5] << 8),
                 p[6] | (p[7] << 8), p[8] | (p[9] << 8));
        }
        scan_answered(now, id);
        break;
    case CMD_SCANNER_SET_PARAMETERS:
    case CMD_SCANNER_START:
    case CMD_SCANNER_STOP: {
        unsigned st = len >= 2 ? (unsigned)(p[0] | (p[1] << 8)) : 0xFFFF;
        const char *what = id == CMD_SCANNER_START ? "scanner_start"
                           : id == CMD_SCANNER_STOP ? "scanner_stop" : "scanner_set_parameters";
        if (id == CMD_SCANNER_STOP && B.stops_pending > 0) {
            B.stops_pending--;
        }
        if (st == 0) {
            LOGI("ble: %s ok", what);
        } else if (id == CMD_SCANNER_STOP) {
            LOGD("ble: %s status 0x%04x", what, st);
        } else {
            LOGW("ble: %s status 0x%04x", what, st);
        }
        scan_answered(now, id);
        break;
    }
    default:
        B.events_other++;
        LOGD("ble: message id 0x%08x len %zu", id, len);
        break;
    }
}

/* HCI address types (public, random, public identity, random identity) as the BGAPI path's: 0 public, else random. */
static uint8_t hci_addr_type(uint8_t t)
{
    return t == 0xFF ? 255 : (t == 0 || t == 2) ? 0 : 1;
}

/* LE Extended Advertising Report: per report event_type(2) address_type(1) address(6) primary_phy(1)
 * secondary_phy(1) sid(1) tx_power(1) rssi(1) periodic_interval(2) direct_address_type(1) direct_address(6)
 * data_length(1) data. Event type bits 0..3 are connectable, scannable, directed, scan response (the BGAPI flags),
 * bit 4 a legacy PDU, bits 5..6 the data status. */
static void hci_ext_reports(uint64_t now, const uint8_t *p, size_t len)
{
    size_t off = 1;
    for (unsigned i = 0, n = len ? p[0] : 0; i < n; i++) {
        if (off + 24 > len || off + 24 + p[off + 23] > len) {
            LOGW("ble: short extended advertising report (%zu bytes)", len);
            return;
        }
        const uint8_t *r = p + off;
        unsigned et = r[0] | (r[1] << 8);
        bool extended = !(et & 0x10);
        if (extended) {
            B.extended++;
        } else {
            B.legacy++;
        }
        emit_record(now, (uint8_t)(et & 0x0F), r + 3, hci_addr_type(r[2]), (int8_t)r[13], 0, extended, (int8_t)r[12],
                    (int)((et >> 5) & 3), r + 24, r[23]);
        off += 24u + r[23];
    }
}

/* LE Advertising Report (legacy scanning): the reports' fields as arrays, event_type[n] address_type[n] address[n]
 * data_length[n] data[...] rssi[n]. */
static void hci_legacy_reports(uint64_t now, const uint8_t *p, size_t len)
{
    static const uint8_t flags[5] = { 0x03, 0x05, 0x02, 0x00, 0x08 }; /* ADV_IND, DIRECT_IND, SCAN_IND, NONCONN, SCAN_RSP */
    size_t n = len ? p[0] : 0;
    if (len < 1 + 9 * n) {
        LOGW("ble: short advertising report (%zu bytes)", len);
        return;
    }
    const uint8_t *et = p + 1, *at = et + n, *addr = at + n, *dl = addr + 6 * n, *data = dl + n;
    size_t total = 0;
    for (size_t i = 0; i < n; i++) {
        total += dl[i];
    }
    if (len < 1 + 10 * n + total) {
        LOGW("ble: short advertising report (%zu bytes)", len);
        return;
    }
    const uint8_t *rssi = data + total;
    for (size_t i = 0; i < n; i++) {
        B.legacy++;
        emit_record(now, et[i] < 5 ? flags[et[i]] : 0, addr + 6 * i, hci_addr_type(at[i]), (int8_t)rssi[i], 0, false,
                    0, 0, data, dl[i]);
        data += dl[i];
    }
}

static void hci_event(uint64_t now, uint8_t code, const uint8_t *p, size_t len)
{
    switch (code) {
    case HCI_EVT_COMMAND_COMPLETE:
        /* num_hci_command_packets(1) opcode(2) return parameters (status first) */
        if (len >= 4) {
            hci_completed(now, (uint16_t)(p[1] | (p[2] << 8)), p[3], p + 4, len - 4);
        }
        break;
    case HCI_EVT_COMMAND_STATUS:
        /* status(1) num_hci_command_packets(1) opcode(2): only a failure ends a command we wait on */
        if (len >= 4 && p[0] != 0) {
            hci_completed(now, (uint16_t)(p[2] | (p[3] << 8)), p[0], NULL, 0);
        }
        break;
    case HCI_EVT_HARDWARE_ERROR:
        B.boots++;
        LOGW("ble: HCI hardware error 0x%02x, setting the controller up again", len ? p[0] : 0);
        hci_setup(now);
        break;
    case HCI_EVT_LE_META:
        if (len >= 1 && p[0] == HCI_LE_EXT_ADVERTISING_REPORT) {
            hci_ext_reports(now, p + 1, len - 1);
        } else if (len >= 1 && p[0] == HCI_LE_ADVERTISING_REPORT) {
            hci_legacy_reports(now, p + 1, len - 1);
        } else {
            B.events_other++;
            LOGD("ble: LE meta subevent 0x%02x len %zu", len ? p[0] : 0, len);
        }
        break;
    default:
        B.events_other++;
        LOGD("ble: HCI event 0x%02x len %zu", code, len);
        break;
    }
}

static void hci_frames(uint64_t now, const uint8_t *b, size_t n)
{
    size_t off = 0;
    while (off < n) {
        if (b[off] == H4_EVENT && off + 3 <= n && off + 3 + b[off + 2] <= n) {
            hci_event(now, b[off + 1], b + off + 3, b[off + 2]);
            off += 3u + b[off + 2];
        } else if (b[off] == H4_ACL && off + 5 <= n) {
            off += 5u + (b[off + 3] | (b[off + 4] << 8)); /* no connections are made: nothing to read in one */
        } else {
            LOGW("ble: unexpected HCI data (type 0x%02x, %zu bytes left)", b[off], n - off);
            return;
        }
    }
}

static void ep_read(uint64_t now)
{
    for (int burst = 0; burst < 32; burst++) {
        ssize_t n = cpc_read_endpoint(B.ep, B.rx, sizeof(B.rx), CPC_ENDPOINT_READ_FLAG_NON_BLOCKING);
        if (n < 0) {
            if (-n == EAGAIN || -n == EWOULDBLOCK) {
                return;
            }
            log_msg(cpcd_restarting() ? LVL_INFO : LVL_ERR, "ble: cpc_read_endpoint: %zd%s", n,
                    cpcd_restarting() ? " (cpcd restart in progress)" : "");
            link_request_down(cpcd_restarting() ? "cpcd restarting" : "ble read failed");
            return;
        }
        if (n == 0) {
            return;
        }
        log_hex(LVL_DEBUG, "ble: rx", B.rx, (size_t)n);
        if (B.hci) {
            hci_frames(now, B.rx, (size_t)n);
            continue;
        }
        size_t off = 0;
        while (off + 4 <= (size_t)n) {
            uint32_t hdr = (uint32_t)B.rx[off] | ((uint32_t)B.rx[off + 1] << 8) | ((uint32_t)B.rx[off + 2] << 16) |
                           ((uint32_t)B.rx[off + 3] << 24);
            size_t len = (size_t)B.rx[off + 1] | ((size_t)(B.rx[off] & 7) << 8);
            if (off + 4 + len > (size_t)n) {
                LOGW("ble: truncated BGAPI message (%zu + %zu > %zd)", off + 4, len, n);
                break;
            }
            handle_message(now, hdr & BGAPI_ID_MASK, B.rx + off + 4, len);
            off += 4 + len;
        }
    }
}

void ble_tick(uint64_t now)
{
    if (B.ep_open && B.ep_generation != link_generation()) {
        ep_close(); /* handle belongs to a previous cpc_init */
    }
    ep_try_open(now);
    if (B.ep_open && B.hci_pending && now - B.hci_sent_at >= HCI_COMMAND_TIMEOUT_MS) {
        LOGW("ble: HCI command 0x%04x not completed in %d ms, setting the controller up again", B.hci_pending,
             HCI_COMMAND_TIMEOUT_MS);
        hci_setup(now);
    }
    if (B.ep_open && B.scan_step >= 0 && now - B.scan_sent_at >= SCAN_COMMAND_TIMEOUT_MS) {
        LOGW("ble: BGAPI command 0x%08x not answered in %d ms, setting the scanner up again", scan_steps[B.scan_step],
             SCAN_COMMAND_TIMEOUT_MS);
        scan_setup(now);
    }
    uplink_tick(&B.up, now);
    if (B.stats_at == 0) {
        B.stats_at = now;
    } else if (now - B.stats_at >= STATS_PERIOD_MS) {
        B.stats_at = now;
        LOGI("ble: %lu advertisements (%lu legacy, %lu extended), %lu dropped for slow clients, %d clients, %lu boots",
             B.adverts, B.legacy, B.extended, B.dropped, clients_connected(), B.boots);
        api_log_stats();
    }
}

void ble_poll_add(struct pollset *ps)
{
    B.listen_idx = pollset_add(ps, B.listen_fd, POLLIN);
    B.up_idx = B.up.c.fd >= 0 ? pollset_add(ps, B.up.c.fd, uplink_events(&B.up)) : -1;
    B.ep_idx = B.ep_open ? pollset_add(ps, B.ep_fd, POLLIN) : -1;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &B.clients[i];
        B.client_idx[i] = c->fd >= 0 ? pollset_add(ps, c->fd, POLLIN | (c->len ? POLLOUT : 0)) : -1;
    }
}

static void uplink_poll_handle(short re, uint64_t now)
{
    if (B.up.c.fd < 0 || !re) {
        return;
    }
    if (B.up.connecting) {
        uplink_connected(&B.up, re, now);
        return;
    }
    if (re & (POLLIN | POLLERR | POLLHUP)) {
        uint8_t sink[256];
        ssize_t r = read(B.up.c.fd, sink, sizeof(sink)); /* input is ignored; EOF closes */
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
            uplink_close(&B.up, now, "closed by the other end", false);
            return;
        }
    }
    if ((re & POLLOUT) && client_flush(&B.up.c) < 0) {
        uplink_close(&B.up, now, "closed", false);
    }
}

void ble_poll_handle(const struct pollset *ps, uint64_t now)
{
    uplink_poll_handle(pollset_revents(ps, B.up_idx), now);
    if (pollset_revents(ps, B.listen_idx) & POLLIN) {
        int fd = net_accept(B.listen_fd, NULL);
        if (fd >= 0) {
            int slot = -1;
            for (int i = 0; i < MAX_CLIENTS && slot < 0; i++) {
                if (B.clients[i].fd < 0) {
                    slot = i;
                }
            }
            if (slot < 0) {
                LOGW("ble: client limit (%d) reached, refusing connection", MAX_CLIENTS);
                close(fd);
            } else {
                B.clients[slot].fd = fd;
                B.clients[slot].len = 0;
                B.clients[slot].dropped = 0;
                B.clients[slot].connected_at = now;
                LOGI("ble: client connected (fd %d, %d clients)", fd, clients_connected());
            }
        }
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &B.clients[i];
        short re = pollset_revents(ps, B.client_idx[i]);
        if (c->fd < 0 || !re) {
            continue;
        }
        if (re & (POLLIN | POLLERR | POLLHUP)) {
            uint8_t sink[256];
            ssize_t r = read(c->fd, sink, sizeof(sink)); /* input is ignored; EOF closes */
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) {
                LOGI("ble: client fd %d disconnected (%u records dropped while connected)", c->fd, c->dropped);
                client_close(c);
                continue;
            }
        }
        if ((re & POLLOUT) && client_flush(c) < 0) {
            LOGI("ble: client fd %d closed", c->fd);
            client_close(c);
        }
    }
    if (B.ep_open && (pollset_revents(ps, B.ep_idx) & (POLLIN | POLLERR | POLLHUP))) {
        ep_read(now);
    }
}

void ble_shutdown(void)
{
    client_close(&B.up.c);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_close(&B.clients[i]);
    }
    ep_close();
    if (B.listen_fd >= 0) {
        close(B.listen_fd);
        B.listen_fd = -1;
    }
}
