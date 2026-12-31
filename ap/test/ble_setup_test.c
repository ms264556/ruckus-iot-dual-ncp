/* The scanner's set-up in ble.c against a radio that loses, delays or repeats answers. Built with ble.c itself; the
 * CPC endpoint and the clock are the ones below. Run with `make test`.
 */
#include "ble.c"

enum { ANSWER, LOSE_COMMAND, LOSE_ANSWER, TWICE, LATE };

static uint64_t T;
static struct {
    uint32_t sent[64];
    int n_sent;
    bool scanning;
    int unanswered, most_unanswered;
    int fault_at, fault;            /* what happens to the fault_at-th command (0: the first) */
    uint8_t q[64][16];
    uint64_t due[64];
    size_t len[64];
    int head, tail;
} R;
static int failures;

static void queue(uint32_t id, const uint8_t *p, size_t len, uint64_t due)
{
    uint8_t *m = R.q[R.tail];
    uint32_t hdr = id | (uint32_t)len << 8;
    memcpy(m, (uint8_t[]){ hdr & 0xFF, hdr >> 8 & 0xFF, hdr >> 16 & 0xFF, hdr >> 24 }, 4);
    memcpy(m + 4, p, len);
    R.len[R.tail] = 4 + len;
    R.due[R.tail++] = due;
}

static void boot(void)
{
    uint8_t p[8] = { 7 };
    R.scanning = false;
    queue(EVT_SYSTEM_BOOT, p, 8, T);
}

ssize_t cpc_write_endpoint(cpc_endpoint_t e, const void *data, size_t n, cpc_endpoint_write_flags_t f)
{
    const uint8_t *b = data;
    uint32_t id = (b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24) & BGAPI_ID_MASK;
    int fault = R.n_sent == R.fault_at ? R.fault : ANSWER;
    R.sent[R.n_sent++] = id;
    if (++R.unanswered > R.most_unanswered) {
        R.most_unanswered = R.unanswered;
    }
    if (fault == LOSE_COMMAND) {
        return (ssize_t)n;
    }
    uint8_t p[10] = { 0 };
    if (id == CMD_SCANNER_START) {
        p[0] = R.scanning ? 2 : 0;
        R.scanning = true;
    } else if (id == CMD_SCANNER_STOP) {
        p[0] = R.scanning ? 0 : 2;
        R.scanning = false;
    }
    size_t len = id == CMD_SYSTEM_GET_VERSION ? 10 : 2;
    if (fault != LOSE_ANSWER) {
        queue(id, p, len, fault == LATE ? T + SCAN_COMMAND_TIMEOUT_MS + 5 : T);
    }
    if (fault == TWICE) {
        queue(id, p, len, T);
    }
    return (ssize_t)n;
}

ssize_t cpc_read_endpoint(cpc_endpoint_t e, void *buf, size_t n, cpc_endpoint_read_flags_t f)
{
    for (int i = R.head; i < R.tail; i++) {
        if (R.len[i] && R.due[i] <= T) {
            size_t len = R.len[i];
            memcpy(buf, R.q[i], len);
            R.len[i] = 0;
            R.unanswered--;
            return (ssize_t)len;
        }
    }
    return -EAGAIN;
}

int cpc_open_endpoint(cpc_handle_t h, cpc_endpoint_t *e, uint8_t id, uint8_t w) { return 5; }
int cpc_close_endpoint(cpc_endpoint_t *e) { return 0; }
uint64_t now_ms(void) { return T; }
void log_msg(enum log_level l, const char *f, ...) { }
void log_hex(enum log_level l, const char *t, const uint8_t *b, size_t n) { }
bool link_up(void) { return true; }
cpc_handle_t link_handle(void) { cpc_handle_t h = { 0 }; return h; }
unsigned link_generation(void) { return 1; }
void link_request_down(const char *w) { }
bool cpcd_restarting(void) { return false; }
void api_advert(uint64_t n, const uint8_t a[6], uint8_t t, int8_t r, const uint8_t *d, size_t l) { }
void api_log_stats(void) { }
bool api_enabled(void) { return true; }

static void run(int ms)
{
    for (int i = 0; i < ms; i += 10, T += 10) {
        ble_tick(T);
        ep_read(T);
    }
}

static void start(int fault_at, int fault)
{
    static struct config c;
    memset(&R, 0, sizeof(R));
    R.fault_at = fault_at;
    R.fault = fault;
    c.api_port = 6053;
    c.zigbee_enabled = true;
    T = 1000;
    ble_init(&c);
}

static void check(bool ok, const char *what, int at)
{
    if (!ok) {
        printf("FAIL %s (command %d)\n", what, at);
        failures++;
    }
}

int main(void)
{
    static const uint32_t order[] = { CMD_SYSTEM_GET_VERSION, CMD_SCANNER_STOP, CMD_SCANNER_SET_PARAMETERS, CMD_SCANNER_START };
    static const char *const faults[] = { "", "lost command", "lost answer", "answer twice", "late answer" };

    start(-1, ANSWER);
    run(100);
    check(R.scanning && R.n_sent == 4 && !memcmp(R.sent, order, sizeof(order)), "plain set-up", -1);
    check(R.most_unanswered == 1, "one command at a time", -1);
    run(10000);
    check(R.n_sent == 4, "nothing more once it scans", -1);

    for (int at = 0; at < 4; at++) {
        for (int f = LOSE_COMMAND; f <= LATE; f++) {
            start(at, f);
            run(10000);
            check(R.scanning, faults[f], at);
            check(R.n_sent <= 12, "no endless set-up", at);
        }
    }
    /* The radio's boot event arrives while the set-up is at any command, and that set-up loses one too. */
    for (int at = 0; at < 4; at++) {
        for (int lost = 0; lost < 8; lost++) {
            start(lost, LOSE_COMMAND);
            while (R.n_sent <= at) {
                run(10);
            }
            boot();
            run(10000);
            check(R.scanning, "boot during the set-up", at);
        }
    }
    /* A Zigbee scan pauses Bluetooth during the set-up: it stays off until the end of that scan. */
    for (int at = 0; at < 4; at++) {
        start(-1, ANSWER);
        ble_tick(T);
        for (int i = 0; i < at; i++) {
            ep_read(T); /* reads until the radio has nothing more to say */
        }
        ble_scan_pause();
        run(5000);
        check(!R.scanning && ble_scan_paused(), "paused", at);
        ble_scan_resume();
        run(100);
        check(R.scanning, "resumed", at);
    }
    printf("ble set-up: %s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
