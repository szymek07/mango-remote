/*
 * mango-remote-mqtt — Home Assistant bridge for mango-remote over MQTT.
 *
 * A separate process on purpose: if the broker or the network misbehaves, the
 * radio server is not affected. It only reads the server's status file and
 * writes its control file, so it can do exactly what the phone page can:
 * radio power on/off, unkey, one WSPR transmission, stop the beacon. It cannot
 * send CAT or key the radio by itself; a beacon transmission still passes all
 * of mango-remote's checks.
 *
 * MQTT 3.1.1, QoS 0, plain TCP, written from the OASIS specification. Home
 * Assistant MQTT discovery under homeassistant/<component>/<node>/<object>/config;
 * state: <topic>/state (the status JSON as is, retained), availability:
 * <topic>/availability (bridge, last will) and <topic>/server (status file fresh).
 * Commands: <topic>/power/set ON|OFF, <topic>/unkey, <topic>/atu/tune, <topic>/wspr/send,
 * <topic>/wspr/stop, <topic>/mode/set NAME, <topic>/band/set "40 m", <topic>/power_w/set W, <topic>/width/set "N Hz",
 * <topic>/rx/<name>/set N and <topic>/txc/<name>/set N (the Receiver and Transmit cards of the
 * phone page; the transmit ones only with allow_tx). Every payload is checked here before it
 * becomes a line of the control file, and mango-remote checks it again. While connected the
 * bridge writes "hass" every 30 s, so that the server keeps the radio's controls fresh (one
 * query every 3 s).
 *
 * Settings file (mode 600, written by the init script from UCI mango-remote.mqtt):
 * host=, port=, user=, password=, topic= lines. The connection state goes to
 * --state-file (JSON) for the phone page and LuCI.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static struct {
    const char *creds, *status, *ctl, *topic, *node, *name, *state_file;
    int verbose;
} opt = { .creds = "/var/run/mango-remote-mqtt.conf", .status = "/tmp/mango-remote.status", .ctl = "/tmp/mango-remote.ctl", .topic = "ft710",
          .node = "ft710", .name = "FT-710", .state_file = "/tmp/mango-remote-mqtt.status" };
static char topic_buf[64];

/* Connection state for the pages: {"state":"connected|connecting|error","detail":"...","since":unix} */
static void state(const char *st, const char *fmt, ...) {
    static char last[200];
    char detail[160]; va_list ap; va_start(ap, fmt); vsnprintf(detail, sizeof detail, fmt, ap); va_end(ap);
    char key[200]; snprintf(key, sizeof key, "%s|%s", st, detail);
    static time_t since;
    if (strcmp(key, last)) { snprintf(last, sizeof last, "%s", key); since = time(NULL); }
    if (!opt.state_file[0]) return;
    char tmp[256]; snprintf(tmp, sizeof tmp, "%s.tmp", opt.state_file);
    FILE *f = fopen(tmp, "w"); if (!f) return;
    fprintf(f, "{\"state\":\"%s\",\"detail\":\"", st);
    for (const char *c = detail; *c; c++) if (*c != '"' && *c != '\\' && (unsigned char)*c >= 0x20) fputc(*c, f);
    fprintf(f, "\",\"since\":%ld}\n", (long)since);
    fclose(f); rename(tmp, opt.state_file);
}
static char host[128] = "", user[64] = "", pass[128] = "";
static int port = 1883;
static volatile sig_atomic_t g_stop;
static int sock = -1;

static void LOG(const char *fmt, ...);
static void LOG(const char *fmt, ...) {
    char t[16]; time_t s = time(NULL); struct tm tm; localtime_r(&s, &tm); strftime(t, sizeof t, "%H:%M:%S", &tm);
    va_list ap; va_start(ap, fmt); printf("%s ", t); vprintf(fmt, ap); putchar('\n'); fflush(stdout); va_end(ap);
}
static double mono(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec / 1e9; }
static void on_signal(int s) { (void)s; g_stop = 1; }

/* ---- MQTT packets ---------------------------------------------------------- */
static int send_all(const uint8_t *b, size_t n) {
    while (n) {
        ssize_t w = send(sock, b, n, MSG_NOSIGNAL);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; }
        b += w; n -= (size_t)w;
    }
    return 0;
}
static size_t put_len(uint8_t *p, size_t n) {          /* remaining length, 1..4 bytes */
    size_t i = 0;
    do { uint8_t d = n % 128; n /= 128; if (n) d |= 128; p[i++] = d; } while (n);
    return i;
}
static size_t put_str(uint8_t *p, const char *s, size_t n) { p[0] = (uint8_t)(n >> 8); p[1] = (uint8_t)n; memcpy(p + 2, s, n); return n + 2; }

static int packet(uint8_t type, const uint8_t *body, size_t n) {
    uint8_t hdr[5]; hdr[0] = type;
    size_t h = 1 + put_len(hdr + 1, n);
    return send_all(hdr, h) || (n && send_all(body, n)) ? -1 : 0;
}

static int publish(const char *topic, const char *payload, int retain) {
    size_t tl = strlen(topic), pl = strlen(payload);
    uint8_t *b = malloc(tl + pl + 2);
    if (!b) return -1;
    size_t n = put_str(b, topic, tl);
    memcpy(b + n, payload, pl);
    int r = packet(0x30 | (retain ? 1 : 0), b, n + pl);
    free(b);
    if (opt.verbose) LOG("> %s %.80s", topic, payload);
    return r;
}

