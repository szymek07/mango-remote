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
 * Commands: <topic>/power/set ON|OFF, <topic>/unkey, <topic>/wspr/send,
 * <topic>/wspr/stop.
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

static void disc(const char *component, const char *object, const char *fields) {
    char topic[200], payload[2000];
    snprintf(topic, sizeof topic, "homeassistant/%s/%s/%s/config", component, opt.node, object);
    snprintf(payload, sizeof payload,
        "{\"unique_id\":\"%s_%s\",\"object_id\":\"%s_%s\",\"device\":%s,"
        "\"availability\":[{\"topic\":\"%s/availability\"},{\"topic\":\"%s/server\"}],\"availability_mode\":\"all\",%s}",
        opt.node, object, opt.node, object, device_json, opt.topic, opt.topic, fields);
    publish(topic, payload, 1);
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
    D("button", "wspr_send", "\"name\":\"WSPR send\",\"command_topic\":\"%s/wspr/send\",\"icon\":\"mdi:send\"", opt.topic);
    D("button", "wspr_stop", "\"name\":\"WSPR stop\",\"command_topic\":\"%s/wspr/stop\",\"icon\":\"mdi:cancel\"", opt.topic);
#undef D
    LOG("discovery published (14 entities, node %s)", opt.node);
}

/* ---- status and commands ------------------------------------------------------ */
static void ctl(const char *cmd) {
    int fd = open(opt.ctl, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0) { LOG("control file %s: %s (is mango-remote running?)", opt.ctl, strerror(errno)); return; }
    char line[64]; int n = snprintf(line, sizeof line, "%s\n", cmd);
    if (write(fd, line, (size_t)n) != n) LOG("control file: %s", strerror(errno));
    close(fd);
    LOG("command from Home Assistant: %s", cmd);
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
    else if (!strcmp(t, "wspr/send")) ctl("wspr next");
    else if (!strcmp(t, "wspr/stop")) ctl("wspr cancel");
}

/* The parts of the status that should reach HA at once when they change. */
static void signature(const char *s, char *out, size_t n) {
    static const char *const keys[] = { "\"power\":", "\"keyed\":", "\"client\":", "\"state\":", "\"allow_tx\":", "\"count\":", "\"times\":" };
    size_t o = 0;
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        const char *p = strstr(s, keys[i]);
        for (int k = 0; p && k < 24 && p[k] && p[k] != ',' && o < n - 1; k++) out[o++] = p[k];
    }
    out[o] = 0;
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
            char last_sig[256] = "", server_state[8] = "";
            double last_pub = 0, last_ping = mono(), ping_sent = 0;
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
                    char sig[256]; signature(buf, sig, sizeof sig);
                    if (strcmp(sig, last_sig) || t - last_pub >= 10) {
                        if (publish(t_state, buf, 1)) break;
                        snprintf(last_sig, sizeof last_sig, "%s", sig); last_pub = t;
                    }
                }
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