static int subscribe(uint16_t id, const char *topic) {
    uint8_t b[300]; size_t tl = strlen(topic), n = 0;
    if (tl > 250) return -1;
    b[n++] = (uint8_t)(id >> 8); b[n++] = (uint8_t)id;
    n += put_str(b + n, topic, tl);
    b[n++] = 0;                                          /* QoS 0 */
    return packet(0x82, b, n);
}

static int mqtt_connect(void) {
    char will[160]; snprintf(will, sizeof will, "%s/availability", opt.topic);
    char cid[64]; char hn[40] = "mango"; gethostname(hn, sizeof hn - 1); snprintf(cid, sizeof cid, "mango-remote-mqtt-%s", hn);
    uint8_t b[600]; size_t n = 0;
    n += put_str(b + n, "MQTT", 4);
    b[n++] = 4;                                          /* protocol level 3.1.1 */
    uint8_t flags = 0x02 | 0x04 | 0x20;                  /* clean session, will, will retain */
    if (user[0]) flags |= 0x80;
    if (pass[0]) flags |= 0x40;
    b[n++] = flags;
    b[n++] = 0; b[n++] = 60;                             /* keep alive 60 s */
    n += put_str(b + n, cid, strlen(cid));
    n += put_str(b + n, will, strlen(will));
    n += put_str(b + n, "offline", 7);
    if (user[0]) n += put_str(b + n, user, strlen(user));
    if (pass[0]) n += put_str(b + n, pass, strlen(pass));
    return packet(0x10, b, n);
}

/* ---- connection -------------------------------------------------------------- */
static int tcp_connect(void) {
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM }, *res, *ai;
    char ps[8]; snprintf(ps, sizeof ps, "%d", port);
    int e = getaddrinfo(host, ps, &hints, &res);
    if (e) { LOG("broker %s: %s", host, gai_strerror(e)); return -1; }
    int fd = -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        struct timeval tv = { 10, 0 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

/* Reads one whole packet (blocking up to the socket timeout). Returns type, or -1. */
static uint8_t rx[8192];
static int read_packet(size_t *len) {
    uint8_t h;
    if (recv(sock, &h, 1, MSG_WAITALL) != 1) return -1;
    size_t n = 0, mul = 1; uint8_t d;
    do {
        if (recv(sock, &d, 1, MSG_WAITALL) != 1) return -1;
        n += (d & 127) * mul; mul *= 128;
        if (mul > 128 * 128 * 128) return -1;
    } while (d & 128);
    if (n > sizeof rx) {                                 /* too big for us: skip it */
        uint8_t junk[512];
        while (n) { ssize_t r = recv(sock, junk, n < sizeof junk ? n : sizeof junk, 0); if (r <= 0) return -1; n -= (size_t)r; }
        *len = 0; return 0;
    }
    if (n && recv(sock, rx, n, MSG_WAITALL) != (ssize_t)n) return -1;
    *len = n;
    return h;
}

/* ---- Home Assistant discovery -------------------------------------------------- */
static char device_json[400];

/* when: an extra availability condition (a Jinja expression on the status), or NULL */
static void disc_when(const char *component, const char *object, const char *when, const char *fields) {
    char topic[200], payload[2600], extra[300] = "";
    if (when) snprintf(extra, sizeof extra, ",{\"topic\":\"%s/state\",\"value_template\":\"{{ 'online' if (%s) else 'offline' }}\"}", opt.topic, when);
    snprintf(topic, sizeof topic, "homeassistant/%s/%s/%s/config", component, opt.node, object);
    snprintf(payload, sizeof payload,
        "{\"unique_id\":\"%s_%s\",\"object_id\":\"%s_%s\",\"device\":%s,"
        "\"availability\":[{\"topic\":\"%s/availability\"},{\"topic\":\"%s/server\"}%s],\"availability_mode\":\"all\",%s}",
        opt.node, object, opt.node, object, device_json, opt.topic, opt.topic, extra, fields);
    publish(topic, payload, 1);
}
static void disc(const char *component, const char *object, const char *fields) { disc_when(component, object, NULL, fields); }

/* ---- the radio's controls: mode, power, the Receiver and Transmit cards -------------- */
static const char *const MODES[] = { "LSB", "USB", "CW-U", "CW-L", "AM", "FM", "DATA-U", "DATA-L", "RTTY-L", "RTTY-U" };
#define NMODES (sizeof MODES / sizeof MODES[0])
/* bands: the label in Home Assistant, the control file's name, the range shown as that band (Hz) */
static const struct { const char *label, *name; long lo, hi; } BANDS[] = {
    { "160 m", "160", 1800000, 2000000 }, { "80 m", "80", 3500000, 4000000 }, { "60 m", "60", 5250000, 5450000 },
    { "40 m", "40", 7000000, 7300000 }, { "30 m", "30", 10100000, 10150000 }, { "20 m", "20", 14000000, 14350000 },
    { "17 m", "17", 18068000, 18168000 }, { "15 m", "15", 21000000, 21450000 }, { "12 m", "12", 24890000, 24990000 },
    { "10 m", "10", 28000000, 29700000 }, { "6 m", "6", 50000000, 54000000 },
};
#define NBANDS (sizeof BANDS / sizeof BANDS[0])
/* Yaesu's width tables (SH): index 0 = the radio's default; SSB, else CW/RTTY/data */
static const int W_SSB[] = { 0, 300, 400, 600, 850, 1100, 1200, 1500, 1650, 1800, 1950, 2100, 2250, 2400, 2450, 2500, 2600, 2700, 2800, 2900, 3000, 3200, 3500, 4000 };
static const int W_CW[] = { 0, 50, 100, 150, 200, 250, 300, 350, 400, 450, 500, 600, 800, 1200, 1400, 1700, 2000, 2400, 3000 };
/* numbers: name, card, label, min, max, step, unit, value template (v = the radio's value),
 * command template (value = what HA sends), icon */
static const struct { const char *name, *grp, *label; int min, max, step; const char *unit, *val, *cmd, *icon; } NUMS[] = {
    { "af",     "rx",  "AF gain",           0, 100, 1,   "%",   "(v / 2.55) | round(0) | int", "(value * 2.55) | round(0) | int", "mdi:volume-high" },
    { "rf",     "rx",  "RF gain",           0, 100, 1,   "%",   "(v / 2.55) | round(0) | int", "(value * 2.55) | round(0) | int", "mdi:tune-vertical" },
    { "sql",    "rx",  "Squelch",           0, 100, 1,   NULL,  "v", "value | int", "mdi:volume-off" },
    { "nbl",    "rx",  "NB level",          0, 10,  1,   NULL,  "v", "value | int", "mdi:flash-off" },
    { "dnrl",   "rx",  "DNR level",         1, 15,  1,   NULL,  "v", "value | int", "mdi:waveform" },
    { "notchf", "rx",  "Notch frequency",   10, 3200, 10, "Hz", "v * 10", "(value / 10) | round(0) | int", "mdi:filter-variant-remove" },
    { "shift",  "rx",  "IF shift",          -1200, 1200, 20, "Hz", "v", "((value / 20) | round(0) * 20) | int", "mdi:arrow-left-right" },
    { "contf",  "rx",  "Contour frequency", 10, 3200, 10, "Hz", "v", "value | int", "mdi:chart-bell-curve" },
    { "apff",   "rx",  "APF offset",        -250, 250, 10, "Hz", "(v - 25) * 10", "(value / 10 + 25) | round(0) | int", "mdi:chart-bell-curve-cumulative" },
    { "mic",    "txc", "MIC gain",          0, 100, 1,   NULL,  "v", "value | int", "mdi:microphone" },
    { "procl",  "txc", "Processor level",   0, 100, 1,   NULL,  "v", "value | int", "mdi:microphone-settings" },
    { "monl",   "txc", "Monitor level",     0, 100, 1,   NULL,  "v", "value | int", "mdi:headphones" },
    { "ks",     "txc", "Keyer speed",       4, 60,  1,   "WPM", "v", "value | int", "mdi:speedometer" },
};
static const struct { const char *name, *grp, *label, *icon; } SWITCHES[] = {
    { "nb", "rx", "NB", "mdi:flash-off" }, { "dnr", "rx", "DNR", "mdi:waveform" }, { "dnf", "rx", "DNF", "mdi:filter-remove" },
    { "notch", "rx", "Notch", "mdi:filter-variant-remove" }, { "nar", "rx", "Narrow", "mdi:arrow-collapse-horizontal" },
    { "cont", "rx", "Contour", "mdi:chart-bell-curve" }, { "apf", "rx", "APF", "mdi:chart-bell-curve-cumulative" },
    { "proc", "txc", "Processor", "mdi:microphone-settings" }, { "mon", "txc", "Monitor", "mdi:headphones" },
};
/* selects: name, label, options as a JSON list, value -> option and option -> value as Jinja dicts */
static const struct { const char *name, *label, *options, *icon; int n; } SELECTS[] = {   /* options: Jinja and JSON alike */
    { "amp", "Preamp", "['IPO','AMP 1','AMP 2']", "mdi:signal", 3 },
    { "att", "Attenuator", "['Off','6 dB','12 dB','18 dB']", "mdi:signal-cellular-1", 4 },
    { "agc", "AGC", "['Off','Fast','Mid','Slow','Auto']", "mdi:tune", 5 },
};
#define RX_ON "value_json.power == 'on' and value_json.rx is defined and value_json.rx.af is not none"
#define TX_ON "value_json.power == 'on' and value_json.allow_tx and value_json.txc is defined and value_json.txc.mic is not none"

static void announce_controls(const char *st) {
    char f[2000], obj[40], j[600];
    int n = 0;
    /* mode and power: as on the page */
    snprintf(j, sizeof j, "{%% set m = {'1':'LSB','2':'USB','3':'CW-U','7':'CW-L','5':'AM','4':'FM','C':'DATA-U','8':'DATA-L','6':'RTTY-L','9':'RTTY-U'} %%}"
             "{{ m[value_json.mode] if value_json.mode in m else None }}");
    snprintf(f, sizeof f, "\"name\":\"Mode\",%s,\"command_topic\":\"%s/mode/set\",\"icon\":\"mdi:sine-wave\","
             "\"options\":[\"LSB\",\"USB\",\"CW-U\",\"CW-L\",\"AM\",\"FM\",\"DATA-U\",\"DATA-L\",\"RTTY-L\",\"RTTY-U\"],\"value_template\":\"%s\"", st, opt.topic, j);
    disc_when("select", "mode", "value_json.power == 'on'", f); n++;
    snprintf(f, sizeof f, "\"name\":\"Output power\",%s,\"command_topic\":\"%s/power_w/set\",\"icon\":\"mdi:flash\","
             "\"min\":5,\"max\":100,\"step\":1,\"unit_of_measurement\":\"W\",\"mode\":\"slider\","
             "\"value_template\":\"{{ value_json.pc_w if value_json.pc_w >= 0 else None }}\"", st, opt.topic);
    disc_when("number", "power_w", "value_json.power == 'on'", f); n++;
    snprintf(f, sizeof f, "\"name\":\"Frequency\",%s,\"device_class\":\"frequency\",\"unit_of_measurement\":\"MHz\","
             "\"suggested_display_precision\":4,\"icon\":\"mdi:radio\",\"value_template\":\"{{ (value_json.freq / 1000000) | round(6) if value_json.freq else None }}\"", st);
    disc_when("sensor", "frequency", "value_json.power == 'on'", f); n++;
    {   /* band: the radio's band stack; the state from the frequency, none outside the bands */
        char opts[300] = "[", ranges[600] = "[";
        for (size_t i = 0; i < NBANDS; i++) {
            snprintf(opts + strlen(opts), sizeof opts - strlen(opts), "%s\"%s\"", i ? "," : "", BANDS[i].label);
            snprintf(ranges + strlen(ranges), sizeof ranges - strlen(ranges), "%s[%ld,%ld,'%s']", i ? "," : "", BANDS[i].lo, BANDS[i].hi, BANDS[i].label);
        }
        strncat(opts, "]", sizeof opts - strlen(opts) - 1); strncat(ranges, "]", sizeof ranges - strlen(ranges) - 1);
        snprintf(f, sizeof f, "\"name\":\"Band\",%s,\"command_topic\":\"%s/band/set\",\"icon\":\"mdi:waves\",\"options\":%s,"
                 "\"value_template\":\"{%% set f = value_json.freq or 0 %%}{%% set ns = namespace(b=None) %%}"
                 "{%% for r in %s %%}{%% if r[0] <= f <= r[1] %%}{%% set ns.b = r[2] %%}{%% endif %%}{%% endfor %%}{{ ns.b }}\"",
                 st, opt.topic, opts, ranges);
        disc_when("select", "band", "value_json.power == 'on'", f); n++;
    }
    for (size_t i = 0; i < sizeof NUMS / sizeof NUMS[0]; i++) {
        char unit[48] = "";
        if (NUMS[i].unit) snprintf(unit, sizeof unit, ",\"unit_of_measurement\":\"%s\"", NUMS[i].unit);
        snprintf(j, sizeof j, "{%% set v = value_json.%s.%s %%}{{ (%s) if v is not none else None }}", NUMS[i].grp, NUMS[i].name, NUMS[i].val);
        snprintf(f, sizeof f, "\"name\":\"%s\",%s,\"command_topic\":\"%s/%s/%s/set\",\"command_template\":\"{{ %s }}\","
                 "\"value_template\":\"%s\",\"min\":%d,\"max\":%d,\"step\":%d,\"mode\":\"slider\",\"icon\":\"%s\"%s",
                 NUMS[i].label, st, opt.topic, NUMS[i].grp, NUMS[i].name, NUMS[i].cmd, j, NUMS[i].min, NUMS[i].max, NUMS[i].step, NUMS[i].icon, unit);
        snprintf(obj, sizeof obj, "%s_%s", NUMS[i].grp, NUMS[i].name);
        disc_when("number", obj, strcmp(NUMS[i].grp, "rx") ? TX_ON : RX_ON, f); n++;
    }
    for (size_t i = 0; i < sizeof SWITCHES / sizeof SWITCHES[0]; i++) {
        snprintf(f, sizeof f, "\"name\":\"%s\",%s,\"command_topic\":\"%s/%s/%s/set\",\"payload_on\":\"1\",\"payload_off\":\"0\","
                 "\"value_template\":\"{{ value_json.%s.%s }}\",\"icon\":\"%s\"",
                 SWITCHES[i].label, st, opt.topic, SWITCHES[i].grp, SWITCHES[i].name, SWITCHES[i].grp, SWITCHES[i].name, SWITCHES[i].icon);
        snprintf(obj, sizeof obj, "%s_%s", SWITCHES[i].grp, SWITCHES[i].name);
        disc_when("switch", obj, strcmp(SWITCHES[i].grp, "rx") ? TX_ON : RX_ON, f); n++;
    }
    for (size_t i = 0; i < sizeof SELECTS / sizeof SELECTS[0]; i++) {
        char jo[120]; size_t o = 0;                    /* the options as a JSON list: ' -> " */
        for (const char *c = SELECTS[i].options; *c && o < sizeof jo - 1; c++) jo[o++] = *c == '\'' ? '"' : *c;
        jo[o] = 0;
        snprintf(f, sizeof f, "\"name\":\"%s\",%s,\"command_topic\":\"%s/rx/%s/set\",\"options\":%s,\"icon\":\"%s\","
                 "\"command_template\":\"{{ %s.index(value) }}\","
                 "\"value_template\":\"{%% set v = value_json.rx.%s %%}{{ %s[[v, %d] | min] if v is not none else None }}\"",
                 SELECTS[i].label, st, opt.topic, SELECTS[i].name, jo, SELECTS[i].icon,
                 SELECTS[i].options, SELECTS[i].name, SELECTS[i].options, SELECTS[i].n - 1);
        snprintf(obj, sizeof obj, "rx_%s", SELECTS[i].name);
        disc_when("select", obj, RX_ON, f); n++;
    }
    {   /* width: the options of both tables; the bridge finds the index for the current mode */
        char opts[700] = "[\"default\"";
        int all[64], na = 0;
        for (size_t i = 1; i < sizeof W_SSB / sizeof W_SSB[0]; i++) all[na++] = W_SSB[i];
        for (size_t i = 1; i < sizeof W_CW / sizeof W_CW[0]; i++) {
            int dup = 0; for (int k = 0; k < na; k++) if (all[k] == W_CW[i]) dup = 1;
            if (!dup) all[na++] = W_CW[i];
        }
        for (int a = 0; a < na; a++) for (int b = a + 1; b < na; b++) if (all[b] < all[a]) { int x = all[a]; all[a] = all[b]; all[b] = x; }
        for (int a = 0; a < na; a++) snprintf(opts + strlen(opts), sizeof opts - strlen(opts), ",\"%d Hz\"", all[a]);
        strncat(opts, "]", sizeof opts - strlen(opts) - 1);
        snprintf(f, sizeof f, "\"name\":\"Width\",%s,\"command_topic\":\"%s/width/set\",\"options\":%s,\"icon\":\"mdi:arrow-expand-horizontal\","
                 "\"value_template\":\"{%% set v = value_json.rx.width %%}{%% set t = [0,300,400,600,850,1100,1200,1500,1650,1800,1950,2100,2250,2400,2450,2500,2600,2700,2800,2900,3000,3200,3500,4000] "
                 "if value_json.mode in ['1','2'] else [0,50,100,150,200,250,300,350,400,450,500,600,800,1200,1400,1700,2000,2400,3000] %%}"
                 "{{ None if v is none or v >= t | length else 'default' if v == 0 else t[v] ~ ' Hz' }}\"", st, opt.topic, opts);
        disc_when("select", "rx_width", RX_ON " and value_json.mode not in ['4','5','A','B','D','F']", f); n++;
    }
    LOG("discovery: %d radio controls", n);
}

static void announce(void) {
    char st[160]; snprintf(st, sizeof st, "\"state_topic\":\"%s/state\"", opt.topic);
    char f[1500];
#define D(comp, obj, ...) do { snprintf(f, sizeof f, __VA_ARGS__); disc(comp, obj, f); } while (0)
    /* names: null name = the device name; others: "<device> <name>" in HA */
    D("switch", "power", "\"name\":\"Power\",%s,\"command_topic\":\"%s/power/set\",\"icon\":\"mdi:power\","
      "\"value_template\":\"{{ 'ON' if value_json.power == 'on' else 'OFF' }}\"", st, opt.topic);
    D("binary_sensor", "on_air", "\"name\":\"On air\",%s,\"icon\":\"mdi:access-point\","
      "\"value_template\":\"{{ 'ON' if value_json.keyed else 'OFF' }}\"", st);
    D("binary_sensor", "client_connected", "\"name\":\"Client connected\",%s,\"device_class\":\"connectivity\","
      "\"value_template\":\"{{ 'ON' if value_json.client else 'OFF' }}\"", st);
    D("sensor", "client", "\"name\":\"Client\",%s,\"icon\":\"mdi:cellphone-link\","
      "\"value_template\":\"{{ ([value_json.client_prog, value_json.client_name] | select | join(' · ') or value_json.client) if value_json.client else 'none' }}\","
      "\"json_attributes_topic\":\"%s/state\",\"json_attributes_template\":\"{{ {'program': value_json.client_prog, 'device': value_json.client_name, 'ip': value_json.client, 'mac': value_json.client_mac, 'minutes': (value_json.session_s / 60) | round(0)} | tojson }}\"", st, opt.topic);
    {   /* the entity of earlier versions: an empty retained config removes it from HA */
        char old[200]; snprintf(old, sizeof old, "homeassistant/binary_sensor/%s/potacat/config", opt.node);
        publish(old, "", 1);
    }
    D("binary_sensor", "link", "\"name\":\"Radio link\",%s,\"device_class\":\"problem\",\"entity_category\":\"diagnostic\","
      "\"value_template\":\"{{ 'ON' if (not value_json.serial) or (value_json.power == 'on' and not value_json.codec) else 'OFF' }}\"", st);
    D("binary_sensor", "tx_allowed", "\"name\":\"Transmitting allowed\",%s,\"entity_category\":\"diagnostic\",\"icon\":\"mdi:shield-check\","
      "\"value_template\":\"{{ 'ON' if value_json.allow_tx else 'OFF' }}\"", st);
    D("sensor", "swr", "\"name\":\"SWR\",%s,\"state_class\":\"measurement\",\"suggested_display_precision\":2,\"icon\":\"mdi:sine-wave\","
      "\"value_template\":\"{{ value_json.swr_last }}\"", st);
    D("sensor", "beacon", "\"name\":\"WSPR beacon\",%s,\"icon\":\"mdi:radio-tower\","
      "\"value_template\":\"{{ value_json.wspr.state if value_json.wspr.enabled else 'off' }}\","
      "\"json_attributes_topic\":\"%s/state\",\"json_attributes_template\":\"{{ value_json.wspr | tojson }}\"", st, opt.topic);
    D("sensor", "beacon_count", "\"name\":\"WSPR transmissions\",%s,\"state_class\":\"total_increasing\",\"icon\":\"mdi:counter\","
      "\"value_template\":\"{{ value_json.wspr.count }}\"", st);
    D("sensor", "beacon_last", "\"name\":\"WSPR last\",%s,\"icon\":\"mdi:history\","
      "\"value_template\":\"{{ value_json.wspr.last[:250] }}\"", st);
    D("sensor", "next_schedule", "\"name\":\"WSPR next scheduled\",%s,\"device_class\":\"timestamp\",\"icon\":\"mdi:calendar-clock\","
      "\"value_template\":\"{%% set s = value_json.wspr.schedule.next_s %%}{%% if value_json.wspr.schedule.times and s >= 0 %%}"
      "{{ (((as_timestamp(now()) + s) / 60) | round(0) * 60) | timestamp_local }}{%% else %%}None{%% endif %%}\"", st);
    D("button", "unkey", "\"name\":\"Unkey\",\"command_topic\":\"%s/unkey\",\"icon\":\"mdi:stop-circle\"", opt.topic);
    snprintf(f, sizeof f, "\"name\":\"Tune\",\"command_topic\":\"%s/atu/tune\",\"icon\":\"mdi:tune-variant\"", opt.topic);
    disc_when("button", "tune", "value_json.power == 'on' and value_json.allow_tx", f);   /* keys: as the page's Tune button */
    D("sensor", "tune_last", "\"name\":\"Last tune\",%s,\"icon\":\"mdi:tune-variant\","
      "\"value_template\":\"{{ value_json.tune_last[:250] if value_json.tune_last else 'none' }}\"", st);
    D("button", "wspr_send", "\"name\":\"WSPR send\",\"command_topic\":\"%s/wspr/send\",\"icon\":\"mdi:send\"", opt.topic);
    D("button", "wspr_stop", "\"name\":\"WSPR stop\",\"command_topic\":\"%s/wspr/stop\",\"icon\":\"mdi:cancel\"", opt.topic);
#undef D
    announce_controls(st);
    LOG("discovery published (node %s)", opt.node);
}

/* ---- status and commands ------------------------------------------------------ */
static int ctl_write(const char *cmd) {
    int fd = open(opt.ctl, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) { LOG("control file %s: %s (is mango-remote running?)", opt.ctl, strerror(errno)); return -1; }
    char line[64]; int n = snprintf(line, sizeof line, "%s\n", cmd);
    int r = write(fd, line, (size_t)n) == n ? 0 : -1;
    if (r) LOG("control file: %s", strerror(errno));
    close(fd);
    return r;
}
static void ctl(const char *cmd) { if (!ctl_write(cmd)) LOG("command from Home Assistant: %s", cmd); }
static void ctl_quiet(const char *cmd) { ctl_write(cmd); }

static char status_mode = '2';         /* the radio's mode from the last status (width index) */

/* "N" or "-N", at most 5 digits: the only numbers that go into the control file */
static int plain_int(const char *p) {
    const char *c = p + (*p == '-');
    if (!*c || strlen(c) > 5) return 0;
    for (; *c; c++) if (*c < '0' || *c > '9') return 0;
    return 1;
}
static int known_name(const char *grp, const char *name) {
    for (size_t i = 0; i < sizeof NUMS / sizeof NUMS[0]; i++) if (!strcmp(NUMS[i].grp, grp) && !strcmp(NUMS[i].name, name)) return 1;
    for (size_t i = 0; i < sizeof SWITCHES / sizeof SWITCHES[0]; i++) if (!strcmp(SWITCHES[i].grp, grp) && !strcmp(SWITCHES[i].name, name)) return 1;
    if (!strcmp(grp, "rx")) for (size_t i = 0; i < sizeof SELECTS / sizeof SELECTS[0]; i++) if (!strcmp(SELECTS[i].name, name)) return 1;
    return 0;
}

static void on_publish(size_t n) {
    if (n < 2) return;
    size_t tl = (size_t)rx[0] << 8 | rx[1];
    if (tl + 2 > n || tl > 250) return;
    char topic[256]; memcpy(topic, rx + 2, tl); topic[tl] = 0;
    char payload[64]; size_t pl = n - 2 - tl; if (pl > sizeof payload - 1) pl = sizeof payload - 1;
    memcpy(payload, rx + 2 + tl, pl); payload[pl] = 0;
    size_t bl = strlen(opt.topic);
    if (!strcmp(topic, "homeassistant/status")) { if (!strcmp(payload, "online")) announce(); return; }
    if (strncmp(topic, opt.topic, bl) || topic[bl] != '/') return;
    const char *t = topic + bl + 1;
    if (!strcmp(t, "power/set")) { if (!strcmp(payload, "ON")) ctl("power on"); else if (!strcmp(payload, "OFF")) ctl("power off"); }
    else if (!strcmp(t, "unkey")) ctl("unkey");
    else if (!strcmp(t, "atu/tune")) ctl("atu tune");
    else if (!strcmp(t, "wspr/send")) ctl("wspr next");
    else if (!strcmp(t, "wspr/stop")) ctl("wspr cancel");
    else if (!strcmp(t, "mode/set")) {
        for (size_t i = 0; i < NMODES; i++) if (!strcmp(payload, MODES[i])) { char c[32]; snprintf(c, sizeof c, "mode %s", MODES[i]); ctl(c); return; }
        LOG("Home Assistant: unknown mode ignored");
    } else if (!strcmp(t, "band/set")) {
        for (size_t i = 0; i < NBANDS; i++) if (!strcmp(payload, BANDS[i].label)) { char c[32]; snprintf(c, sizeof c, "band %s", BANDS[i].name); ctl(c); return; }
        LOG("Home Assistant: unknown band ignored");
    } else if (!strcmp(t, "power_w/set")) {
        if (plain_int(payload) && payload[0] != '-') { char c[32]; snprintf(c, sizeof c, "power %d", atoi(payload)); ctl(c); }
        else LOG("Home Assistant: power: not a number, ignored");
    } else if (!strcmp(t, "width/set")) {
        const int *w = status_mode == '1' || status_mode == '2' ? W_SSB : W_CW;
        int nw = status_mode == '1' || status_mode == '2' ? (int)(sizeof W_SSB / sizeof W_SSB[0]) : (int)(sizeof W_CW / sizeof W_CW[0]);
        int hz = !strcmp(payload, "default") ? 0 : atoi(payload);
        for (int i = 0; i < nw; i++) if (w[i] == hz && (hz || !strcmp(payload, "default"))) { char c[32]; snprintf(c, sizeof c, "rx width %d", i); ctl(c); return; }
        LOG("Home Assistant: width %.20s does not exist in this mode, ignored", payload);
    } else if (!strncmp(t, "rx/", 3) || !strncmp(t, "txc/", 4)) {
        char grp[4], name[12]; const char *slash = strchr(t, '/'), *end = slash ? strchr(slash + 1, '/') : NULL;
        size_t gl = (size_t)(slash - t), nl = end ? (size_t)(end - slash - 1) : 0;
        if (!end || strcmp(end, "/set") || gl >= sizeof grp || nl == 0 || nl >= sizeof name) return;
        memcpy(grp, t, gl); grp[gl] = 0; memcpy(name, slash + 1, nl); name[nl] = 0;
        if (!known_name(grp, name) || !plain_int(payload)) { LOG("Home Assistant: %s %s: ignored", grp, name); return; }
        char c[48]; snprintf(c, sizeof c, "%s %s %d", grp, name, atoi(payload)); ctl(c);
    }
}

/* The parts of the status that should reach HA at once when they change. */
static void signature(const char *s, char *out, size_t n) {
    static const char *const keys[] = { "\"power\":", "\"keyed\":", "\"client\":", "\"state\":", "\"allow_tx\":", "\"count\":", "\"times\":",
                                        "\"freq\":", "\"mode\":", "\"pc_w\":", "\"tune_last\":" };
    size_t o = 0;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        const char *p = strstr(s, keys[i]);
        int lim = strcmp(keys[i], "\"tune_last\":") ? 24 : 80;      /* the tune result: up to its time */
        for (int k = 0; p && k < lim && p[k] && p[k] != ',' && o < n - 1; k++) out[o++] = p[k];
    }
    /* the radio's controls: the whole objects */
    static const char *const objs[] = { "\"rx\":{", "\"txc\":{" };
    for (size_t i = 0; i < 2; i++) {
        const char *p = strstr(s, objs[i]);
        for (int k = 0; p && k < 400 && p[k] && p[k] != '}' && o < n - 1; k++) out[o++] = p[k];
    }
    out[o] = 0;
    const char *m = strstr(s, "\"mode\":\"");
    if (m) status_mode = m[8];
}

static void load_creds(void) {
    FILE *f = fopen(opt.creds, "r");
    if (!f) { fprintf(stderr, "mango-remote-mqtt: cannot read %s: %s\n", opt.creds, strerror(errno)); exit(1); }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '='); if (!v) continue; *v++ = 0;
        if (!strcmp(line, "host")) snprintf(host, sizeof host, "%s", v);
        else if (!strcmp(line, "port")) port = atoi(v);
        else if (!strcmp(line, "user")) snprintf(user, sizeof user, "%s", v);
        else if (!strcmp(line, "password")) snprintf(pass, sizeof pass, "%s", v);
        else if (!strcmp(line, "topic") && v[0]) {
            for (char *c = v; *c; c++) if (*c == '#' || *c == '+' || *c == ' ') *c = '_';   /* no wildcards in our own topic */
            snprintf(topic_buf, sizeof topic_buf, "%s", v); opt.topic = topic_buf; opt.node = topic_buf;
        }
    }
    fclose(f);
    if (!host[0]) { fprintf(stderr, "mango-remote-mqtt: %s has no host= line\n", opt.creds); exit(1); }
}

static void usage(void) {
    fprintf(stderr, "usage: mango-remote-mqtt [--credentials FILE] [--status FILE] [--ctl FILE] [--topic BASE] [--node ID] [--name NAME]\n"
                    "                [--state-file FILE] [-v]\n");
    exit(2);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
#define ARG(n) (!strcmp(argv[i], n) && i + 1 < argc)
        if (ARG("--credentials")) opt.creds = argv[++i];
        else if (ARG("--status")) opt.status = argv[++i];
        else if (ARG("--ctl")) opt.ctl = argv[++i];
        else if (ARG("--topic")) opt.topic = argv[++i];
        else if (ARG("--node")) opt.node = argv[++i];
        else if (ARG("--name")) opt.name = argv[++i];
        else if (ARG("--state-file")) opt.state_file = argv[++i];
        else if (!strcmp(argv[i], "-v")) opt.verbose = 1;
        else usage();
    }
    load_creds();
    snprintf(device_json, sizeof device_json,
        "{\"identifiers\":[\"mango-remote-%s\"],\"name\":\"%s\",\"manufacturer\":\"Yaesu\",\"model\":\"FT-710 via mango-remote\"}",
        opt.node, opt.name);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    char t_avail[160], t_server[160], t_state[160], t_sub[160];
    snprintf(t_avail, sizeof t_avail, "%s/availability", opt.topic);
    snprintf(t_server, sizeof t_server, "%s/server", opt.topic);
    snprintf(t_state, sizeof t_state, "%s/state", opt.topic);
    snprintf(t_sub, sizeof t_sub, "%s/#", opt.topic);
    int backoff = 2;

    while (!g_stop) {
        state("connecting", "%s:%d", host, port);
        sock = tcp_connect();
        if (sock < 0) { state("error", "cannot reach %s:%d", host, port); goto retry; }
        struct timeval tv = { 10, 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        size_t n;
        if (mqtt_connect() || read_packet(&n) != 0x20 || n < 2) { LOG("broker %s:%d: no CONNACK", host, port); state("error", "%s:%d is not an MQTT broker?", host, port); goto drop; }
        if (rx[1]) {
            LOG("broker %s:%d refused the login (code %d)", host, port, rx[1]);
            state("error", rx[1] == 4 || rx[1] == 5 ? "login refused: user or password wrong" : "broker refused the connection (code %d)", rx[1]);
            backoff = 60; goto drop;
        }
        LOG("connected to %s:%d as %s", host, port, user[0] ? user : "(anonymous)");
        state("connected", "%s:%d as %s, topic %s", host, port, user[0] ? user : "anonymous", opt.topic);
        backoff = 2;
        publish(t_avail, "online", 1);
        announce();
        subscribe(1, t_sub);
        subscribe(2, "homeassistant/status");
        {
            char last_sig[1024] = "", server_state[8] = "";
            double last_pub = 0, last_ping = mono(), ping_sent = 0, last_hass = 0;
            while (!g_stop) {
                struct pollfd pf = { .fd = sock, .events = POLLIN };
                int r = poll(&pf, 1, 1000);
                if (r < 0 && errno != EINTR) break;
                if (r > 0) {
                    int type = read_packet(&n);
                    if (type < 0) { LOG("broker connection lost"); state("error", "connection lost, reconnecting"); break; }
                    if ((type & 0xF0) == 0x30) on_publish(n);
                    else if (type == 0xD0) ping_sent = 0;     /* PINGRESP */
                }
                double t = mono();
                /* status: changes of the important fields at once, otherwise every 10 s */
                char buf[4096]; struct stat sb;
                int fd = open(opt.status, O_RDONLY | O_CLOEXEC);
                ssize_t got = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
                int fresh = fd >= 0 && fstat(fd, &sb) == 0 && time(NULL) - sb.st_mtime < 10;
                if (fd >= 0) close(fd);
                const char *srv = fresh && got > 0 ? "online" : "offline";
                if (strcmp(srv, server_state)) { publish(t_server, srv, 1); snprintf(server_state, sizeof server_state, "%s", srv); }
                if (got > 0) {
                    buf[got] = 0;
                    buf[strcspn(buf, "\n")] = 0;
                    char sig[1024]; signature(buf, sig, sizeof sig);
                    if (strcmp(sig, last_sig) || t - last_pub >= 10) {
                        if (publish(t_state, buf, 1)) break;
                        snprintf(last_sig, sizeof last_sig, "%s", sig); last_pub = t;
                    }
                }
                /* ask the server to keep the radio's controls fresh for HA (it does so slowly) */
                if (fresh && (!last_hass || t - last_hass >= 30)) { ctl_quiet("hass"); last_hass = t; }
                if (t - last_ping >= 30) {
                    if (ping_sent && t - ping_sent > 30) { LOG("broker does not answer PINGREQ"); break; }
                    if (packet(0xC0, NULL, 0)) break;
                    if (!ping_sent) ping_sent = t;
                    last_ping = t;
                }
            }
        }
        if (g_stop) { publish(t_avail, "offline", 1); packet(0xE0, NULL, 0); }   /* clean DISCONNECT */
    drop:
        close(sock); sock = -1;
    retry:
        if (g_stop) break;
        for (int i = 0; i < backoff && !g_stop; i++) sleep(1);
        if (backoff < 60) backoff *= 2;
    }
    state("stopped", "");
    LOG("stopped");
    return 0;
}
