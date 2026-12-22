/*
 * mango-remote — an open stand-in for Yaesu's SCU-LAN10, in C.
 *
 * Speaks the SCU-LAN10 UDP protocol as a server (base port +0 ctrl, +1 CAT,
 * +2 audio, +3 scope) and drives the FT-710 directly over its USB port:
 *   - CP2105 interface 0: CAT (38400 baud), interface 1: held with RTS/DTR low,
 *   - C-Media codec: RX/TX audio through arecord/aplay (configurable commands),
 *   - FTDI FT4222: the band scope over SPI, via usbdevfs (no libft4222).
 * Findings behind each rule: README.
 *
 * FT4222 (band scope), after flashprog's open driver (ft4222_spi.c, studied,
 * not copied) and FTDI AN_329: vendor control requests, wIndex 1 on a
 * 2-interface chip: 0x00 value 0/1/2 = reset SIO / flush out / flush in;
 * 0x21 value (data << 8 | cmd) = config: 0x04 system clock (1 = 24 MHz),
 * 0x05 mode (3 = SPI master), 0x42 io lines, 0x43 CS active level, 0x44 clock
 * divider (log2), 0x45 clock idle, 0x46 capture edge, 0x48 CS mask, 0x49 reset
 * transaction, 0x4a SPI reset. Single-line SPI is full duplex: each byte
 * written to bulk OUT clocks one in; bulk IN returns them in USB packets that
 * each start with two status bytes. FT-710 parameters (POTACAT
 * helpers/yaesu-scope, after wfview): 24 MHz / 64, idle high, leading edge,
 * CS0 low, 4096-byte frames ending FF 01 EE 01. Here 24 MHz / 32 (--scope-div 5): measured on
 * the Mango over USB 1.1 (2026-11-15): /64 7.9 frames/s, /32 15.3, /16 15.5 (one loss),
 * /8 and /4 collapse to 2-3 frames/s.
 *
 * Safety (2026-11-15 incident: a USB reset at 100 W left the radio keyed by a
 * latched CAT TX1; until it was switched off by hand):
 *   - receive only unless --allow-tx: TX1/TX2/MX1, KY and AC002/AC003 (tune) are dropped;
 *   - a key command waits for fresh reads of tuner, TX frequency (VFO B when
 *     split), mode and power and runs only when the tuner is on (AC001;), the
 *     whole occupied bandwidth lies inside the band plan (--band-plan, default
 *     de-a: German class A, AFuV Anlage 1, BGBl. 2024 I Nr. 175; us-e/a/g/t: FCC
 *     Part 97 by licence class, with mode subbands) and the power
 *     setting is within the lowest limit the signal touches (ERP limits are
 *     applied to the transmitter power, the antenna gain being unknown);
 *   - SWR guard: while keyed (and up to 60 s after a KY message) RM6; is read
 *     every 200 ms; two readings above --swr-max in a row send TX0; and refuse
 *     keying for 10 s;
 *   - a KY message cannot be stopped by TX0; (FT-710, measured 2026-11-15: the
 *     radio keeps reporting TX2 until the message ends) and the CAT reference
 *     has no stop for it. Switching break-in off (BI0;) unkeys within ~1 s, so
 *     every unkey during a CW message (client TX0;, control unkey, SWR guard,
 *     session end, silent client) also sends BI0;. BK-IN goes back on (BI1;)
 *     right before the next KY or after 60 s, unless the client set BI itself.
 *     Measured on the FT-710: BI0; stopped one message within 0.8 s but not a
 *     second one (the radio ignored CAT for ~1 s then) – a best effort, not a
 *     guarantee;
 *   - stuck-TX watchdog: after every unkey (1 s grace) and after the expected
 *     end of a KY message (its text from KM/KY, the speed from KS, +25 % and
 *     3 s) the radio must report TX0. Two TX readings in a row: BI0; + TX0;.
 *     Still sending 3 s later with RF out (RM5): PS0; (radio off) and no keying
 *     for 60 s; TX state without output power: BI0;/TX0; again. While a KY message
 *     runs, TX state and output power are logged on every change (CW trace).
 *     (2026-11-15: a 2 s callsign at 100 W stayed keyed ~11 s, most likely RF
 *     into the straight key on the rear KEY jack; TX0; does not stop KY.)
 *   - TX0; when the client is silent 2 s, after --max-tx s (default 90; a WSPR
 *     beacon transmission has its own limit of 116 s), at session end,
 *     on exit and every time the serial ports come back after a USB reset;
 *   - PTT is CAT only. RTS keying (radio RPTT SELECT = RTS) keyed the radio
 *     whenever the host was off or booting; the RTS port is opened only to
 *     hold RTS/DTR low. The radio's TX TIME OUT TIMER is the last line.
 *
 * WSPR beacon (--wspr-call/--wspr-locator/--wspr-freqs, issue #9): while no
 * client is connected and the router clock is NTP-synced (--wspr-time-file,
 * written by openwrt/ntp.hotplug), a share of the even-minute slots transmit one
 * WSPR message (wspr.c): the radio's VFO A frequency, mode and power are saved,
 * set to the beacon frequency, DATA-U and --wspr-power, then the same pre-key
 * checks as for a client run (tuner, band plan, power, SWR guard, lockouts) and
 * the 110.6 s of audio go out through --play-cmd. A client logging in, an unkey
 * from the control file or any guard ends it; the saved settings are put back.
 *
 * rigctld port (--rigctld-port, see "rigctld port" below): Hamlib's network protocol for
 * logging programs, answered from the radio state the server keeps (rs, rs_poll). It sets
 * frequency, mode and split unless something transmits, and never keys.
 *
 * Build: see Makefile (zig cc, static, mipsel-linux-musleabi for the Mango).
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usbdevice_fs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "wspr.h"

/* ---- protocol ---------------------------------------------------------- */
enum { P_CTRL, P_CAT, P_AUDIO, P_SCOPE, NPORTS };
static const char *PORT_NAME[NPORTS] = { "ctrl", "cat", "audio", "scope" };
static const uint8_t CHANNEL_OF[NPORTS] = { 0xFC, 0xFD, 0xFE, 0xFA };
enum { M_LOGOUT = 0x00, M_SETUP = 0x01, M_AUTH = 0x03, M_KEEPALIVE = 0x05, M_PORT_INIT = 0x06, M_DATA = 0x07, M_ACK = 0x80 };
#define RATE 16000
#define CHANNELS 2
#define FRAME_BYTES 640            /* 10 ms of 16 kHz stereo S16LE */
#define SCOPE_FRAME 4096
#define CAT_BIN_MAX 16384        /* longest binary CAT reply (the FT-710's E8 is 10674 bytes) */
static const uint8_t CAPS[6] = { 0x00, 0x01, 0x25, 0x01, 0x3F, 0x51 };
static const uint8_t SYNC[4] = { 0xFF, 0x01, 0xEE, 0x01 };
static uint8_t GT[256];

static void gtable_init(void) {
    static const int off[4] = { 0, 0xFF, 0xFE, 5 };
    for (int i = 0; i < 256; i++) GT[i] = (uint8_t)((4 * (i / 4) + 6 + off[i % 4]) & 0xFF);
}

static void xor_body(uint8_t *dst, const uint8_t *src, size_t n, uint8_t key) {
    for (size_t i = 0; i < n; i++) dst[i] = src[i] ^ key ^ GT[i & 0xFF];
}

/* 5A 5A | u16 len | 00 01 | 8-byte keyed header | XOR'd body. Returns length. */
static size_t build_pkt(uint8_t *out, uint8_t seq, uint8_t channel, uint8_t msg, const uint8_t *body, size_t n) {
    uint8_t k = (uint8_t)(rand() & 0xFF);
    out[0] = 0x5A; out[1] = 0x5A;
    out[2] = (uint8_t)((n + 10) & 0xFF); out[3] = (uint8_t)((n + 10) >> 8);
    out[4] = 0x00; out[5] = 0x01;
    uint8_t *h = out + 6;
    h[0] = seq; h[1] = k ^ seq ^ 0xFC; h[2] = k ^ channel; h[3] = k ^ 0x03;
    h[4] = k ^ msg; h[5] = k; h[6] = k ^ (uint8_t)(n & 0xFF); h[7] = k ^ (uint8_t)(0x07 ^ ((n >> 8) & 0xFF));
    xor_body(out + 14, body, n, k);
    return 14 + n;
}

struct pkt { uint8_t seq, channel, msg; uint8_t body[CAT_BIN_MAX + 64]; size_t n; };   /* E8 written to the radio: 10.7 kB */

static int parse_pkt(const uint8_t *b, size_t len, struct pkt *p) {
    if (len < 14 || b[0] != 0x5A || b[1] != 0x5A || b[4] != 0x00 || b[5] != 0x01) return -1;
    const uint8_t *h = b + 6;
    uint8_t k = h[5], seq = h[0];
    size_t n = (size_t)(h[6] ^ k) | ((size_t)((h[7] ^ k) ^ 0x07) << 8);
    if ((uint8_t)(h[1] ^ k ^ seq) != 0xFC || (uint8_t)(h[3] ^ k) != 0x03 || len - 14 < n || n > sizeof p->body) return -1;
    p->seq = seq; p->channel = h[2] ^ k; p->msg = h[4] ^ k; p->n = n;
    xor_body(p->body, b + 14, n, k);
    return 0;
}

/* ---- options ----------------------------------------------------------- */
static struct {
    const char *band_plan, *status_file, *ctl_fifo;
    const char *radio;                  /* ft710 | ftdx10 | ftdx101: how the tuner is started */
    const char *wspr_call, *wspr_locator, *wspr_freqs, *wspr_time_file, *wspr_schedule, *wspr_sched_freqs, *config_file;
    int wspr_power, wspr_share; double wspr_level;
    const char *bind, *credentials, *cat, *ptt_port, *rec_cmd, *play_cmd, *mixer_cmd, *alsa_card;
    int base_port, baud, allow_tx, verbose, no_scope, prebuffer_ms, scope_div;
    double max_tx, idle_timeout, idle_timeout_tx, swr_max;
    int audio_twice;                    /* every receive audio frame twice (the unit sends once; FT-Control cuts) */
    int listen_port;                    /* 0 = off */
    int rigctld_port;                   /* rigctld protocol for logging programs; 0 = off */
    const char *listen_auth;            /* checks the page's session for the listen port; "" = no check */
    double idle_off;                    /* minutes; 0 = never */
} opt = {
    .listen_auth = "ubus call session access '{\"ubus_rpc_session\":\"%s\",\"scope\":\"access-group\","
                   "\"object\":\"luci-app-mango-remote\",\"function\":\"read\"}'",
    .wspr_call = "", .wspr_locator = "", .wspr_freqs = "", .wspr_time_file = "/tmp/mango-remote.ntp", .wspr_schedule = "", .wspr_sched_freqs = "", .config_file = "",
    .wspr_power = 5, .wspr_share = 20, .wspr_level = 0.5,
    .radio = "ft710", .band_plan = "de-a", .status_file = "/tmp/mango-remote.status", .ctl_fifo = "/tmp/mango-remote.ctl",
    .bind = "0.0.0.0", .credentials = "/etc/mango-remote/credentials", .cat = "auto", .ptt_port = "auto",
    .rec_cmd = "arecord -q -D plughw:CARD=Device -r 16000 -c 2 -f S16_LE -t raw --buffer-time=100000 --period-time=10000",
    .play_cmd = "aplay -q -D plughw:CARD=Device -r 16000 -c 2 -f S16_LE -t raw --buffer-time=600000 --period-time=20000 --start-delay=250000",
    /* AGC off (it pumps), capture +23 dB, playback 0 dB; a USB reset restores the codec's defaults. */
    .mixer_cmd = "amixer -q -c Device sset 'Auto Gain Control' off; amixer -q -c Device sset Mic capture 35; "
                 "amixer -q -c Device sset Speaker playback 37 unmute",
    .alsa_card = "Device",
    .base_port = 50000, .baud = 38400, .prebuffer_ms = 250, .scope_div = 5, .max_tx = 90, .idle_timeout = 60, .idle_timeout_tx = 10, .swr_max = 3.0,
};

/* ---- helpers ----------------------------------------------------------- */
static double now(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static void logf_(const char *fmt, ...) {
    char t[16]; time_t s = time(NULL); struct tm tm; localtime_r(&s, &tm);
    strftime(t, sizeof t, "%H:%M:%S", &tm);
    va_list ap; va_start(ap, fmt);
    pthread_mutex_lock(&log_lock);
    printf("%s ", t); vprintf(fmt, ap); putchar('\n'); fflush(stdout);
    pthread_mutex_unlock(&log_lock);
    va_end(ap);
}
#define LOG(...) logf_(__VA_ARGS__)

static int read_file(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    ssize_t r = read(fd, buf, n - 1); close(fd);
    if (r < 0) return -1;
    buf[r] = 0; return (int)r;
}

static long read_num(const char *dir, const char *name, int base) {
    char p[PATH_MAX], b[64];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    if (read_file(p, b, sizeof b) < 0) return -1;
    return strtol(b, NULL, base);
}

static volatile sig_atomic_t g_stop;
static void on_signal(int s) { (void)s; g_stop = 1; }

/* ---- server state ------------------------------------------------------ */
static int socks[NPORTS];
static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;   /* peers, seq, client */
static struct sockaddr_in peer[NPORTS];
static int peer_ok[NPORTS];
static uint8_t seqs[NPORTS], scope_seq;
static volatile int client_on;          /* a session exists */
static struct in_addr client_ip;
/* Which device: its MAC from the ARP table (the Mango's Wi-Fi bridge sees the real
 * addresses), named in the settings (client_names=MAC=name|MAC=name). */
static char client_mac[18], client_name[64], client_names[800];
/* Which program: none of them names itself in the login (identical bytes), but the
 * first CAT commands differ: POTACAT starts with TX0; (fresh start) or
 * polls the meters at once (RM1;.. when it reconnects mid-session), Yaesu's
 * FT-Control reads FA; then switches PS1;; Yaesu's PC program SCU-LAN10 Remote
 * sends PS1; AI0; AI; and waits for the AI answer
 * before anything else. Unknown sequences stay unnamed and are
 * logged ("client fingerprint"), so more programs can be added. */
static char client_prog[24], client_first[48];

static void client_guess(const char *cmd) {
    if (client_prog[0] || strlen(client_first) + strlen(cmd) >= sizeof client_first) return;
    if (strstr(client_first, cmd)) return;              /* clients send every command twice */
    strcat(client_first, cmd);
    if (!strncmp(client_first, "RM1;", 4) || !strncmp(client_first, "TX0;", 4)) snprintf(client_prog, sizeof client_prog, "POTACAT");
    else if (!strncmp(client_first, "FA;PS1;", 7)) snprintf(client_prog, sizeof client_prog, "FT-Control");
    else if (!strncmp(client_first, "PS1;AI0;", 8)) snprintf(client_prog, sizeof client_prog, "SCU-LAN10 Remote");
    if (client_prog[0]) LOG("client program: %s (first commands %s)", client_prog, client_first);
}
static double client_mac_try;
static int fp_left;                     /* packets of a new session still logged (to tell client programs apart) */

static void client_identify(void) {
    client_mac_try = now();
    FILE *f = fopen("/proc/net/arp", "r"); if (!f) return;
    char line[200], ip[64], mac[32]; const char *want = inet_ntoa(client_ip);
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "%63s %*s %*s %31s", ip, mac) == 2 && !strcmp(ip, want) && strcmp(mac, "00:00:00:00:00:00")) {
            snprintf(client_mac, sizeof client_mac, "%s", mac);
            break;
        }
    fclose(f);
    client_name[0] = 0;
    if (!client_mac[0]) return;
    for (const char *p = client_names; *p; ) {           /* MAC=name|MAC=name */
        const char *e = strchr(p, '|'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n > 18 && !strncasecmp(p, client_mac, 17) && p[17] == '=') { snprintf(client_name, sizeof client_name, "%.*s", (int)(n - 18), p + 18); break; }
        p += n + (e ? 1 : 0);
    }
    LOG("client %s is %s%s%s", want, client_mac, client_name[0] ? ", known as " : " (not named yet)", client_name);
}
static uint8_t sid;
static double last_rx, session_start;
static char last_refusal[200]; static double last_refusal_t;
static char user_ok[64], pass_ok[64];

static struct {
    unsigned long cat_in, cat_out, audio_out, tx_audio, tx_dropped, blocked, scope_out, swr_trips, stuck,
                  scope_skips, scope_resyncs;
} st;

static void send_to(int port, uint8_t msg, const uint8_t *body, size_t n, int channel, int scope_data) {
    uint8_t buf[(CAT_BIN_MAX > SCOPE_FRAME ? CAT_BIN_MAX : SCOPE_FRAME) + 64];
    pthread_mutex_lock(&net_lock);
    if (!peer_ok[port]) { pthread_mutex_unlock(&net_lock); return; }
    struct sockaddr_in to = peer[port];
    uint8_t s = scope_data ? ++scope_seq : ++seqs[port];
    pthread_mutex_unlock(&net_lock);
    size_t len = build_pkt(buf, s, channel < 0 ? CHANNEL_OF[port] : (uint8_t)channel, msg, body, n);
    if (sendto(socks[port], buf, len, 0, (struct sockaddr *)&to, sizeof to) < 0 && opt.verbose)
        LOG("%s: send failed: %s", PORT_NAME[port], strerror(errno));
}

/* ---- serial (CP2105) ----------------------------------------------------- */
static int cat_fd = -1, ptt_fd = -1, ports_missing_logged;

static int find_cp2105(char cat[64], char ptt[64]) {
    cat[0] = ptt[0] = 0;
    DIR *d = opendir("/sys/class/tty"); if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "ttyUSB", 6)) continue;
        char p[PATH_MAX], dev[PATH_MAX], drv[PATH_MAX];
        snprintf(p, sizeof p, "/sys/class/tty/%s/device", e->d_name);
        if (!realpath(p, dev)) continue;
        snprintf(p, sizeof p, "%s/driver", dev);
        if (!realpath(p, drv) || strcmp(strrchr(drv, '/') + 1, "cp210x")) continue;
        char *slash = strrchr(dev, '/'); if (!slash) continue;
        *slash = 0;                                   /* parent = interface dir, e.g. 2-1.1:1.0 */
        char *dot = strrchr(dev, '.'); if (!dot) continue;
        int num = atoi(dot + 1);
        char node[64]; snprintf(node, sizeof node, "/dev/%s", e->d_name);
        struct stat sb;
        if (stat(node, &sb) || !S_ISCHR(sb.st_mode)) continue;
        if (num == 0) snprintf(cat, 64, "%s", node);
        else if (num == 1) snprintf(ptt, 64, "%s", node);
    }
    closedir(d);
    return 0;
}

static speed_t baud_const(int b) {
    switch (b) { case 4800: return B4800; case 9600: return B9600; case 19200: return B19200;
                 case 57600: return B57600; case 115200: return B115200; default: return B38400; }
}

static int open_serial(const char *path, int quiet_lines) {
    struct stat sb;
    if (stat(path, &sb) || !S_ISCHR(sb.st_mode)) { errno = ENODEV; return -1; }
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    int lines = TIOCM_RTS | TIOCM_DTR;
    if (quiet_lines) ioctl(fd, TIOCMBIC, &lines);     /* the kernel raised them on open */
    struct termios t;
    if (tcgetattr(fd, &t)) { close(fd); return -1; }
    cfmakeraw(&t);
    t.c_cflag |= CS8 | CREAD | CLOCAL | HUPCL;
    t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
    cfsetispeed(&t, baud_const(opt.baud)); cfsetospeed(&t, baud_const(opt.baud));
    if (tcsetattr(fd, TCSANOW, &t)) { close(fd); return -1; }
    tcflush(fd, TCIOFLUSH);
    if (quiet_lines) ioctl(fd, TIOCMBIC, &lines);
    return fd;
}

static void serial_lost(const char *why) {
    if (cat_fd >= 0) close(cat_fd);
    if (ptt_fd >= 0) close(ptt_fd);
    cat_fd = ptt_fd = -1;
    LOG("radio serial ports lost (%s); reopening", why);
}

static double cat_unanswered_since;      /* first write without a valid reply since; 0 = answered */

/* The port is non-blocking: a long write (E8 to the radio, 10.7 kB, 2.8 s at 38400
 * baud) goes in parts as the driver's buffer drains; the loop waits for that. */
static int cat_write_n(const char *cmd, size_t n) {
    if (cat_fd < 0) { LOG("CAT %.*s not sent: radio serial port not open", (int)strnlen(cmd, n), cmd); return -1; }
    size_t o = 0; double t0 = now();
    while (o < n) {
        ssize_t w = write(cat_fd, cmd + o, n - o);
        if (w > 0) { o += (size_t)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && now() - t0 < 10) {
            struct pollfd pw = { cat_fd, POLLOUT, 0 };
            poll(&pw, 1, 100);
            continue;
        }
        serial_lost(w < 0 ? strerror(errno) : "write stalled");
        return -1;
    }
    if (!cat_unanswered_since) cat_unanswered_since = now();
    return 0;
}
static int cat_write(const char *cmd) { return cat_write_n(cmd, strlen(cmd)); }

/* The server's own queries (pre-key reads, watchdogs, trace): their replies are
 * consumed here and not forwarded, so the client sees only replies to what it
 * asked, as with the real unit. POTACAT's TX display hung after KY messages
 * while every one of these TX2;/TX0;/RM5/MX/VX replies reached it. A table entry
 * expires after 2 s, so a lost reply cannot swallow a later one for the client. */
static struct { char key[4]; int n; double t; } own[16];

static void reply_key(const char *r, char key[4]) {
    size_t k = !strncmp(r, "RM", 2) ? 3 : 2;   /* RM5/RM6 differ in the third character */
    memcpy(key, r, k); key[k] = 0;
}

static int own_query(const char *cmd) {
    char key[4]; reply_key(cmd, key);
    double t = now();
    int free_i = -1;
    for (int i = 0; i < 16; i++) {
        if (own[i].n && t - own[i].t > 2.0) own[i].n = 0;
        if (own[i].n && !strcmp(own[i].key, key)) { own[i].n++; own[i].t = t; free_i = -2; break; }
        if (!own[i].n && free_i == -1) free_i = i;
    }
    if (free_i >= 0) { snprintf(own[free_i].key, sizeof own[free_i].key, "%s", key); own[free_i].n = 1; own[free_i].t = t; }
    return cat_write(cmd);
}

/* 1 if this reply answers one of the server's own queries (and is consumed). */
static int own_reply(const char *r) {
    char key[4]; reply_key(r, key);
    double t = now();
    for (int i = 0; i < 16; i++)
        if (own[i].n && !strcmp(own[i].key, key)) {
            if (t - own[i].t > 2.0) { own[i].n = 0; return 0; }
            own[i].n--;
            return 1;
        }
    return 0;
}

static double keyed_at;          /* 0 = receive */
/* Radio power for the status: the CP2105 (CAT) runs on USB power and stays when the
 * radio is switched off, the audio codec goes. While no client is connected the
 * server also asks PS; every 3 s. */
static char ps_state;            /* '0', '1' or 0 = no answer yet */
static double ps_answer_t, ps_query_t;
static void serial_ensure(void) {
    if (cat_fd >= 0) return;
    char cat[64], ptt[64];
    if (!strcmp(opt.cat, "auto") || !strcmp(opt.ptt_port, "auto")) find_cp2105(cat, ptt);
    if (strcmp(opt.cat, "auto")) snprintf(cat, sizeof cat, "%s", opt.cat);
    if (strcmp(opt.ptt_port, "auto")) snprintf(ptt, sizeof ptt, "%s", opt.ptt_port);
    if (!cat[0]) {
        if (!ports_missing_logged) { LOG("radio serial ports not there; waiting"); ports_missing_logged = 1; }
        return;
    }
    if (ptt[0]) ptt_fd = open_serial(ptt, 1);
    cat_fd = open_serial(cat, 0);
    if (cat_fd < 0) {
        if (!ports_missing_logged) { LOG("radio serial port %s not usable yet: %s", cat, strerror(errno)); ports_missing_logged = 1; }
        if (ptt_fd >= 0) { close(ptt_fd); ptt_fd = -1; }
        return;
    }
    ports_missing_logged = 0;
    LOG("radio serial ports open: CAT %s, RTS held low on %s; sending TX0; to be safe", cat, ptt[0] ? ptt : "(none)");
    cat_write("TX0;");
    if (keyed_at > 0) { LOG("the radio came back while keyed by this server: now in receive (TX0; sent)"); keyed_at = 0; }
}

/* ---- audio (arecord / aplay as child processes) -------------------------- */
static pid_t rec_pid, play_pid;
static int rec_fd = -1, play_fd = -1;
static double rec_started, play_last;
static uint8_t rec_buf[FRAME_BYTES]; static size_t rec_have;
static uint16_t rec_seq;
static double rx_level_db = -99;        /* RX audio level of the last frame, dBFS */
static int codec_missing_logged;

static pid_t spawn(const char *cmd, int *fd, int want_stdout) {
    int p[2];
    if (pipe(p)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        if (want_stdout) { dup2(p[1], 1); } else { dup2(p[0], 0); }
        close(p[0]); close(p[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 2); if (!want_stdout) dup2(dn, 1); }
        signal(SIGPIPE, SIG_DFL);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (want_stdout) { close(p[1]); *fd = p[0]; } else { close(p[0]); *fd = p[1]; }
    fcntl(*fd, F_SETFL, fcntl(*fd, F_GETFL) | O_NONBLOCK);
    fcntl(*fd, F_SETFD, FD_CLOEXEC);
    return pid;
}

static void reap(pid_t *pid, int *fd) {
    if (*fd >= 0) { close(*fd); *fd = -1; }
    if (*pid > 0) { kill(*pid, SIGTERM); waitpid(*pid, NULL, 0); *pid = 0; }
}

static void set_mixer(void) { if (opt.mixer_cmd[0]) { int r = system(opt.mixer_cmd); (void)r; } }

static int codec_present(void) {
    if (!opt.alsa_card[0]) return 1;
    char b[4096], want[80];
    if (read_file("/proc/asound/cards", b, sizeof b) < 0) return 0;
    snprintf(want, sizeof want, "[%s", opt.alsa_card);
    for (char *s = b, *d = b; ; s++) { if (*s != ' ') *d++ = *s; if (!*s) break; }  /* drop spaces */
    return strstr(b, want) != NULL;
}

static void start_audio(void) {
    if (rec_pid) return;
    set_mixer();
    rec_pid = spawn(opt.rec_cmd, &rec_fd, 1);
    rec_started = now(); rec_have = 0;
    LOG("RX audio streaming (16 kHz stereo, 10 ms frames)");
}
static void stop_audio(void) { reap(&rec_pid, &rec_fd); }
static int nlisten;                     /* browsers listening to the receiver (listen port) */
static void listen_feed(const uint8_t *frame);

static void on_rec_readable(void) {
    for (;;) {
        ssize_t r = read(rec_fd, rec_buf + rec_have, FRAME_BYTES - rec_have);
        if (r == 0) { reap(&rec_pid, &rec_fd); rec_pid = -1; return; }   /* ended: main loop decides */
        if (r < 0) return;
        rec_have += (size_t)r;
        if (rec_have < FRAME_BYTES) continue;
        uint8_t body[24 + FRAME_BYTES] = { 0 };
        rec_seq++;
        body[0] = rec_seq & 0xFF; body[1] = rec_seq >> 8;
        body[2] = 1; body[3] = CHANNELS;
        body[4] = RATE & 0xFF; body[5] = (RATE >> 8) & 0xFF;
        body[8] = opt.audio_twice ? 1 : 0;              /* resend count; 9..15 reserved */
        body[16] = 2000 & 0xFF; body[17] = 2000 >> 8;      /* playback latency, as the unit (2026-12-22 capture) */
        body[18] = 1000 & 0xFF; body[19] = 1000 >> 8;      /* record latency */
        body[20] = 100; body[21] = 100;
        body[22] = FRAME_BYTES & 0xFF; body[23] = FRAME_BYTES >> 8;
        memcpy(body + 24, rec_buf, FRAME_BYTES);
        {   /* level of the left channel, for the CW trace (receiver muted while transmitting) */
            double sum = 0; int n = 0;
            for (size_t i = 0; i + 1 < FRAME_BYTES; i += 4) { int16_t v = (int16_t)(rec_buf[i] | rec_buf[i + 1] << 8); sum += (double)v * v; n++; }
            rx_level_db = n && sum > 0 ? 10 * log10(sum / n / (32768.0 * 32768.0)) : -99;
        }
        send_to(P_AUDIO, M_DATA | M_ACK, body, sizeof body, -1, 0);
        if (opt.audio_twice) send_to(P_AUDIO, M_DATA | M_ACK, body, sizeof body, -1, 0);   /* same number: a loss costs nothing */
        st.audio_out++;
        if (nlisten) listen_feed(rec_buf);
        rec_have = 0;
    }
}

static void stop_play(void) {
    if (!play_pid) return;
    reap(&play_pid, &play_fd);
    LOG("TX audio: playback stopped");
}

static int last_tx_seq = -1;
static void on_tx_audio(const uint8_t *b, size_t n) {
    if (n < 28) return;                                 /* the empty frame that opens the stream */
    if (!opt.allow_tx) { st.tx_dropped++; return; }
    int seq16 = b[4] | b[5] << 8;
    uint32_t rate = b[8] | b[9] << 8 | b[10] << 16 | (uint32_t)b[11] << 24;
    size_t len = (size_t)(b[26] | b[27] << 8);
    if (seq16 == last_tx_seq) return;                   /* resend mode: every frame twice */
    last_tx_seq = seq16;
    if (b[6] != 1 || b[7] != CHANNELS || rate != RATE) { LOG("TX audio in format %d/%d ch/%u Hz not supported", b[6], b[7], rate); return; }
    if (len > n - 28) len = n - 28;
    if (!play_pid) {
        set_mixer();
        play_pid = spawn(opt.play_cmd, &play_fd, 0);
        LOG("TX audio: playback to the radio started");
    }
    if (play_fd >= 0 && write(play_fd, b + 28, len) != (ssize_t)len) st.tx_dropped++;
    else st.tx_audio++;
    play_last = now();
}

/* ---- CAT from the client, keying ---------------------------------------- */
/* ---- band plan ----------------------------------------------------------- */
/* Emission classes a segment allows (0 = all). */
enum { E_CW = 1, E_DATA = 2, E_PHONE = 4, E_ALL = 7 };
struct seg { long lo, hi; double watts; int modes; };

/* Germany, class A: AFuV Anlage 1 (BGBl. 2024 I Nr. 175), the bands an HF/6 m
 * radio can reach; limits in watts (PEP, or ERP where marked). No mode subbands. */
static const struct seg PLAN_DE_A[] = {
    {   135700,   137800,   1   , 0 },     /* ERP */
    {   472000,   479000,   1   , 0 },     /* ERP */
    {  1810000,  1850000, 750   , 0 },
    {  1850000,  1890000,  75   , 0 },
    {  1890000,  2000000,  10   , 0 },
    {  3500000,  3800000, 750   , 0 },
    {  5351500,  5366500,   9.14, 0 },     /* ERP */
    {  7000000,  7200000, 750   , 0 },
    { 10100000, 10150000, 150   , 0 },
    { 14000000, 14350000, 750   , 0 },
    { 18068000, 18168000, 750   , 0 },
    { 21000000, 21450000, 750   , 0 },
    { 24890000, 24990000, 750   , 0 },
    { 28000000, 29700000, 750   , 0 },
    { 50000000, 50400000, 750   , 0 },
    { 50400000, 52000000,  25   , 0 },
};

/* USA, FCC Part 97 (97.301, 97.305, 97.313, checked against the text as amended
 * by 91 FR 1430, Jan. 2026), by licence class, 160-6 m. CW is allowed wherever
 * the class has privileges; "data" means RTTY and data. Watts PEP.
 * 60 m (97.303(h), 97.313(i), from 13 Feb. 2026): 5351.5-5366.5 kHz at 9.15 W ERP,
 * and four channels at 100 W ERP. On a channel, phone and data have the carrier
 * 1.5 kHz below the centre (centre +-1.5 kHz, the 3 kHz the check assumes for
 * SSB), CW is on the centre itself (centre +-500 Hz, the CW width the check
 * assumes, so only a dial on the centre passes). The old 5358.5 kHz channel lies
 * inside the new segment.
 * 2200 m and 630 m are left out (they need a UTC registration first). */
#define US_60M_CH(c) { (c) - 1500, (c) + 1500, 100, E_PHONE | E_DATA }, { (c) - 500, (c) + 500, 100, E_CW }
#define US_60M \
    US_60M_CH(5332000), US_60M_CH(5348000), { 5351500, 5366500, 9.15, E_ALL }, \
    US_60M_CH(5373000), US_60M_CH(5405000)
static const struct seg PLAN_US_E[] = {
    {  1800000,  2000000, 1500, E_ALL },
    {  3500000,  3600000, 1500, E_CW | E_DATA }, {  3600000,  4000000, 1500, E_CW | E_PHONE },
    US_60M,
    {  7000000,  7125000, 1500, E_CW | E_DATA }, {  7125000,  7300000, 1500, E_CW | E_PHONE },
    { 10100000, 10150000,  200, E_CW | E_DATA },
    { 14000000, 14150000, 1500, E_CW | E_DATA }, { 14150000, 14350000, 1500, E_CW | E_PHONE },
    { 18068000, 18110000, 1500, E_CW | E_DATA }, { 18110000, 18168000, 1500, E_CW | E_PHONE },
    { 21000000, 21200000, 1500, E_CW | E_DATA }, { 21200000, 21450000, 1500, E_CW | E_PHONE },
    { 24890000, 24930000, 1500, E_CW | E_DATA }, { 24930000, 24990000, 1500, E_CW | E_PHONE },
    { 28000000, 28300000, 1500, E_CW | E_DATA }, { 28300000, 29700000, 1500, E_CW | E_PHONE },
    { 50000000, 50100000, 1500, E_CW },          { 50100000, 54000000, 1500, E_ALL },
};
static const struct seg PLAN_US_A[] = {
    {  1800000,  2000000, 1500, E_ALL },
    {  3525000,  3600000, 1500, E_CW | E_DATA }, {  3700000,  4000000, 1500, E_CW | E_PHONE },
    US_60M,
    {  7025000,  7125000, 1500, E_CW | E_DATA }, {  7125000,  7300000, 1500, E_CW | E_PHONE },
    { 10100000, 10150000,  200, E_CW | E_DATA },
    { 14025000, 14150000, 1500, E_CW | E_DATA }, { 14175000, 14350000, 1500, E_CW | E_PHONE },
    { 18068000, 18110000, 1500, E_CW | E_DATA }, { 18110000, 18168000, 1500, E_CW | E_PHONE },
    { 21025000, 21200000, 1500, E_CW | E_DATA }, { 21225000, 21450000, 1500, E_CW | E_PHONE },
    { 24890000, 24930000, 1500, E_CW | E_DATA }, { 24930000, 24990000, 1500, E_CW | E_PHONE },
    { 28000000, 28300000, 1500, E_CW | E_DATA }, { 28300000, 29700000, 1500, E_CW | E_PHONE },
    { 50000000, 50100000, 1500, E_CW },          { 50100000, 54000000, 1500, E_ALL },
};
static const struct seg PLAN_US_G[] = {
    {  1800000,  2000000, 1500, E_ALL },
    {  3525000,  3600000, 1500, E_CW | E_DATA }, {  3800000,  4000000, 1500, E_CW | E_PHONE },
    US_60M,
    {  7025000,  7125000, 1500, E_CW | E_DATA }, {  7175000,  7300000, 1500, E_CW | E_PHONE },
    { 10100000, 10150000,  200, E_CW | E_DATA },
    { 14025000, 14150000, 1500, E_CW | E_DATA }, { 14225000, 14350000, 1500, E_CW | E_PHONE },
    { 18068000, 18110000, 1500, E_CW | E_DATA }, { 18110000, 18168000, 1500, E_CW | E_PHONE },
    { 21025000, 21200000, 1500, E_CW | E_DATA }, { 21275000, 21450000, 1500, E_CW | E_PHONE },
    { 24890000, 24930000, 1500, E_CW | E_DATA }, { 24930000, 24990000, 1500, E_CW | E_PHONE },
    { 28000000, 28300000, 1500, E_CW | E_DATA }, { 28300000, 29700000, 1500, E_CW | E_PHONE },
    { 50000000, 50100000, 1500, E_CW },          { 50100000, 54000000, 1500, E_ALL },
};
static const struct seg PLAN_US_T[] = {
    {  3525000,  3600000,  200, E_CW },
    {  7025000,  7125000,  200, E_CW },
    { 21025000, 21200000,  200, E_CW },
    { 28000000, 28300000,  200, E_CW | E_DATA }, { 28300000, 28500000,  200, E_CW | E_PHONE },
    { 50000000, 50100000, 1500, E_CW },          { 50100000, 54000000, 1500, E_ALL },
};
static const struct { const char *name; const struct seg *p; size_t n; } PLANS[] = {
#define PLAN(name, t) { name, t, sizeof t / sizeof t[0] }
    PLAN("de-a", PLAN_DE_A), PLAN("us-e", PLAN_US_E), PLAN("us-a", PLAN_US_A),
    PLAN("us-g", PLAN_US_G), PLAN("us-t", PLAN_US_T),
#undef PLAN
};
static int plan_known(const char *name) {
    if (!strcmp(name, "none")) return 1;
    for (size_t i = 0; i < sizeof PLANS / sizeof PLANS[0]; i++) if (!strcmp(PLANS[i].name, name)) return 1;
    return 0;
}

/* Emission class of an FT-710 mode code (MD0x). */
static int mode_class(char md) {
    switch (md) {
    case '3': case '7': return E_CW;                                  /* CW-U, CW-L */
    case '6': case '9': case '8': case 'C': case 'E': case 'A': case 'F': return E_DATA;   /* RTTY, DATA, PSK, DATA-FM */
    default: return E_PHONE;                                          /* SSB, AM, FM and anything unknown */
    }
}

/* Occupied bandwidth around the dial frequency, by FT-710 mode code (MD0x). */
static void occupied(char md, long f, long *lo, long *hi) {
    switch (md) {
    case '1': case '8': *lo = f - 3000; *hi = f; break;              /* LSB, DATA-L */
    case '2': case 'C': *lo = f; *hi = f + 3000; break;              /* USB, DATA-U */
    case '3': case '7': *lo = f - 500; *hi = f + 500; break;         /* CW-U, CW-L */
    case '6': case '9': case 'E': *lo = f - 1000; *hi = f + 1000; break;   /* RTTY, PSK */
    case '5': case 'D': *lo = f - 5000; *hi = f + 5000; break;       /* AM, AM-N */
    default: *lo = f - 8000; *hi = f + 8000; break;                  /* FM and anything unknown */
    }
}

/* NULL if [lo, hi] lies inside the plan and `pc` watts is within every segment it
 * touches; else why not (static buffer). */
static const char *plan_problem(long lo, long hi, int pc, char md) {
    static char why[160];
    if (!strcmp(opt.band_plan, "none")) return NULL;
    const struct seg *p = NULL; size_t n = 0;
    for (size_t k = 0; k < sizeof PLANS / sizeof PLANS[0]; k++)
        if (!strcmp(PLANS[k].name, opt.band_plan)) { p = PLANS[k].p; n = PLANS[k].n; }
    if (!p) { snprintf(why, sizeof why, "unknown band plan %s", opt.band_plan); return why; }
    int mc = mode_class(md);
    long covered = lo; double limit = 1e9;
    for (int pass = 0; pass < 32 && covered < hi; pass++) {          /* walk adjacent segments upwards */
        size_t i;
        for (i = 0; i < n; i++) if (p[i].lo <= covered && covered < p[i].hi && (!p[i].modes || (p[i].modes & mc))) break;
        if (i == n) {
            snprintf(why, sizeof why, "%.4f MHz is outside the band plan (%s) for %s", covered / 1e6, opt.band_plan,
                     mc == E_CW ? "CW" : mc == E_DATA ? "data" : "phone");
            return why;
        }
        if (p[i].watts < limit) limit = p[i].watts;
        covered = p[i].hi;
    }
    if (covered < hi) { snprintf(why, sizeof why, "the signal (%.4f-%.4f MHz) crosses a band edge", lo / 1e6, hi / 1e6); return why; }
    if (pc > limit) { snprintf(why, sizeof why, "power %d W above the %.4g W allowed at %.4f-%.4f MHz", pc, limit, lo / 1e6, hi / 1e6); return why; }
    return NULL;
}

/* ---- power caps (power_cap) ------------------------------------------------ */
/* The station's own limits on top of the band plan, e.g. a transverter on 10 m
 * that takes at most 5 W: "28000000-29700000:5" (Hz-Hz:W, comma separated). Checked
 * before every key-down, CW message, tune and beacon slot, whatever the band plan
 * (also with band_plan none); while transmitting a client's PC command above the
 * cap is refused, and the radio's power is read every second, so turning the
 * knob up mid-transmission unkeys it. */
#define MAX_CAPS 8
static struct { long lo, hi; int w; } caps[MAX_CAPS];
static int ncaps;
static int caps_bad;                    /* the setting did not parse: nothing may transmit */
static char caps_text[200];             /* the setting as given, for the log and the status */
static double caps_paused_until;        /* "cap pause MIN" from the page: no caps until then (not kept over a restart) */
#define CAP_PAUSE_MAX_MIN 120

/* Parses s into the cap table; returns 0 and leaves it empty on any error. */
static int parse_power_caps(const char *s) {
    ncaps = 0;
    if (!s) return 1;
    int n = 0;
    while (*s) {
        while (*s == ' ' || *s == ',') s++;
        if (!*s) break;
        char *e; long lo = strtol(s, &e, 10);
        if (e == s || *e != '-') { ncaps = 0; return 0; }
        s = e + 1; long hi = strtol(s, &e, 10);
        if (e == s || *e != ':') { ncaps = 0; return 0; }
        s = e + 1; long w = strtol(s, &e, 10);
        if (e == s || (*e && *e != ',' && *e != ' ') || lo <= 0 || hi <= lo || w < 0 || w > 200 || n == MAX_CAPS) { ncaps = 0; return 0; }
        caps[n].lo = lo; caps[n].hi = hi; caps[n].w = (int)w; n++;
        s = e;
    }
    ncaps = n;
    return 1;
}

/* Takes a new setting; logs only when it changed. A setting that does not parse
 * refuses every transmission (a cap that silently vanished could destroy the
 * equipment it protects). */
static void set_power_caps(const char *s) {
    if (!s) s = "";
    if (!strcmp(s, caps_text) && (ncaps || caps_bad || !s[0])) return;
    snprintf(caps_text, sizeof caps_text, "%s", s);
    caps_bad = !parse_power_caps(s);
    if (caps_bad) LOG("power_cap \"%s\" is invalid (want Hz-Hz:W[,Hz-Hz:W...]): transmitting refused until it is fixed", s);
    else if (ncaps) {
        char b[200] = ""; size_t o = 0;
        for (int i = 0; i < ncaps && o < sizeof b; i++)
            o += snprintf(b + o, sizeof b - o, "%s%.4f-%.4f MHz max %d W", i ? ", " : "", caps[i].lo / 1e6, caps[i].hi / 1e6, caps[i].w);
        LOG("power caps: %s", b);
    } else if (s[0] == 0) LOG("power caps: none");
}

/* NULL if `pc` watts on [lo, hi] is within every power cap it touches; else why not. */
static const char *cap_problem(long lo, long hi, int pc) {
    static char why[160];
    if (caps_bad) return "the power_cap setting is invalid";   /* a pause does not cover a broken setting */
    if (now() < caps_paused_until) return NULL;
    for (int i = 0; i < ncaps; i++)
        if (lo < caps[i].hi && hi > caps[i].lo && pc > caps[i].w) {
            snprintf(why, sizeof why, "power %d W above the station's %d W cap at %.4f-%.4f MHz (power_cap)",
                     pc, caps[i].w, caps[i].lo / 1e6, caps[i].hi / 1e6);
            return why;
        }
    return NULL;
}
static long tx_lo, tx_hi;               /* what the current transmission occupies (0 = none) */
static double cap_poll_t;

static char pending_key[64];            /* a key command waiting for the pre-key reads */
static int pending_client;              /* ... and it came from the client's CAT (not the page or the beacon) */
/* What the radio said in reply to the pre-key reads (AC; FA; FB; ST; FT; MD0; PC;). */
enum { H_AC = 1, H_FA = 2, H_FB = 4, H_ST = 8, H_FT = 16, H_MD = 32, H_PC = 64, H_KS = 128, H_ALL = 255 };
static struct { char ac[8]; long fa, fb; char st, ft, md; int pc, ks; unsigned have; } kc;
static double pending_deadline;
/* ATU tune (the page's Tune button or a client's AC002;/AC003;), checked like a key:
 * band plan and power as a carrier on the dial frequency, the tuner may be off (the
 * tune switches it on). Running from tune_at until the radio says it is over: the
 * FT-710's RI0; (tune digit, as Yaesu's software polls it), TX; on the others. No
 * SWR guard meanwhile (the SWR is high until the tuner has matched); the stuck-TX
 * watchdog checks receive afterwards. */
static double tune_at, tune_poll_t;     /* tune_at 0 = no tune running */
static int tune_seen;                   /* the radio reported tuning */
static double tune_swr;                 /* last SWR read while it tuned (RM6;), 0 = none */
static int tune_turn;
static char tune_trace[400];            /* every SWR reading of the tune, for the log */
static char tune_last[96];              /* result of the last tune, for the page */
#define TUNE_MAX_S 30.0
static char delayed_unkey[16];
static double delayed_unkey_at;
/* CAT commands that arrive while a TX0; is held back wait behind it, so a
 * read-back (TX;) cannot overtake the unkey and report the radio still keyed. */
static char held[32][64]; static int nheld;
static void flush_delayed_unkey(void);
static char cat_rxbuf[512]; static size_t cat_rxn;
static uint8_t cat_seq;
/* Replies that are binary rather than ';'-terminated text, from the table a client
 * sends after login ("putfile catcmd_table"): total length, prefix length, prefix.
 * The FT-710's E8 reply, for one, is 10674 bytes: "E8", binary, ';'. */
static struct { size_t total, plen; char pfx[16]; } bin_tab[64];
static int nbin;
static uint8_t bin_buf[4 + CAT_BIN_MAX]; /* 4 bytes of packet header room, then the reply */
static size_t bin_n, bin_total;          /* bin_total > 0: a binary reply is being read */
static int bin_peek;                     /* complete without ';': a ';' right after belongs to it */
static double bin_t;                     /* last bytes of it came then */
static uint8_t last_cmd_key[256]; static size_t last_cmd_n; static double last_cmd_t;

static int starts(const char *s, const char *p) { return !strncasecmp(s, p, strlen(p)); }
static int is_key(const char *c) { return starts(c, "TX1") || starts(c, "TX2") || starts(c, "MX1"); }
static int is_unkey(const char *c) { return starts(c, "TX0") || starts(c, "MX0"); }
static int is_cw(const char *c) { return starts(c, "KY"); }     /* KY01; sends keyer memory 1 */
/* AC002; starts a tune on most Yaesus; the FT-710 rejects it and tunes on AC003; (POTACAT
 * rig-models.js). Both transmit, so both are receive-only blocked. */
static int is_tune(const char *c) { return starts(c, "AC002") || starts(c, "AC003"); }
static int is_ft710(void) { return !strcmp(opt.radio, "ft710"); }
static int is_blocked_rx(const char *c) { return is_key(c) || is_cw(c) || is_tune(c); }

/* ---- SWR guard ----------------------------------------------------------- */
/* RM6 raw (0..255) to SWR, Hamlib's FTDX10/FT710 calibration (as in POTACAT rig-models.js). */
static const double SWR_CAL[][2] = { {0, 1.0}, {26, 1.2}, {52, 1.5}, {89, 2.0}, {126, 3.0}, {173, 4.0}, {236, 5.0}, {255, 5.25} };
static double swr_from_raw(int raw) {
    for (size_t i = 1; i < sizeof SWR_CAL / sizeof SWR_CAL[0]; i++)
        if (raw <= SWR_CAL[i][0]) {
            double x0 = SWR_CAL[i - 1][0], y0 = SWR_CAL[i - 1][1], x1 = SWR_CAL[i][0], y1 = SWR_CAL[i][1];
            return y0 + (raw - x0) * (y1 - y0) / (x1 - x0);
        }
    return SWR_CAL[sizeof SWR_CAL / sizeof SWR_CAL[0] - 1][1];
}
static double cw_watch_until;           /* a KY message keys for an unknown time: watch this long */
static void expect_rx_from(double t);
static int bi_forced_off;               /* this server switched BK-IN off to stop a message */
static double bi_restore_at;            /* ...and switches it back on by then at the latest */

/* Stop a running KY message: TX0; does not, BI0; does (see the header). */
static int cw_abort(const char *why) {
    if (!(now() < cw_watch_until)) return 0;
    cw_watch_until = 0;
    bi_forced_off = 1;
    bi_restore_at = now() + 60;      /* no message outlasts the radio's 1 min TX TIME OUT TIMER */
    LOG("CW message stopped (%s): BK-IN off (BI0;) and TX0;; BK-IN goes back on before the next message", why);
    cat_write("BI0;");
    cat_write("TX0;");
    expect_rx_from(now() + 1.5);
    return 1;
}
static double swr_last_poll, swr_lockout_until;
static int swr_high;                    /* consecutive readings above the limit */
static double swr_peak;                 /* highest SWR seen in this transmission */
static double swr_last;                 /* last SWR reading while keyed */

static int swr_watching(double t) { return opt.swr_max > 0 && (keyed_at > 0 || t < cw_watch_until); }

/* ---- stuck-TX watchdog -------------------------------------------------- */
static char km_text[6][64];             /* keyer memory texts the client wrote (KM1..KM5) */
static double stuck_from;               /* from then on the radio must report TX0 (0 = no check) */
static int stuck_hits, stuck_rx_ok, stuck_stage;
static double stuck_stage1_at, stuck_last_poll, key_lockout_until;
/* CW trace: TX state and RF output (RM5) logged on every change while a KY message
 * runs and until 15 s after its expected end, to see what the radio really does. */
static double trace_until, trace_start, trace_last_poll;
static int trace_turn, trace_tx = -1, trace_po = -1, po_last, trace_mx = -1, trace_vx = -1, trace_lvl = 999;

/* Morse length of a text in dot units (PARIS: 50 units per word). */
static int morse_units(const char *t) {
    static const char *const CODE[128] = {
        ['A'] = ".-", ['B'] = "-...", ['C'] = "-.-.", ['D'] = "-..", ['E'] = ".", ['F'] = "..-.", ['G'] = "--.",
        ['H'] = "....", ['I'] = "..", ['J'] = ".---", ['K'] = "-.-", ['L'] = ".-..", ['M'] = "--", ['N'] = "-.",
        ['O'] = "---", ['P'] = ".--.", ['Q'] = "--.-", ['R'] = ".-.", ['S'] = "...", ['T'] = "-", ['U'] = "..-",
        ['V'] = "...-", ['W'] = ".--", ['X'] = "-..-", ['Y'] = "-.--", ['Z'] = "--..",
        ['0'] = "-----", ['1'] = ".----", ['2'] = "..---", ['3'] = "...--", ['4'] = "....-", ['5'] = ".....",
        ['6'] = "-....", ['7'] = "--...", ['8'] = "---..", ['9'] = "----.", ['/'] = "-..-.", ['?'] = "..--..",
        ['.'] = ".-.-.-", [','] = "--..--", ['='] = "-...-", ['-'] = "-....-",
    };
    int u = 0;
    for (const char *c = t; *c; c++) {
        int ch = toupper((unsigned char)*c);
        if (ch == ' ') { u += 4; continue; }            /* word gap 7 = 3 (after the char) + 4 */
        const char *m = ch < 128 ? CODE[ch] : NULL;
        if (!m) { u += 10; continue; }                   /* unknown: count generously */
        for (const char *e = m; *e; e++) u += (*e == '.' ? 1 : 3) + 1;
        u += 2;                                          /* char gap 3 = 1 (after the element) + 2 */
    }
    return u;
}

/* The radio must be in receive from `t` on; the watchdog checks and escalates. */
static void expect_rx_from(double t) {
    stuck_from = t; stuck_hits = 0; stuck_rx_ok = 0; stuck_stage = 0;
}

static void unkey(const char *why) {
    pending_key[0] = 0;
    cw_abort(why);
    if (tune_at > 0) {
        LOG("ATU tune stopped (%s): TX0;", why);
        snprintf(tune_last, sizeof tune_last, "stopped: %s", why);
        tune_at = 0;
        cat_write("TX0;");
        expect_rx_from(now() + 1.0);
    }
    if (keyed_at <= 0) return;
    LOG("PTT off: %s, sending TX0;", why);
    keyed_at = 0;
    cat_write("TX0;");
    expect_rx_from(now() + 1.0);
}

/* A CAT reply to the client: numbered, and twice with the same number, as the unit sends it. */
static void cat_to_client(const char *r) {
    uint8_t body[4 + 256] = { 0 };
    size_t n = strlen(r); if (n > 256) n = 256;
    body[0] = ++cat_seq;
    memcpy(body + 4, r, n);
    send_to(P_CAT, M_DATA | M_ACK, body, 4 + n, -1, 0);
    send_to(P_CAT, M_DATA | M_ACK, body, 4 + n, -1, 0);
    st.cat_out++;
}

/* A refused CAT command from the client gets "?;", the radio's own answer to a
 * command it cannot carry out: so the client learns at once that nothing went
 * out. The reason stays in the log and the status file. */
static void refuse_to_client(void) { if (client_on) cat_to_client("?;"); }

static void note_refusal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(last_refusal, sizeof last_refusal, fmt, ap);
    va_end(ap);
    last_refusal_t = now();
    LOG("%s", last_refusal);
}

/* Hold back a key command until the pre-key reads are answered (see key_decide). */
static void prekey_start(const char *cmd) {
    snprintf(pending_key, sizeof pending_key, "%s", cmd);
    pending_client = 0;                 /* on_cat_cmd sets it for the client's own commands */
    pending_deadline = now() + 0.8;
    memset(&kc, 0, sizeof kc);
    own_query("AC;"); own_query("FA;"); own_query("FB;"); own_query("ST;");
    own_query("FT;"); own_query("MD0;"); own_query("PC;"); own_query("KS;");
}

static void note_power_on(const char *who);
static void on_cat_cmd(const char *cmd) {
    if (!opt.allow_tx && is_blocked_rx(cmd)) { st.blocked++; note_refusal("CAT blocked (receive only): %s", cmd); refuse_to_client(); return; }
    if (starts(cmd, "PS1")) note_power_on("the client");
    if (is_key(cmd) || is_cw(cmd) || is_tune(cmd)) {   /* CW and the tuner transmit too: same checks */
        if (delayed_unkey[0]) flush_delayed_unkey();    /* finish the previous unkey first */
        if (pending_key[0]) return;                     /* one key at a time */
        if (tune_at > 0) { note_refusal("CAT %s refused: the tuner is still tuning", cmd); refuse_to_client(); return; }
        prekey_start(cmd);
        pending_client = 1;
        return;
    }
    if (is_unkey(cmd)) {
        if (pending_key[0]) { LOG("key %s withdrawn by %s", pending_key, cmd); pending_key[0] = 0; }
        cw_abort("client sent TX0;");
        if (keyed_at > 0) {
            LOG("PTT off (%s) after %.1f s, peak SWR %.1f", cmd, now() - keyed_at, swr_peak);
            expect_rx_from(now() + 1.0 + (play_pid && now() - play_last < 0.5 ? opt.prebuffer_ms / 1000.0 + 0.05 : 0));
        }
        keyed_at = 0;
        if (play_pid && now() - play_last < 0.5) {      /* let the jitter buffer play out first */
            snprintf(delayed_unkey, sizeof delayed_unkey, "%s", cmd);
            delayed_unkey_at = now() + opt.prebuffer_ms / 1000.0 + 0.05;
            st.cat_in++;
            return;
        }
    }
    if (starts(cmd, "PC") && isdigit((unsigned char)cmd[2]) && tx_hi > 0 && (keyed_at > 0 || tune_at > 0 || now() < cw_watch_until)) {
        const char *why = cap_problem(tx_lo, tx_hi, atoi(cmd + 2));
        if (why) { st.blocked++; note_refusal("CAT %s refused while transmitting: %s", cmd, why); refuse_to_client(); return; }
    }
    if (starts(cmd, "BI") && strlen(cmd) > 3) bi_forced_off = 0;   /* the client manages BK-IN itself */
    if (starts(cmd, "KM") && strlen(cmd) > 4 && cmd[2] >= '1' && cmd[2] <= '5') {
        snprintf(km_text[cmd[2] - '0'], sizeof km_text[0], "%.*s", (int)strlen(cmd) - 4, cmd + 3);
    }
    if (delayed_unkey[0]) {
        if (nheld < 32) snprintf(held[nheld++], sizeof held[0], "%s", cmd);
        return;
    }
    st.cat_in++;
    if (opt.verbose) LOG("CAT > %s", cmd);
    cat_write(cmd);
}

static void flush_delayed_unkey(void) {
    cat_write(delayed_unkey);
    delayed_unkey[0] = 0;
    for (int i = 0; i < nheld; i++) { st.cat_in++; cat_write(held[i]); }
    nheld = 0;
}

/* A command with a binary parameter (it starts with a prefix from the client's
 * catcmd_table: scope and menu reads, never keying): to the radio as it is, with
 * its length, past on_cat_cmd's checks, which work on strings. */
static void on_cat_bin(const char *cmd, size_t n) {
    st.cat_in++;
    if (opt.verbose) {
        char s[64]; size_t o = 0;
        for (size_t i = 0; i < n && o + 5 < sizeof s; i++)
            o += (size_t)(cmd[i] >= 0x20 && cmd[i] < 0x7F ? snprintf(s + o, sizeof s - o, "%c", cmd[i])
                                                          : snprintf(s + o, sizeof s - o, "\\x%02x", (uint8_t)cmd[i]));
        LOG("CAT > %s (binary, %zu bytes)", s, n);
    }
    cat_write_n(cmd, n);
}

static int bin_prefix(const char *c, size_t k) {
    for (int e = 0; e < nbin; e++)
        if (bin_tab[e].plen == k && !memcmp(c, bin_tab[e].pfx, k)) return 1;
    return 0;
}

static void on_cat_text(const uint8_t *t, size_t n) {
    static char cmd[CAT_BIN_MAX + 16]; size_t k = 0;
    int bin = 0;                         /* this command has a binary parameter */
    for (size_t i = 0; i < n; i++) {
        if (k < sizeof cmd - 2) cmd[k++] = (char)t[i];
        if (!bin && nbin && t[i] != ';') { size_t s = 0; while (s < k && cmd[s] == ' ') s++; bin = bin_prefix(cmd + s, k - s); }
        if (!bin && k == 2 && n - i > 64) {
            /* a long command with binary data but not in the table, such as E9 (the
             * memory channels written back, 10674 bytes): to the radio as it is too;
             * one that keys never, it goes through on_cat_cmd's checks */
            cmd[2] = 0;
            for (size_t j = i + 1; j < n && !bin; j++) if (t[j] < 0x20 || t[j] >= 0x7F) bin = 1;
            if (bin && (is_blocked_rx(cmd) || starts(cmd, "TX") || starts(cmd, "MX") || starts(cmd, "PS"))) bin = 0;
        }
        if (bin && t[i] == ';') {
            /* a ';' in the parameter is data: the command ends at the end of the
             * packet or, for a short one, where the next one starts (two upper-case
             * letters; in 10 kB of data such a pair comes up by chance) */
            if (i + 1 < n && !(k <= 32 && i + 2 < n && isupper(t[i + 1]) && isupper(t[i + 2]))) continue;
            size_t s = 0; while (s < k && cmd[s] == ' ') s++;
            on_cat_bin(cmd + s, k - s);
            k = 0; bin = 0;
            continue;
        }
        if (t[i] == ';') {
            cmd[k] = 0;
            char *c = cmd; while (*c == ' ') c++;
            if (*c && *c != ';') on_cat_cmd(c);
            k = 0;
        }
    }
}

/* ---- WSPR beacon (state and entry points; the rest after the CAT code) ---- */
enum { W_IDLE, W_SAVE, W_SET, W_CHECK, W_TX, W_DRAIN };
static const char *const W_NAME[] = { "idle", "saving radio settings", "setting the radio", "checking", "transmitting", "transmitting" };
static int wspr_state;
static long wspr_freq;                  /* dial frequency of the current slot */
/* A series from the control file ("wspr send N K"): N transmissions, one in every
 * K-th slot. It ends early on anything but a clean transmission. */
static int wspr_left, wspr_every = 1;
static double wspr_not_before;          /* wall clock: no series slot before this */
static char wspr_series_freqs[256];     /* the series' own dial frequencies ("" = --wspr-freqs) */
static int wspr_series_idx;             /* transmissions of the series so far */
static int wspr_series_off;             /* "wspr send ... off": switch the radio off when the series is over */
static double power_on_second_at;       /* (tentative definition; see the control file section) */
/* Schedule (--wspr-schedule HH:MM,...; local time, even minutes): one transmission
 * at each time, the --wspr-freqs in turn. With --wspr-schedule-power the radio is
 * switched on 90 s before when it is off, and off again after the slot, but only
 * if the schedule switched it on and no client connected meanwhile. */
static int sched_min[96], nsched, sched_power, sched_count;
static double sched_T;                  /* wall clock of the upcoming scheduled slot */
static int sched_armed, sched_powered;
static double sched_next(double w);
static void wspr_begin(long f, int pc);
static void wspr_end(const char *why, int ok);
#define WSPR_KEY "WSPR"                 /* pending_key while the beacon's pre-key reads run */

static void key_decide(void) {
    const char *why = NULL;
    char buf[160];
    long f = (kc.st != '0' || kc.ft == '1') ? kc.fb : kc.fa;   /* split or TX on VFO B */
    long lo, hi;
    int beacon = !strcmp(pending_key, WSPR_KEY), tune = is_tune(pending_key);
    occupied(kc.md, f, &lo, &hi);
    if (beacon) { lo = f + 1400; hi = f + 1600; }      /* the beacon's signal is 1420..1580 Hz above the dial */
    if (tune) { lo = f - 500; hi = f + 500; }           /* a carrier on the dial frequency, checked as CW */
    if (beacon && client_on) why = "a client is connected";
    else if (beacon && f != wspr_freq) { snprintf(buf, sizeof buf, "the radio would transmit on %.4f MHz, not %.4f MHz (split?)", f / 1e6, wspr_freq / 1e6); why = buf; }
    else if (beacon && kc.md != 'C') { snprintf(buf, sizeof buf, "mode %c is not DATA-U", kc.md); why = buf; }
    else if (now() < swr_lockout_until) why = "SWR guard tripped less than 10 s ago";
    else if (now() < key_lockout_until) why = "the stuck-TX watchdog switched the radio off less than 60 s ago";
    else if (tune && strcmp(kc.ac, "AC000;") && strcmp(kc.ac, "AC001;")) { snprintf(buf, sizeof buf, "the tuner is busy (radio says %s)", kc.ac); why = buf; }
    else if (!tune && strcmp(kc.ac, "AC001;")) { snprintf(buf, sizeof buf, "tuner not on (radio says %s, AC001; required)", kc.ac); why = buf; }
    else why = plan_problem(lo, hi, kc.pc, tune ? '3' : kc.md);
    if (!why) why = cap_problem(lo, hi, kc.pc);
    if (!why) { tx_lo = lo; tx_hi = hi; cap_poll_t = 0; }   /* first power read at once */
    if (why) {
        st.blocked++;
        note_refusal("%s %s refused: %s", beacon ? "WSPR beacon:" : tune ? "ATU tune" : "CAT", beacon ? "transmission" : pending_key, why);
        if (beacon) wspr_end("refused", 0);
        if (tune) snprintf(tune_last, sizeof tune_last, "refused: %s", why);
        if (pending_client) refuse_to_client();
    } else if (tune) {
        swr_high = 0; swr_peak = 0; stuck_from = 0; delayed_unkey[0] = 0;
        tune_at = now(); tune_poll_t = tune_at; tune_seen = 0; tune_swr = 0; tune_turn = 0; tune_trace[0] = 0;
        snprintf(tune_last, sizeof tune_last, "tuning on %.4f MHz", f / 1e6);
        LOG("ATU tune (%s): %.4f MHz, %d W", pending_key, f / 1e6, kc.pc);
        st.cat_in++;
        cat_write(pending_key);
    } else if (beacon) {
        swr_high = 0; swr_peak = 0; stuck_from = 0; delayed_unkey[0] = 0;
        pending_key[0] = 0;
        wspr_begin(f, kc.pc);
    } else {
        /* PTT is held until TX0;, so it is watched; a KY message ends by itself */
        swr_high = 0; swr_peak = 0;
        stuck_from = 0;
        if (!is_cw(pending_key)) keyed_at = now();
        else {
            cw_watch_until = now() + 60;                /* the radio's TX TIME OUT TIMER is 1 min */
            /* KY0x: keyer memory (text from an earlier KM), KYx <text>: text inline */
            const char *text = NULL;
            int slot = 0;
            if (strlen(pending_key) >= 5 && pending_key[2] == '0' && isdigit((unsigned char)pending_key[3])) slot = pending_key[3] - '0';
            else if (strlen(pending_key) > 3 && isdigit((unsigned char)pending_key[2]) && pending_key[2] != '0') slot = pending_key[2] - '0';
            if (strlen(pending_key) > 4 && strchr(pending_key, ' ')) text = strchr(pending_key, ' ') + 1;
            else if (slot >= 1 && slot <= 5 && km_text[slot][0]) text = km_text[slot];
            int wpm = kc.ks > 0 ? kc.ks : 20;
            double est = text ? morse_units(text) * 1.2 / wpm : 47;   /* unknown text: assume long */
            expect_rx_from(now() + est * 1.25 + 3.0);
            trace_start = now(); trace_until = now() + est * 1.25 + 18.0; trace_tx = trace_po = trace_mx = trace_vx = -1; trace_lvl = 999;
            LOG("CW message %s: ~%.1f s at %d WPM, must be in receive %.1f s from now",
                text ? "text known" : "text unknown", est, wpm, est * 1.25 + 3.0);
        }
        delayed_unkey[0] = 0;                       /* an older TX0; must not cut this one */
        LOG("%s on (%s): %.4f MHz mode %c, %d W, tuner on%s", is_cw(pending_key) ? "CW" : "PTT", pending_key,
            f / 1e6, kc.md, kc.pc, f == kc.fb && f != kc.fa ? ", split (VFO B)" : "");
        if (is_cw(pending_key) && bi_forced_off) {
            LOG("BK-IN back on (BI1;) before the next CW message");
            cat_write("BI1;");
            bi_forced_off = 0;
        }
        st.cat_in++;
        cat_write(pending_key);
    }
    pending_key[0] = 0;
}

static void wspr_on_reply(const char *r);
static void rs_on_reply(const char *r);

/* The tune is over (ok: the radio said so); the watchdog makes sure it is in receive. */
static void tune_end(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(tune_last, sizeof tune_last, fmt, ap);
    va_end(ap);
    LOG("ATU tune: %s", tune_last);
    if (tune_trace[0]) LOG("ATU tune: SWR readings (s:SWR, 0 = no RF):%s", tune_trace);
    tune_at = 0;
    expect_rx_from(now() + 0.5);
}

/* FT-710 RI0; reply: RI, P1 (0), high SWR, REC/PLAY, TX/RX, -, tune, scan, busy. */
static void tune_on_reply(const char *r) {
    if (tune_at <= 0) return;
    size_t n = strlen(r);
    int running, high = 0;
    if (!strncmp(r, "RM6", 3) && n >= 7) {          /* 0 in receive: only readings with RF count */
        int raw = (r[3] - '0') * 100 + (r[4] - '0') * 10 + (r[5] - '0');
        if (raw > 0) tune_swr = swr_from_raw(raw);
        size_t k = strlen(tune_trace);
        if (k + 16 < sizeof tune_trace)
            snprintf(tune_trace + k, sizeof tune_trace - k, " %.1f:%.1f", now() - tune_at, raw > 0 ? swr_from_raw(raw) : 0.0);
        return;
    }
    if (is_ft710() && !strncmp(r, "RI", 2) && n == 11) { running = r[7] != '0'; high = r[3] != '0'; }
    else if (!is_ft710() && !strncmp(r, "TX", 2) && n == 4) running = r[2] != '0';
    else return;
    if (running) { tune_seen = 1; return; }
    if (tune_seen) {
        char sw[24] = "";
        if (tune_swr > 0) snprintf(sw, sizeof sw, ", SWR %.1f", tune_swr);
        tune_end("done after %.1f s%s%s", now() - tune_at, sw, high ? ", high SWR: the tuner found no match" : "");
    }
}

static void tune_tick(double t) {
    if (tune_at <= 0 || cat_fd < 0) return;
    if (t - tune_at > TUNE_MAX_S) {
        note_refusal("ATU tune still running after %.0f s: TX0;", TUNE_MAX_S);
        snprintf(tune_last, sizeof tune_last, "stopped: still tuning after %.0f s", TUNE_MAX_S);
        tune_at = 0;
        cat_write("TX0;");
        expect_rx_from(t + 1.0);
        return;
    }
    if (!tune_seen && t - tune_at > 3.0) {
        tune_end("the radio never reported tuning (refused, or a stored match was quick)");
        return;
    }
    /* in turn: the tune state, the SWR (the last reading before the end is the result) */
    if (t - tune_poll_t >= 0.25) { tune_poll_t = t; own_query(tune_turn++ & 1 ? "RM6;" : is_ft710() ? "RI0;" : "TX;"); }
}
static int baud_conf, baud_told;          /* the configured rate; a different one found was logged */

static void on_radio_reply(const char *r) {
    if (opt.verbose) LOG("CAT < %s", r);
    if ((isupper((unsigned char)r[0]) && isupper((unsigned char)r[1])) || !strcmp(r, "?;")) {
        cat_unanswered_since = 0;        /* a real reply: the baud rate is right */
        if (opt.baud != baud_conf && !baud_told) {
            LOG("CAT: the radio answers at %d baud, not at the configured %d: set baud to %d (or CAT-1 RATE on the radio)", opt.baud, baud_conf, opt.baud);
            baud_told = 1;
        }
    }
    rs_on_reply(r);
    wspr_on_reply(r);
    tune_on_reply(r);
    if (!strncmp(r, "RM6", 3) && strlen(r) >= 7 && swr_watching(now())) {
        int raw = (r[3] - '0') * 100 + (r[4] - '0') * 10 + (r[5] - '0');
        double swr = swr_from_raw(raw);
        swr_last = swr;
        if (swr > swr_peak) swr_peak = swr;
        if (swr > opt.swr_max) {
            if (++swr_high >= 2) {
                note_refusal("SWR GUARD: SWR %.1f above %.1f (raw %d) twice in a row: sending TX0; and refusing to key for 10 s", swr, opt.swr_max, raw);
                cw_abort("SWR guard");
                keyed_at = 0; swr_high = 0;
                pending_key[0] = 0;
                swr_lockout_until = now() + 10;
                st.swr_trips++;
                cat_write("TX0;");
            }
        } else swr_high = 0;
    }
    if (!strncmp(r, "PC", 2) && strlen(r) >= 5 && isdigit((unsigned char)r[2]) && tx_hi > 0 && (keyed_at > 0 || tune_at > 0 || now() < cw_watch_until)) {
        const char *why = cap_problem(tx_lo, tx_hi, atoi(r + 2));
        if (why) {
            note_refusal("POWER CAP: %s while transmitting: sending TX0;", why);
            st.blocked++;
            unkey("power cap");
        }
    }
    if (!strncmp(r, "RM5", 3) && strlen(r) >= 7) {
        po_last = (r[3] - '0') * 100 + (r[4] - '0') * 10 + (r[5] - '0');
        if (now() < trace_until && po_last != trace_po) {
            LOG("CW trace +%.1f s: output power raw %d", now() - trace_start, po_last);
            trace_po = po_last;
        }
    }
    if (!strncmp(r, "MX", 2) && strlen(r) == 4 && now() < trace_until && r[2] - '0' != trace_mx) {
        LOG("CW trace +%.1f s: %s (MOX)", now() - trace_start, r);
        trace_mx = r[2] - '0';
    }
    if (!strncmp(r, "VX", 2) && strlen(r) == 4 && now() < trace_until && r[2] - '0' != trace_vx) {
        LOG("CW trace +%.1f s: %s (VOX)", now() - trace_start, r);
        trace_vx = r[2] - '0';
    }
    if (!strncmp(r, "TX", 2) && strlen(r) == 4 && now() < trace_until && r[2] - '0' != trace_tx) {
        LOG("CW trace +%.1f s: %s", now() - trace_start, r);
        trace_tx = r[2] - '0';
    }
    if (stuck_from > 0 && now() >= stuck_from && !strncmp(r, "TX", 2) && strlen(r) == 4) {
        if (r[2] == '0') {
            stuck_hits = 0;
            if (++stuck_rx_ok >= 2) {
                if (stuck_stage) LOG("stuck-TX watchdog: the radio is in receive again");
                stuck_from = 0;
                cw_watch_until = 0;      /* the message is over: status and SWR guard stop treating it as CW */
            }
        } else if (++stuck_hits >= 2) {
            stuck_rx_ok = 0;
            double t = now();
            if (stuck_stage == 0) {
                note_refusal("STUCK TX: the radio still reports %s after it should have stopped: BK-IN off (BI0;) and TX0;", r);
                st.stuck++;
                cw_watch_until = 0; bi_forced_off = 1; bi_restore_at = t + 60;
                cat_write("BI0;"); cat_write("TX0;");
                stuck_stage = 1; stuck_stage1_at = t; stuck_hits = 0;
            } else if (stuck_stage == 1 && t - stuck_stage1_at >= 3.0) {
                if (po_last > 10) {      /* RF is going out: switch the radio off */
                    note_refusal("STUCK TX: still transmitting (output raw %d) 3 s after BI0;/TX0;: switching the radio OFF (PS0;), no keying for 60 s", po_last);
                    cat_write("PS0;");
                    keyed_at = 0;
                    key_lockout_until = t + 60;
                    stuck_stage = 2; stuck_from = 0;
                } else {                 /* TX state without output: no emission, keep unkeying */
                    note_refusal("STUCK TX: radio still reports %s but no output power (raw %d): BI0;/TX0; again", r, po_last);
                    cat_write("BI0;"); cat_write("TX0;");
                    stuck_stage1_at = t; stuck_hits = 0;
                    trace_until = t + 15;
                }
            }
        }
    }
    if (pending_key[0]) {
        size_t n = strlen(r);
        if (!strncmp(r, "AC", 2) && n == 6) { snprintf(kc.ac, sizeof kc.ac, "%s", r); kc.have |= H_AC; }
        else if (!strncmp(r, "FA", 2) && n >= 11) { kc.fa = atol(r + 2); kc.have |= H_FA; }
        else if (!strncmp(r, "FB", 2) && n >= 11) { kc.fb = atol(r + 2); kc.have |= H_FB; }
        else if (!strncmp(r, "ST", 2) && n == 4) { kc.st = r[2]; kc.have |= H_ST; }
        else if (!strncmp(r, "FT", 2) && n == 4) { kc.ft = r[2]; kc.have |= H_FT; }
        else if (!strncmp(r, "MD0", 3) && n == 5) { kc.md = r[3]; kc.have |= H_MD; }
        else if (!strncmp(r, "PC", 2) && n >= 5 && isdigit((unsigned char)r[2])) { kc.pc = atoi(r + 2); kc.have |= H_PC; }
        else if (!strncmp(r, "KS", 2) && n >= 5 && isdigit((unsigned char)r[2])) { kc.ks = atoi(r + 2); kc.have |= H_KS; }
        if (kc.have == H_ALL) key_decide();
    }
    if (!strncmp(r, "PS", 2) && strlen(r) == 4) { ps_state = r[2]; ps_answer_t = now(); }
    if (own_reply(r)) return;                       /* answer to the server's own query */
    cat_to_client(r);
}

/* A binary reply is complete: to the client unchanged and in one packet (10.7 kB
 * for E8). SCU-LAN10 Remote reports "FAILED" when E8 comes in 4096-byte pieces.
 * The server's own reply handling never sees it. */
/* A reply too long for one Ethernet frame travels as IP fragments, and losing
 * any one of them loses all of it (over a VPN, too). It goes out a second time,
 * with the same sequence number, about 0.1 s later, as the unit sends every
 * reply twice: clients drop the copy when the first one arrived. */
#define BIN_RESEND_OVER 1400
static uint8_t bin_again[4 + CAT_BIN_MAX];
static size_t bin_again_n;
static double bin_again_at;

static void bin_resend_tick(double t) {
    if (!bin_again_n || t < bin_again_at) return;
    send_to(P_CAT, M_DATA | M_ACK, bin_again, bin_again_n, -1, 0);
    bin_again_n = 0;
}

static void bin_done(void) {
    if (opt.verbose || fp_left > 0) LOG("cat: binary reply %.2s, %zu bytes, to the client", (const char *)bin_buf + 4, bin_n);
    bin_buf[0] = ++cat_seq; bin_buf[1] = bin_buf[2] = bin_buf[3] = 0;
    send_to(P_CAT, M_DATA | M_ACK, bin_buf, 4 + bin_n, -1, 0);
    st.cat_out++;
    if (bin_n > BIN_RESEND_OVER) {
        memcpy(bin_again, bin_buf, 4 + bin_n); bin_again_n = 4 + bin_n;
        bin_again_at = now() + 0.1;
    } else send_to(P_CAT, M_DATA | M_ACK, bin_buf, 4 + bin_n, -1, 0);   /* short: twice at once, as the unit */
    bin_n = bin_total = 0; bin_peek = 0;
}

static void on_cat_readable(void) {
    uint8_t b[256];
    ssize_t r = read(cat_fd, b, sizeof b);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { serial_lost(r == 0 ? "end of file" : strerror(errno)); return; }
    if (r < 0) return;
    double t = now();
    if ((bin_total || bin_peek) && t - bin_t > 3.0) {   /* the rest never came */
        if (bin_peek) bin_done();
        else { LOG("cat: binary reply %.2s cut off after %zu of %zu bytes, dropped", (const char *)bin_buf + 4, bin_n, bin_total);
               bin_n = bin_total = 0; }
    }
    bin_t = t;
    for (ssize_t i = 0; i < r; i++) {
        if (bin_peek) {
            if (b[i] == ';') { bin_buf[4 + bin_n++] = ';'; bin_done(); continue; }
            bin_done();                                 /* and this byte starts the next reply */
        }
        if (bin_total) {
            bin_buf[4 + bin_n++] = b[i];
            if (bin_n == bin_total) { if (b[i] == ';') bin_done(); else { bin_total = 0; bin_peek = 1; } }
            continue;
        }
        if (b[i] < 0x20 || b[i] >= 0x7F) continue;      /* the CP2105 sometimes hands over NUL padding */
        if (cat_rxn < sizeof cat_rxbuf - 1) cat_rxbuf[cat_rxn++] = (char)b[i];
        if (b[i] == ';') { cat_rxbuf[cat_rxn] = 0; on_radio_reply(cat_rxbuf); cat_rxn = 0; continue; }
        for (int e = 0; e < nbin; e++)                  /* the start of a binary reply */
            if (bin_tab[e].plen == cat_rxn && !memcmp(cat_rxbuf, bin_tab[e].pfx, cat_rxn)) {
                memcpy(bin_buf + 4, cat_rxbuf, cat_rxn);
                bin_n = cat_rxn; bin_total = bin_tab[e].total; cat_rxn = 0;
                break;
            }
    }
}

/* ---- WSPR beacon ------------------------------------------------------------ */
/* Timeline around an even minute T (wall clock):
 *   T-6 s  decide: enabled, TX allowed, no client, radio and codec there, clock
 *          synced, nothing keyed, share (or "wspr next"); save FA, MD0, PC
 *   T-4 s  set FA (beacon frequency), MD0C (DATA-U), PC (--wspr-power)
 *   T+0.6  the client pre-key reads and checks (key_decide), plus frequency and mode
 *   then   TX1;, 110.6 s of audio kept 0.3 s ahead of real time, TX0; once the
 *          audio has played out, the saved settings back.
 * Nothing in here keys except wspr_begin, which only key_decide calls. */
static struct { long fa; char md; int pc; unsigned have; int applied; } wsave;
static double wspr_slot;                /* wall-clock second of the slot being handled */
static double wspr_decided;             /* last slot decided on (each slot once) */
static double wspr_t0, wspr_drain_until, wspr_last_txq;
static int wspr_rx_seen, wspr_band, wspr_count, wspr_dbm_sent;
static char wspr_last[160];             /* last transmission or why the last slot did not go out */
static uint8_t wspr_sym[WSPR_SYMBOLS];
static struct wspr_gen wgen;
static int16_t wbuf[2 * 800]; static size_t wb_off, wb_len;

static double wall(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int wspr_enabled(void) { return opt.wspr_call[0] && opt.wspr_locator[0] && opt.wspr_freqs[0]; }

/* The n-th frequency of the comma-separated list (wraps), 0 if none. */
static long wspr_pick_from(const char *list, int n) {
    long f[32]; int k = 0;
    for (const char *p = list; *p && k < 32; ) {
        char *e; long v = strtol(p, &e, 10);
        if (e == p) { p++; continue; }
        f[k++] = v; p = e;
    }
    return k ? f[n % k] : 0;
}
static long wspr_pick(int n) { return wspr_pick_from(opt.wspr_freqs, n); }

/* Why the clock cannot be trusted for WSPR timing, or NULL. */
static const char *wspr_clock_problem(void) {
    if (!opt.wspr_time_file[0]) return NULL;
    struct stat sb;
    if (stat(opt.wspr_time_file, &sb)) return "the router clock is not NTP-synced yet";
    if (time(NULL) - sb.st_mtime > 1800) return "no NTP sync for over 30 min";
    return NULL;
}

static void wspr_note(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(wspr_last, sizeof wspr_last, fmt, ap);
    va_end(ap);
}

static void wspr_restore(void) {
    if (!wsave.applied) return;
    char b[32];
    if (wsave.have & 1) { snprintf(b, sizeof b, "FA%09ld;", wsave.fa); cat_write(b); }
    if (wsave.have & 2) { snprintf(b, sizeof b, "MD0%c;", wsave.md); cat_write(b); }
    if (wsave.have & 4) { snprintf(b, sizeof b, "PC%03d;", wsave.pc); cat_write(b); }
    LOG("WSPR beacon: radio back to %.4f MHz, mode %c, %d W", wsave.fa / 1e6, wsave.md, wsave.pc);
    wsave.applied = 0;
}

/* Back to idle: unkey if this beacon keyed, stop the audio, put the radio back. */
static void wspr_end(const char *why, int ok) {
    if (wspr_state == W_IDLE) return;
    int was_tx = wspr_state == W_TX || wspr_state == W_DRAIN;
    if (!strcmp(pending_key, WSPR_KEY)) pending_key[0] = 0;
    if (was_tx) {
        if (keyed_at > 0) { cat_write("TX0;"); keyed_at = 0; expect_rx_from(now() + 1.0); }
        stop_play();
        wb_off = wb_len = 0;
        if (ok) {
            wspr_count++;
            LOG("WSPR beacon: transmission over (%.0f s, peak SWR %.1f), TX0;", now() - wspr_t0, swr_peak);
        } else {
            LOG("WSPR beacon: transmission stopped after %.0f s: %s", now() - wspr_t0, why);
            wspr_note("stopped after %.0f s: %s", now() - wspr_t0, why);
        }
    } else if (!ok) wspr_note("slot skipped: %s", why);
    if (!ok && wspr_left) { LOG("WSPR beacon: series stopped, %d transmission(s) not sent", wspr_left); wspr_left = 0; }
    wspr_state = W_IDLE;
    wspr_restore();
}

/* Called by key_decide once every check passed: key and start the audio. */
static void wspr_begin(long f, int pc) {
    int dbm = wspr_dbm(pc);
    const char *why = wspr_encode(opt.wspr_call, opt.wspr_locator, dbm, wspr_sym);
    if (why) { note_refusal("WSPR beacon: %s", why); wspr_end(why, 0); return; }
    double hz = 1500 + (rand() % 161 - 80);         /* somewhere in the 200 Hz WSPR window */
    wspr_gen_init(&wgen, wspr_sym, RATE, hz, opt.wspr_level);
    wb_off = wb_len = 0;
    stop_play();
    set_mixer();
    play_pid = spawn(opt.play_cmd, &play_fd, 0);
    keyed_at = wspr_t0 = now(); play_last = wspr_t0;
    wspr_last_txq = wspr_t0; wspr_rx_seen = 0; wspr_dbm_sent = dbm;
    cat_write("TX1;");
    wspr_state = W_TX;
    LOG("WSPR beacon on: %s %.4s %d dBm, %.6f MHz (dial %.4f MHz + %.0f Hz), %d W, tuner on",
        opt.wspr_call, opt.wspr_locator, dbm, (f + hz) / 1e6, f / 1e6, hz, pc);
    wspr_note("%.6f MHz, %d dBm, started %+.1f s into the slot", (f + hz) / 1e6, dbm, wall() - wspr_slot);
}

/* Replies the beacon asked for: the saved settings and the TX check. */
static void wspr_on_reply(const char *r) {
    size_t n = strlen(r);
    if (wspr_state == W_SAVE) {
        if (!strncmp(r, "FA", 2) && n >= 11) { wsave.fa = atol(r + 2); wsave.have |= 1; }
        else if (!strncmp(r, "MD0", 3) && n == 5) { wsave.md = r[3]; wsave.have |= 2; }
        else if (!strncmp(r, "PC", 2) && n >= 5 && isdigit((unsigned char)r[2])) { wsave.pc = atoi(r + 2); wsave.have |= 4; }
    }
    /* the radio ending the transmission on its own: TX TIME OUT TIMER shorter than 2 min */
    if (wspr_state == W_TX && !strncmp(r, "TX", 2) && n == 4 && now() - wspr_t0 > 3) {
        if (r[2] != '0') wspr_rx_seen = 0;
        else if (++wspr_rx_seen >= 2) {
            note_refusal("WSPR beacon: the radio went back to receive after %.0f s (TX TIME OUT TIMER shorter than 2 min?)", now() - wspr_t0);
            wspr_end("the radio stopped transmitting (TX TIME OUT TIMER?)", 0);
        }
    }
}

/* Audio kept 0.3 s ahead of real time; the pipe and aplay's buffer hold the rest. */
static void wspr_feed(double t) {
    uint64_t want = (uint64_t)((t - wspr_t0 + 0.3) * RATE);
    play_last = t;
    while (play_fd >= 0) {
        if (wb_off < wb_len) {
            ssize_t w = write(play_fd, (uint8_t *)wbuf + wb_off, wb_len - wb_off);
            if (w <= 0) break;
            wb_off += (size_t)w;
            continue;
        }
        if (wgen.n >= want || wgen.n >= wgen.total) break;
        int16_t mono[800];
        size_t k = want - wgen.n < 800 ? (size_t)(want - wgen.n) : 800;
        size_t got = wspr_gen_mono(&wgen, mono, k);
        if (!got) break;
        for (size_t i = 0; i < got; i++) wbuf[2 * i] = wbuf[2 * i + 1] = mono[i];
        wb_off = 0; wb_len = got * 4;
    }
    if (wgen.n >= wgen.total && wb_off >= wb_len) {
        wspr_state = W_DRAIN;                        /* what is queued still has to play */
        wspr_drain_until = t + 0.3 + opt.prebuffer_ms / 1000.0 + 0.2;
    }
}

static void wspr_tick(double t) {
    if (!wspr_enabled()) return;
    /* a series sent with "off" is over (done or ended early): switch the radio off */
    if (wspr_series_off && wspr_left == 0 && wspr_state == W_IDLE) {
        wspr_series_off = 0;
        if (client_on) LOG("WSPR series over: radio stays on, a client is connected");
        else if (keyed_at > 0) LOG("WSPR series over: radio stays on, it is keyed");
        else { LOG("WSPR series over: switching the radio off (PS0;)"); power_on_second_at = 0; cat_write("PS0;"); }
    }
    double w = wall();
    double slot = (floor(w / 120) + 1) * 120;           /* next even minute */
    if (wspr_state != W_IDLE && client_on) { wspr_end("a client logged in", 0); return; }
    switch (wspr_state) {
    case W_IDLE: {
        if (slot - w > 6 || slot - w < 4 || wspr_decided == slot) break;
        wspr_decided = slot;
        if (opt.wspr_share == 0 && !(wspr_left > 0 && slot >= wspr_not_before - 1)) break;   /* manual only */
        const char *why = NULL;
        if (!opt.allow_tx) why = "transmitting not allowed";
        else if (client_on) why = "a client is connected";
        else if (cat_fd < 0) why = "radio serial port not open";
        else if (!codec_present()) why = "radio audio codec missing (radio off?)";
        else if (keyed_at > 0 || t < cw_watch_until || stuck_from > 0) why = "the radio is (or may be) transmitting";
        int series = wspr_left > 0 && slot >= wspr_not_before - 1;
        if (!why && !(why = wspr_clock_problem())) {
            if (!series && rand() % 100 >= opt.wspr_share) break;   /* not this slot */
        }
        if (why) {                                      /* logged when the reason changes */
            char was[sizeof wspr_last]; memcpy(was, wspr_last, sizeof was);
            wspr_note("slot skipped: %s", why);
            if (series || strcmp(was, wspr_last)) LOG("WSPR beacon: %s", wspr_last);
            if (series) { LOG("WSPR beacon: series stopped, %d transmission(s) not sent", wspr_left); wspr_left = 0; }
            break;
        }
        if (series) { wspr_left--; wspr_not_before = slot + 120.0 * wspr_every; }
        /* a series starts on its first frequency and goes round its own list */
        wspr_freq = series && wspr_series_freqs[0] ? wspr_pick_from(wspr_series_freqs, wspr_series_idx++)
                  : series ? wspr_pick(wspr_series_idx++) : wspr_pick(wspr_band++);
        wspr_slot = slot;
        memset(&wsave, 0, sizeof wsave);
        own_query("FA;"); own_query("MD0;"); own_query("PC;");
        wspr_state = W_SAVE;
        {
            char hm[8]; time_t ts = (time_t)slot; struct tm tm; localtime_r(&ts, &tm);
            strftime(hm, sizeof hm, "%H:%M", &tm);
            LOG("WSPR beacon: slot at %s on %.4f MHz: saving the radio's frequency, mode and power", hm, wspr_freq / 1e6);
        }
        break;
    }
    case W_SAVE:
        if (wspr_slot - w > 4) break;
        if (wsave.have != 7) { note_refusal("WSPR beacon: the radio did not answer FA;/MD0;/PC; (have %#x)", wsave.have); wspr_end("radio did not answer", 0); break; }
        {
            char b[32];
            wsave.applied = 1;
            snprintf(b, sizeof b, "FA%09ld;", wspr_freq); cat_write(b);
            cat_write("MD0C;");
            snprintf(b, sizeof b, "PC%03d;", opt.wspr_power); cat_write(b);
        }
        wspr_state = W_SET;
        break;
    case W_SET:
        if (w < wspr_slot + 0.6) break;
        if (pending_key[0]) { wspr_end("another key command is pending", 0); break; }
        snprintf(pending_key, sizeof pending_key, "%s", WSPR_KEY);
        pending_client = 0;
        pending_deadline = now() + 0.8;
        memset(&kc, 0, sizeof kc);
        own_query("AC;"); own_query("FA;"); own_query("FB;"); own_query("ST;");
        own_query("FT;"); own_query("MD0;"); own_query("PC;"); own_query("KS;");
        wspr_state = W_CHECK;
        break;
    case W_CHECK:                                       /* key_decide moves on; a timeout lands here */
        if (strcmp(pending_key, WSPR_KEY)) wspr_end("the radio did not answer the pre-key reads", 0);
        break;
    case W_TX:
        if (keyed_at <= 0) { wspr_end("unkeyed (control, guard or watchdog)", 0); break; }
        wspr_feed(t);
        if (wspr_state == W_TX && t - wspr_last_txq >= 2.0) { wspr_last_txq = t; own_query("TX;"); }
        break;
    case W_DRAIN:
        if (keyed_at <= 0) { wspr_end("unkeyed (control, guard or watchdog)", 0); break; }
        if (t >= wspr_drain_until) wspr_end("done", 1);
        break;
    }
}

/* ---- band scope (FT4222 over usbdevfs, own thread) ----------------------- */
static volatile int scope_on;
static pthread_t scope_tid; static int scope_running;

struct ft4222 { int fd, ctl_index, packet; unsigned ep_in, ep_out; };

static int ft_find(char *path, size_t pn, char *sysdir, size_t sn) {
    DIR *d = opendir("/sys/bus/usb/devices"); if (!d) return -1;
    struct dirent *e; int found = -1;
    while ((e = readdir(d))) {
        char dir[PATH_MAX]; snprintf(dir, sizeof dir, "/sys/bus/usb/devices/%s", e->d_name);
        if (read_num(dir, "idVendor", 16) != 0x0403 || read_num(dir, "idProduct", 16) != 0x601C) continue;
        long bus = read_num(dir, "busnum", 10), dev = read_num(dir, "devnum", 10);
        snprintf(path, pn, "/dev/bus/usb/%03ld/%03ld", bus, dev);
        snprintf(sysdir, sn, "%s", dir);
        found = 0; break;
    }
    closedir(d);
    return found;
}

static int ft_ctrl(struct ft4222 *f, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, void *data, uint16_t len) {
    struct usbdevfs_ctrltransfer c = { .bRequestType = type, .bRequest = req, .wValue = val, .wIndex = idx,
                                        .wLength = len, .timeout = 2000, .data = data };
    return ioctl(f->fd, USBDEVFS_CONTROL, &c);
}
static int ft_cfg(struct ft4222 *f, uint8_t cmd, uint8_t data) { return ft_ctrl(f, 0x40, 0x21, (uint16_t)(data << 8 | cmd), (uint16_t)f->ctl_index, NULL, 0); }
static int ft_bulk(struct ft4222 *f, unsigned ep, void *data, unsigned len) {
    struct usbdevfs_bulktransfer b = { .ep = ep, .len = len, .timeout = 2000, .data = data };
    return ioctl(f->fd, USBDEVFS_BULK, &b);
}

static int ft_open(struct ft4222 *f) {
    char path[64], sys[PATH_MAX];
    if (ft_find(path, sizeof path, sys, sizeof sys)) { errno = ENODEV; return -1; }
    f->fd = open(path, O_RDWR); if (f->fd < 0) return -1;
    unsigned iface = 0;
    if (ioctl(f->fd, USBDEVFS_CLAIMINTERFACE, &iface)) { close(f->fd); return -1; }
    f->ctl_index = read_num(sys, "bNumInterfaces", 10) > 1 ? 1 : 0;   /* as LibFT4222 does */
    char ep[PATH_MAX + 32]; snprintf(ep, sizeof ep, "%s/%s:1.0/ep_81", sys, strrchr(sys, '/') + 1);
    long mps = read_num(ep, "wMaxPacketSize", 16);
    f->packet = mps > 0 ? (int)mps : 64;
    f->ep_in = 0x81; f->ep_out = 0x02;
    /* reset, flush, then SPI master: 24 MHz / 64, single line, idle high, leading edge, CS0 low */
    if (ft_ctrl(f, 0x40, 0x00, 0x0000, 0, NULL, 0) < 0) goto fail;
    for (int i = 0; i < 6; i++) ft_ctrl(f, 0x40, 0x00, 0x0001, (uint16_t)f->ctl_index, NULL, 0);
    ft_ctrl(f, 0x40, 0x00, 0x0002, (uint16_t)f->ctl_index, NULL, 0);
    if (ft_cfg(f, 0x04, 1) < 0 || ft_cfg(f, 0x49, 0) < 0 || ft_cfg(f, 0x42, 1) < 0 || ft_cfg(f, 0x4A, 1) < 0 ||
        ft_cfg(f, 0x44, (uint8_t)opt.scope_div) < 0 || ft_cfg(f, 0x45, 1) < 0 || ft_cfg(f, 0x46, 0) < 0 || ft_cfg(f, 0x43, 0) < 0 ||
        ft_cfg(f, 0x48, 1) < 0 || ft_cfg(f, 0x05, 3) < 0) goto fail;
    return 0;
fail:
    { int e = errno; ioctl(f->fd, USBDEVFS_RELEASEINTERFACE, &iface); close(f->fd); errno = e; }
    return -1;
}

static void ft_close(struct ft4222 *f) {
    unsigned iface = 0;
    ioctl(f->fd, USBDEVFS_RELEASEINTERFACE, &iface);
    close(f->fd);
}

/* Clock n bytes in, 128 at a time, strictly alternating write and read-back:
 * the bridge buffers little and a large OUT write stalls once it is full. */
static int ft_read(struct ft4222 *f, uint8_t *out, size_t n) {
    static uint8_t ff[128], in[256];
    memset(ff, 0xFF, sizeof ff);
    size_t got = 0, sent = 0; long pending = 0; int empty = 0;
    while (got < n) {
        if (sent < n && pending <= 0) {
            size_t k = n - sent < sizeof ff ? n - sent : sizeof ff;
            if (ft_bulk(f, f->ep_out, ff, (unsigned)k) < 0) return -1;
            sent += k; pending += (long)k;
        }
        int r = ft_bulk(f, f->ep_in, in, (unsigned)(4 * f->packet) <= sizeof in ? (unsigned)(4 * f->packet) : sizeof in);
        if (r < 0) return -1;
        int any = 0;
        for (int i = 0; i < r; i += f->packet) {
            int pl = r - i < f->packet ? r - i : f->packet;
            if (pl <= 2) continue;                       /* two status bytes lead every packet */
            size_t take = (size_t)(pl - 2);
            if (take > n - got) take = n - got;
            memcpy(out + got, in + i + 2, take);
            got += take; pending -= pl - 2; any = 1;
        }
        if (!any && ++empty > 500) { errno = ETIMEDOUT; return -1; }
        if (any) empty = 0;
    }
    return 0;
}

/* Read until 16 bytes of the repeated sync pattern went by; the frame starts
 * where the pattern stops. Frames follow back to back, so of the rest of the
 * buffer only the partial frame at its end is kept (head/headn): the next read
 * then continues exactly where that frame does. */
static int ft_resync(struct ft4222 *f, uint8_t *head, size_t *headn) {
    static uint8_t b[16384];
    if (ft_read(f, b, sizeof b)) return -1;
    int run = 0;
    for (size_t i = 0; i < sizeof b; i++) {
        if (b[i] == SYNC[run & 3]) {
            if (++run == 16) {
                size_t j = i + 1;
                while (j < sizeof b && b[j] == SYNC[(j - i - 1) & 3]) j++;
                *headn = (sizeof b - j) % SCOPE_FRAME;
                memcpy(head, b + sizeof b - *headn, *headn);
                return 1;
            }
        } else run = b[i] == SYNC[0] ? 1 : 0;
    }
    return 0;
}

static void *scope_thread(void *arg) {
    (void)arg;
    char warned[160] = "";
    static uint8_t frame[SCOPE_FRAME];
    while (scope_on && client_on && !g_stop) {
        struct ft4222 f;
        char err[160] = "";
        if (ft_open(&f)) snprintf(err, sizeof err, "FT4222 not available: %s", strerror(errno));
        else {
            size_t have = 0;
            int r = ft_resync(&f, frame, &have);
            if (r <= 0) snprintf(err, sizeof err, r < 0 ? "FT4222 read failed: %s" : "no frame sync in 16 KiB (radio menu SCU-LAN10 = ON?)%s", r < 0 ? strerror(errno) : "");
            else {
                LOG("scope: FT4222 bridge open, frames aligned");
                warned[0] = 0;
                while (scope_on && client_on && !g_stop) {
                    if (ft_read(&f, frame + have, SCOPE_FRAME - have)) { snprintf(err, sizeof err, "FT4222 read failed: %s", strerror(errno)); break; }
                    have = 0;
                    if (memcmp(frame + SCOPE_FRAME - 4, SYNC, 4)) {
                        /* Now and then the radio hands out one 0xFF before a frame is ready (seen on an
                         * FT-710, about once per 1000 frames, rarer at a slower SPI clock): the frame then
                         * starts with FF and its SYNC run starts at 4081 instead of 4080. Drop that byte and
                         * read one more; the end check above then confirms the frame. */
                        if (frame[0] == 0xFF && !memcmp(frame + SCOPE_FRAME - 15, SYNC, 4) && !memcmp(frame + SCOPE_FRAME - 11, SYNC, 4) &&
                            !memcmp(frame + SCOPE_FRAME - 7, SYNC, 4) && !memcmp(frame + SCOPE_FRAME - 3, SYNC, 3)) {
                            memmove(frame, frame + 1, SCOPE_FRAME - 1);
                            have = SCOPE_FRAME - 1;
                            st.scope_skips++;
                            continue;
                        }
                        st.scope_resyncs++;
                        if (ft_resync(&f, frame, &have) <= 0) { snprintf(err, sizeof err, "lost frame sync"); break; }
                        continue;
                    }
                    send_to(P_SCOPE, M_DATA | M_ACK, frame, SCOPE_FRAME, -1, 1);
                    st.scope_out++;
                }
            }
            ft_close(&f);
        }
        if (err[0] && strcmp(err, warned)) { LOG("scope: %s; retrying every 3 s", err); snprintf(warned, sizeof warned, "%s", err); }
        for (int i = 0; i < 30 && scope_on && client_on && !g_stop; i++) usleep(100000);
    }
    LOG("scope: stopped");
    return NULL;
}

static void start_scope(void) {
    if (opt.no_scope || scope_running) return;
    scope_on = 1;
    if (pthread_create(&scope_tid, NULL, scope_thread, NULL) == 0) scope_running = 1;
}
static void stop_scope(void) {
    scope_on = 0;
    if (scope_running) { pthread_join(scope_tid, NULL); scope_running = 0; }
}

/* ---- sessions ------------------------------------------------------------ */
static int consttime_eq(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b); unsigned d = (unsigned)(la ^ lb);
    for (size_t i = 0; i < la && i < lb; i++) d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}

/* Unit data (msg 07 on the ctrl port), the same layout in both directions:
 *   u32 session | u16 kind (0 text command, 1 page) | u16 option | then
 *   text: 255 bytes, NUL-padded, and one terminating byte (256 in all);
 *   page: u16 index | u16 length | u8 type (0 last, 1 more follow, 2 ack, 3 nack)
 *         | u8 ack wanted | u16 option | length bytes of content.
 * Yaesu's SCU-LAN10 Remote sends the text "putfile catcmd_table" after login
 * and waits 3 s for the text "Ready"; then it sends the table as one page
 * (type last, ack wanted) and waits 3 s for the text "Receive". Without these
 * answers it logs out. The table lists the CAT replies that are binary rather
 * than ';'-terminated, one "total length,prefix length,prefix" line each;
 * on_cat_readable reads those replies by length (bin_tab). */
enum { UNIT_TEXT = 0, UNIT_PAGE = 1 };
enum { PAGE_LAST = 0, PAGE_MORE = 1, PAGE_ACK = 2 };
static int unit_putfile;                /* "putfile" answered with "Ready": pages expected */
static int unit_cat_table;              /* and the file is catcmd_table */
static char unit_file[4096]; static size_t unit_file_n;

static void cat_table_load(const char *t) {
    nbin = 0;
    for (const char *l = t; *l && nbin < (int)(sizeof bin_tab / sizeof bin_tab[0]); ) {
        const char *e = strchr(l, '\n'); size_t ln = e ? (size_t)(e - l) : strlen(l);
        char line[64]; if (ln >= sizeof line) ln = sizeof line - 1;
        memcpy(line, l, ln); line[ln] = 0;
        l += ln + (e ? 1 : 0);
        char *cr = strchr(line, '\r'); if (cr) *cr = 0;
        unsigned long total, plen; char pfx[16]; int ok = 1;
        if (sscanf(line, "%lu,%lu,%15[^,]", &total, &plen, pfx) != 3) continue;   /* a header or an empty line */
        if (plen < 1 || plen > strlen(pfx) || total <= plen || total > CAT_BIN_MAX) ok = 0;
        for (size_t i = 0; ok && i < plen; i++) if (pfx[i] < 0x20 || pfx[i] >= 0x7F || pfx[i] == ';') ok = 0;
        if (!ok) { LOG("ctrl: catcmd_table line \"%s\" not usable, skipped", line); continue; }
        bin_tab[nbin].total = total; bin_tab[nbin].plen = plen;
        memcpy(bin_tab[nbin].pfx, pfx, plen); bin_tab[nbin].pfx[plen] = 0;
        nbin++;
    }
    LOG("ctrl: catcmd_table: %d binary CAT replies read by length", nbin);
}

static void unit_send_text(const char *text) {
    uint8_t b[8 + 256] = { sid };
    b[4] = UNIT_TEXT;
    size_t n = strnlen(text, 255);
    memcpy(b + 8, text, n);
    send_to(P_CTRL, M_DATA | M_ACK, b, 8 + n + 1, -1, 0);       /* the unit: the text and one NUL */
}

static void unit_send_page_ack(unsigned index) {
    uint8_t b[8 + 8] = { sid };
    b[4] = UNIT_PAGE;
    b[8] = (uint8_t)(index & 0xFF); b[9] = (uint8_t)(index >> 8);
    b[12] = PAGE_ACK;
    send_to(P_CTRL, M_DATA | M_ACK, b, sizeof b, -1, 0);
}

static void printable(char *dst, size_t dn, const uint8_t *src, size_t n) {
    size_t o = 0;
    for (size_t i = 0; i < n && src[i] && o + 1 < dn; i++)
        if (src[i] != '\r') dst[o++] = src[i] == '\n' ? '|' : (src[i] < 0x20 || src[i] > 0x7E) ? '.' : (char)src[i];
    dst[o] = 0;
}

static void on_unit_data(const struct pkt *p) {
    if (p->n < 8) return;
    unsigned kind = (unsigned)(p->body[4] | p->body[5] << 8);
    if (kind == UNIT_TEXT) {
        char cmd[256];
        printable(cmd, sizeof cmd, p->body + 8, p->n - 8 < 255 ? p->n - 8 : 255);
        if (!strncmp(cmd, "putfile ", 8)) {
            LOG("ctrl: \"%s\": answering Ready", cmd);
            unit_putfile = 1; unit_file_n = 0;
            unit_cat_table = !strcmp(cmd + 8, "catcmd_table");
            unit_send_text("Ready");
        } else LOG("ctrl: unit command \"%s\" not known, no answer", cmd);
    } else if (kind == UNIT_PAGE && p->n >= 16) {
        unsigned index = (unsigned)(p->body[8] | p->body[9] << 8), len = (unsigned)(p->body[10] | p->body[11] << 8);
        uint8_t type = p->body[12], want_ack = p->body[13];
        if (len > p->n - 16) len = (unsigned)(p->n - 16);
        char text[512];
        printable(text, sizeof text, p->body + 16, len);
        LOG("ctrl: page %u (%u bytes, %s): %s", index, len, type == PAGE_LAST ? "last" : type == PAGE_MORE ? "more follow" : "other", text);
        if (want_ack) unit_send_page_ack(index);
        if (unit_putfile && type <= PAGE_MORE) {
            size_t k = len < sizeof unit_file - 1 - unit_file_n ? len : sizeof unit_file - 1 - unit_file_n;
            memcpy(unit_file + unit_file_n, p->body + 16, k); unit_file_n += k;
        }
        if (type == PAGE_LAST && unit_putfile) {
            unit_putfile = 0;
            unit_file[unit_file_n] = 0;
            if (unit_cat_table) cat_table_load(unit_file);
            unit_send_text("Receive");
        }
    } else LOG("ctrl: unit data of kind %u (%zu bytes) ignored", kind, p->n);
}

/* The last port open answered, while the client has not moved on yet. Clients go
 * one step at a time: SCU-LAN10 Remote sends the next open only once the previous
 * one is answered, and the port inits after the last; POTACAT inits each port
 * before it opens the next. So a new open or a port init shows that every answer
 * before it arrived, and only the last one can be missing. Nothing for 0.5 s after
 * it: it got lost and goes out again (up to three times, within the program's 3 s).
 * Never more: a second answer to an open that did arrive is what upsets SCU-LAN10
 * Remote (see M_SETUP). */
static struct { double at; int tries; uint8_t ch; } open_wait[NPORTS];

static void open_wait_tick(double t) {
    static const uint8_t zero4[4] = { 0 };
    for (int i = 1; i < NPORTS; i++) {
        if (!open_wait[i].at || t - open_wait[i].at < 0.5) continue;
        if (open_wait[i].tries >= 3) { open_wait[i].at = 0; continue; }
        send_to(P_CTRL, M_SETUP | M_ACK, zero4, 4, open_wait[i].ch, 0);
        open_wait[i].tries++; open_wait[i].at = t;
        LOG("%s: the client did not go on 0.5 s after its open was answered: answer sent again", PORT_NAME[i]);
    }
}

static void end_session(const char *why) {
    if (!client_on) return;
    LOG("session ended: %s", why);
    bin_again_n = 0;                    /* a pending copy is for this client only */
    memset(open_wait, 0, sizeof open_wait);
    unkey("session ended");
    if (!nlisten) stop_audio();         /* a browser listening keeps the capture */
    stop_play();
    client_on = 0;
    stop_scope();
    pthread_mutex_lock(&net_lock);
    memset(peer_ok, 0, sizeof peer_ok);
    pthread_mutex_unlock(&net_lock);
    sid = 0;
}

static void new_session(const struct sockaddr_in *from, const char *user) {
    unkey("new login");
    if (!nlisten) stop_audio();
    stop_play();
    client_on = 0; stop_scope();
    pthread_mutex_lock(&net_lock);
    memset(peer_ok, 0, sizeof peer_ok);
    memset(seqs, 0, sizeof seqs); scope_seq = 0;
    memset(open_wait, 0, sizeof open_wait);
    peer[P_CTRL] = *from; peer_ok[P_CTRL] = 1;
    client_ip = from->sin_addr;
    pthread_mutex_unlock(&net_lock);
    sid = (uint8_t)(1 + rand() % 255);
    client_on = 1; last_rx = now(); session_start = last_rx; last_tx_seq = -1;
    client_mac[0] = client_name[0] = 0; client_mac_try = 0; fp_left = 30; unit_putfile = 0; nbin = 0;
    client_prog[0] = client_first[0] = 0;
    LOG("login from %s as \"%s\": session 0x%02x", inet_ntoa(from->sin_addr), user, sid);
    uint8_t b[14] = { sid, 0, 0, 0, 0, 0, 0, 0 };
    memcpy(b + 8, CAPS, 6);
    send_to(P_CTRL, M_AUTH | M_ACK, b, sizeof b, -1, 0);
}

static void on_packet(int port, const uint8_t *buf, size_t len, const struct sockaddr_in *from) {
    static struct pkt p;
    if (parse_pkt(buf, len, &p)) { if (opt.verbose) LOG("%s: malformed %zu-byte packet dropped", PORT_NAME[port], len); return; }
    if (p.msg == M_AUTH && port == P_CTRL) {
        char user[34] = { 0 }, pw[34] = { 0 };
        if (p.n >= 68) { memcpy(user, p.body + 2, 33); memcpy(pw, p.body + 35, 33); }
        if (!(consttime_eq(user, user_ok) & consttime_eq(pw, pass_ok))) {
            LOG("login from %s refused (wrong user or password), no reply", inet_ntoa(from->sin_addr));
            return;
        }
        new_session(from, user);
        {   /* the login without the password: to tell client programs apart */
            char hx[3 * 64 + 1] = ""; size_t o = 0;
            for (size_t i = 0; i < p.n && o + 3 < sizeof hx; i++) {
                if (i >= 35 && i < 68) { if (i == 35) o += (size_t)snprintf(hx + o, sizeof hx - o, "[pw] "); continue; }
                if (i >= 2 && i < 35) { if (i == 2) o += (size_t)snprintf(hx + o, sizeof hx - o, "[user] "); continue; }
                o += (size_t)snprintf(hx + o, sizeof hx - o, "%02x ", p.body[i]);
            }
            LOG("client fingerprint: auth %zu bytes, channel %02x seq %u: %s", p.n, p.channel, p.seq, hx);
        }
        return;
    }
    if (!client_on || from->sin_addr.s_addr != client_ip.s_addr) return;   /* one client, like the unit */
    pthread_mutex_lock(&net_lock);
    peer[port] = *from; peer_ok[port] = 1;
    pthread_mutex_unlock(&net_lock);
    last_rx = now();
    uint8_t zero8[8] = { 0 };
    if (fp_left > 0) {
        fp_left--;
        if (p.msg == M_DATA && port == P_CAT && p.n > 8)
            LOG("client fingerprint: cat \"%.*s\"", (int)(p.n - 8 < 60 ? p.n - 8 : 60), (const char *)p.body + 8);
        else if (!(p.msg == M_DATA && port == P_AUDIO)) {
            char hx[3 * 16 + 1] = ""; size_t o = 0;
            for (size_t i = 0; i < p.n && i < 16; i++) o += (size_t)snprintf(hx + o, sizeof hx - o, "%02x ", p.body[i]);
            LOG("client fingerprint: %s msg %02x channel %02x %zu bytes: %s", PORT_NAME[port], p.msg, p.channel, p.n, hx);
        }
    }
    switch (p.msg) {
    case M_LOGOUT:
        /* 01 | u32 session | u32 0 (SCU-LAN10 Remote on exit; POTACAT sends none).
         * Only for the current session: a late packet must not end a newer one. */
        if (port == P_CTRL && p.n >= 5 && p.body[1] == sid && !p.body[2] && !p.body[3] && !p.body[4]) {
            send_to(P_CTRL, M_LOGOUT | M_ACK, zero8, 4, p.channel, 0);
            end_session("logout");
        } else LOG("%s: logout for another session ignored", PORT_NAME[port]);
        break;
    case M_KEEPALIVE:
        send_to(port, M_KEEPALIVE | M_ACK, zero8, port == P_CTRL ? 1 : 4, p.channel, 0);   /* as the unit */
        break;
    case M_SETUP: {                                     /* acks carry the request's channel */
        /* SCU-LAN10 Remote sends every port open twice. A second answer to the
         * last one (scope) arrives after it stopped reading the ctrl socket; it
         * stays unread, so WSAAsyncSelect posts no further FD_READ and every
         * health-check reply is missed: "Control Port: timedout" after ~31 s.
         * Answer a repeat (same channel and body within 1 s) only once. */
        static uint8_t last_ch, last_body[32]; static size_t last_n; static double last_t;
        double t = now();
        if (p.channel == last_ch && p.n == last_n && p.n <= sizeof last_body &&
            !memcmp(last_body, p.body, p.n) && t - last_t < 1.0) break;
        last_ch = p.channel; last_n = p.n < sizeof last_body ? p.n : sizeof last_body;
        memcpy(last_body, p.body, last_n); last_t = t;
        send_to(port, M_SETUP | M_ACK, zero8, 4, p.channel, 0);
        memset(open_wait, 0, sizeof open_wait);         /* the opens before this one were answered */
        for (int i = 1; i < NPORTS; i++)
            if (CHANNEL_OF[i] == p.channel) { open_wait[i].at = t; open_wait[i].tries = 0; open_wait[i].ch = p.channel; }
        break;
    }
    case M_PORT_INIT:
        memset(open_wait, 0, sizeof open_wait);         /* all answers arrived */
        send_to(port, M_PORT_INIT | M_ACK, zero8, 4, p.channel, 0);
        LOG("%s: port init from %s:%d", PORT_NAME[port], inet_ntoa(from->sin_addr), ntohs(from->sin_port));
        if (port == P_AUDIO) start_audio();
        else if (port == P_SCOPE) start_scope();
        break;
    case M_DATA:
        if (port == P_CAT && p.n >= 8) {
            /* clients send each command twice with the same cmd_seq: run it once */
            double t = now();
            size_t kn = p.n - 4 < sizeof last_cmd_key ? p.n - 4 : sizeof last_cmd_key;
            if (kn == last_cmd_n && !memcmp(last_cmd_key, p.body + 4, kn) && t - last_cmd_t < 1.0) break;
            memcpy(last_cmd_key, p.body + 4, kn); last_cmd_n = kn; last_cmd_t = t;
            if (!client_prog[0] && t - session_start < 30) {   /* first commands: which program */
                char c[16]; size_t m = p.n - 8 < sizeof c - 1 ? p.n - 8 : sizeof c - 1;
                memcpy(c, p.body + 8, m); c[m] = 0;
                char *semi = strchr(c, ';'); if (semi) { semi[1] = 0; client_guess(c); }
            }
            on_cat_text(p.body + 8, p.n - 8);
        } else if (port == P_AUDIO) {
            on_tx_audio(p.body, p.n);
        } else if (port == P_CTRL) {
            on_unit_data(&p);
        }
        break;
    default: {                                          /* not known: logged, a few per session */
        static int nlogged; static double since;
        if (session_start != since) { since = session_start; nlogged = 0; }
        if (nlogged++ < 20) {
            char hx[3 * 16 + 1] = ""; size_t o = 0;
            for (size_t i = 0; i < p.n && i < 16; i++) o += (size_t)snprintf(hx + o, sizeof hx - o, "%02x ", p.body[i]);
            LOG("%s: msg %02x channel %02x (%zu bytes) not handled: %s", PORT_NAME[port], p.msg, p.channel, p.n, hx);
        }
    }
    }
}

/* ---- radio state seen on the CAT line ---------------------------------------- */
/* Every reply the radio sends passes here, the client's and the server's own: the
 * frequency, mode and power for the page (Listen, Mode and Power cards) and the rigctld
 * port, and front-panel tuning for the idle switch-off. t_* is when the radio last
 * reported each value, q_* when the server last asked for it (rs_poll). */
static struct {
    long fa, fb; char md, ft; int pc;
    double t_fa, t_fb, t_md, t_ft, t_pc, q_fa, q_fb, q_md, q_ft, q_pc;
} rs = { .md = '2', .ft = '0', .pc = -1 };
static double idle_since;               /* the radio was last in use then (idle switch-off) */

/* ---- receiver controls (the Receiver card on the phone page) ---------------------
 * The FT-710's front-panel receive controls, as in Yaesu's CAT manual (FTDX10/FT-710
 * family; the same formats in flrig's and Hamlib's FT-710 drivers). Each has a read
 * (query), its answer (prefix + digits) and a set format. None of them keys the radio.
 * The server reads them only while someone has the page open ("panel" from the page,
 * at most one query every 0.5 s), so they cost no CAT traffic otherwise. */
enum { RX_AF, RX_RF, RX_SQL, RX_AMP, RX_ATT, RX_AGC, RX_NB, RX_NBL, RX_DNR, RX_DNRL, RX_DNF,
       RX_NOTCH, RX_NOTCHF, RX_WIDTH, RX_SHIFT, RX_NAR, RX_CONT, RX_CONTF, RX_APF, RX_APFF,
       TX_MIC, TX_PROC, TX_PROCL, TX_MON, TX_MONL, TX_KS, RX_N };
#define RX_IS_TX(i) ((i) >= TX_MIC)     /* the Transmit card: only with allow_tx */
static const struct { const char *name, *query, *answer, *set; int digits, lo, hi; } RXC[RX_N] = {
    [RX_AF]     = { "af",     "AG0;",  "AG0",  "AG0%03d;",  3, 0, 255 },   /* AF gain (the radio's speaker) */
    [RX_RF]     = { "rf",     "RG0;",  "RG0",  "RG0%03d;",  3, 0, 255 },
    [RX_SQL]    = { "sql",    "SQ0;",  "SQ0",  "SQ0%03d;",  3, 0, 100 },
    [RX_AMP]    = { "amp",    "PA0;",  "PA0",  "PA0%d;",    1, 0, 2 },     /* IPO, AMP 1, AMP 2 */
    [RX_ATT]    = { "att",    "RA0;",  "RA0",  "RA0%d;",    1, 0, 3 },     /* off, 6, 12, 18 dB */
    [RX_AGC]    = { "agc",    "GT0;",  "GT0",  "GT0%d;",    1, 0, 4 },     /* set: off, fast, mid, slow, auto; answer 4..6 = auto-fast/mid/slow */
    [RX_NB]     = { "nb",     "NB0;",  "NB0",  "NB0%d;",    1, 0, 1 },
    [RX_NBL]    = { "nbl",    "NL0;",  "NL0",  "NL0%03d;",  3, 0, 10 },
    [RX_DNR]    = { "dnr",    "NR0;",  "NR0",  "NR0%d;",    1, 0, 1 },
    [RX_DNRL]   = { "dnrl",   "RL0;",  "RL0",  "RL0%02d;",  2, 1, 15 },
    [RX_DNF]    = { "dnf",    "BC0;",  "BC0",  "BC0%d;",    1, 0, 1 },     /* auto notch */
    [RX_NOTCH]  = { "notch",  "BP00;", "BP00", "BP00%03d;", 3, 0, 1 },     /* manual notch on/off */
    [RX_NOTCHF] = { "notchf", "BP01;", "BP01", "BP01%03d;", 3, 1, 320 },   /* its frequency, x 10 Hz */
    [RX_WIDTH]  = { "width",  "SH0;",  "SH00", "SH00%02d;", 2, 0, 23 },    /* index into the width table, by mode */
    [RX_SHIFT]  = { "shift",  "IS0;",  "IS00", NULL,        5, -1200, 1200 }, /* IF shift, Hz, IS00+0000; */
    [RX_NAR]    = { "nar",    "NA0;",  "NA0",  "NA0%d;",    1, 0, 1 },
    [RX_CONT]   = { "cont",   "CO00;", "CO00", "CO00%04d;", 4, 0, 1 },     /* contour on/off */
    [RX_CONTF]  = { "contf",  "CO01;", "CO01", "CO01%04d;", 4, 10, 3200 }, /* its frequency, Hz */
    [RX_APF]    = { "apf",    "CO02;", "CO02", "CO02%04d;", 4, 0, 1 },     /* CW audio peak filter */
    [RX_APFF]   = { "apff",   "CO03;", "CO03", "CO03%04d;", 4, 0, 50 },    /* its offset: 0..50 = -250..+250 Hz */
    /* Transmit card. Not VOX (VX) nor break-in (BI): VOX keys the radio on audio alone, past every
     * check here, and break-in changes how CW keys. */
    [TX_MIC]    = { "mic",    "MG;",   "MG",   "MG%03d;",   3, 0, 100 },
    [TX_PROC]   = { "proc",   "PR0;",  "PR0",  "PR0%d;",    1, 0, 1 },     /* 0 off, 1 on (as Hamlib: the manual's 1/2 is wrong) */
    [TX_PROCL]  = { "procl",  "PL;",   "PL",   "PL%03d;",   3, 0, 100 },
    [TX_MON]    = { "mon",    "ML0;",  "ML0",  "ML0%03d;",  3, 0, 1 },     /* monitor on/off */
    [TX_MONL]   = { "monl",   "ML1;",  "ML1",  "ML1%03d;",  3, 0, 100 },
    [TX_KS]     = { "ks",     "KS;",   "KS",   "KS%03d;",   3, 4, 60 },    /* CW keyer speed, WPM */
};
#define RX_STALE 10.0                   /* read again after this many seconds */
static struct { int v[RX_N]; double t[RX_N], back[RX_N]; unsigned have; } rx;   /* have: bit i = v[i] known;
                                                                              * back: read back after a set, then */
static int radio_on(double t);
static int tx_busy(void);
static double panel_seen;               /* the page last said it is open ("panel") */
static double hass_seen;                /* the MQTT bridge (Home Assistant) last asked ("hass") */
static int rx_turn;
static double rx_last_q;

static void rx_mode_changed(void) { rx.t[RX_WIDTH] = 0; rx.t[RX_NAR] = 0; }   /* both depend on the mode */

static void rx_on_reply(const char *r, size_t n, double t) {
    for (int i = 0; i < RX_N; i++) {
        size_t a = strlen(RXC[i].answer);
        if (strncmp(r, RXC[i].answer, a) || n != a + (size_t)RXC[i].digits + 1) continue;
        const char *d = r + a;
        int v;
        if (i == RX_SHIFT) {
            if ((d[0] != '+' && d[0] != '-') || !isdigit((unsigned char)d[1])) return;
            v = atoi(d + 1); if (d[0] == '-') v = -v;
        } else {
            for (int k = 0; k < RXC[i].digits; k++) if (!isdigit((unsigned char)d[k])) return;
            v = atoi(d);
        }
        if (i == RX_AGC && v > 6) return;
        if (i == TX_PROC) v = v != 0;                  /* a 2 (the manual's "on") counts as on too */
        rx.v[i] = v; rx.t[i] = t; rx.have |= 1u << i;
        return;
    }
}

static int panel_open(double t) { return panel_seen > 0 && t - panel_seen < 25; }
static int hass_open(double t) { return hass_seen > 0 && t - hass_seen < 90; }

/* One stale control per call, in turn; called every 0.5 s. With the page open: every 0.5 s,
 * each value at most 10 s old. For Home Assistant alone ("hass" from the MQTT bridge, every
 * 30 s while it is connected): one every 3 s, each value at most about a minute old. */
static void rx_poll(double t) {
    int fast = panel_open(t);
    if ((!fast && !hass_open(t)) || cat_fd < 0 || tx_busy() || !radio_on(t)) return;
    double stale = fast ? RX_STALE : 60.0;
    for (int i = 0; i < RX_N; i++)                 /* first what was just set: did the radio take it? */
        if (rx.back[i] > 0 && t >= rx.back[i]) { rx.back[i] = 0; rx.t[i] = t; rx_last_q = t; own_query(RXC[i].query); return; }
    if (!fast && t - rx_last_q < 3.0) return;
    for (int k = 0; k < RX_N; k++) {
        int i = (rx_turn + k) % RX_N;
        if (t - rx.t[i] < stale || (RX_IS_TX(i) && !opt.allow_tx)) continue;
        rx_turn = i + 1; rx_last_q = t;
        rx.t[i] = t - stale + 2.0;                 /* asked: not again for 2 s if no answer comes */
        own_query(RXC[i].query);
        return;
    }
}

/* "rx NAME VALUE" / "txc NAME VALUE" from the page. Returns a reason when refused, else NULL. */
static const char *rx_set(int txc, const char *name, const char *val, char *cmd, size_t cmdsz) {
    int i;
    for (i = 0; i < RX_N; i++) if (!strcmp(name, RXC[i].name) && RX_IS_TX(i) == txc) break;
    if (i == RX_N) return "unknown control";
    if (txc && !opt.allow_tx) return "transmitting is not allowed (allow_tx)";
    char *e; long v = strtol(val, &e, 10);
    if (!*val || *e || v < RXC[i].lo || v > RXC[i].hi) return "value out of range";
    if (i == RX_SHIFT && v % 20) return "IF shift goes in 20 Hz steps";
    if (i == RX_WIDTH && strchr("45ABDF", rs.md)) return "AM and FM have no width setting (use narrow)";
    if (i == RX_WIDTH && v > (rs.md == '1' || rs.md == '2' ? 23 : 18)) return "no such width in this mode";
    if (i == RX_SHIFT) snprintf(cmd, cmdsz, "IS00%c%04ld;", v < 0 ? '-' : '+', labs(v));
    else if (i == RX_NOTCHF) snprintf(cmd, cmdsz, "BP00001;BP01%03ld;", v);   /* a new notch frequency: notch on */
    else snprintf(cmd, cmdsz, RXC[i].set, (int)v);
    double t = now();                               /* read back in 1.5 s: the radio may round or refuse */
    rx.v[i] = (int)v; rx.t[i] = t; rx.back[i] = t + 1.5; rx.have |= 1u << i;
    if (i == RX_NOTCHF) { rx.v[RX_NOTCH] = 1; rx.t[RX_NOTCH] = t; rx.back[RX_NOTCH] = t + 1.5; rx.have |= 1u << RX_NOTCH; }
    return NULL;
}

static void rx_status(FILE *f) {
    for (int g = 0; g < 2; g++) {                  /* "rx": the Receiver card, "txc": the Transmit card */
        fputs(g ? ",\"txc\":{" : ",\"rx\":{", f);
        int first = 1;
        for (int i = 0; i < RX_N; i++) {
            if (RX_IS_TX(i) != g) continue;
            int known = (rx.have & (1u << i)) && (!g || opt.allow_tx);
            if (known) fprintf(f, "%s\"%s\":%d", first ? "" : ",", RXC[i].name, rx.v[i]);
            else fprintf(f, "%s\"%s\":null", first ? "" : ",", RXC[i].name);
            first = 0;
        }
        fputs("}", f);
    }
}

/* The radio's own transmit state (the mic's PTT, the front panel, a foot switch): read
 * while the page or Home Assistant looks (rs_poll), shown as keyed "radio". Only shown:
 * nothing here acts on it. FT-710: RI0; (TX/RX digit), the others: TX;. */
static int radio_tx;
static double radio_tx_t, radio_tx_q;
#define RADIO_TX_FRESH 3.0

static void rs_on_reply(const char *r) {
    size_t n = strlen(r);
    double t = now();
    if (!strncmp(r, "FA", 2) && n >= 11 && isdigit((unsigned char)r[2])) {
        long v = atol(r + 2);
        if (rs.fa && v != rs.fa) idle_since = t;         /* someone tunes (the front panel, too) */
        rs.fa = v; rs.t_fa = t;
    } else if (!strncmp(r, "FB", 2) && n >= 11 && isdigit((unsigned char)r[2])) { rs.fb = atol(r + 2); rs.t_fb = t; }
    else if (!strncmp(r, "MD0", 3) && n == 5) { if (r[3] != rs.md) rx_mode_changed(); rs.md = r[3]; rs.t_md = t; }
    else if (!strncmp(r, "FT", 2) && n == 4 && (r[2] == '0' || r[2] == '1')) { rs.ft = r[2]; rs.t_ft = t; }
    else if (!strncmp(r, "PC", 2) && n >= 5 && isdigit((unsigned char)r[2])) { rs.pc = atoi(r + 2); rs.t_pc = t; }
    else if (is_ft710() && !strncmp(r, "RI", 2) && n == 11) { radio_tx = r[5] != '0'; radio_tx_t = t; }
    else if (!is_ft710() && !strncmp(r, "TX", 2) && n == 4 && isdigit((unsigned char)r[2])) { radio_tx = r[2] != '0'; radio_tx_t = t; }
    else rx_on_reply(r, n, t);
}

static int radio_on(double t) {
    return codec_present() || (ps_answer_t > 0 && t - ps_answer_t < 10 && ps_state == '1');
}

/* Something transmits or is about to: frequency and mode stay as they are. */
static int tx_busy(void) {
    return keyed_at > 0 || pending_key[0] || delayed_unkey[0] || wspr_state != W_IDLE || now() < cw_watch_until || tune_at > 0;
}

/* ---- idle switch-off (idle_off) ----------------------------------------------- */
/* A radio switched on from here (the page, Home Assistant, the schedule or a client's
 * PS1;) is switched off again after idle_off minutes in which nobody
 * used it: no client, no browser listening, no transmission or beacon, no
 * frequency change. A radio switched on at its front panel is never switched off. */
static int remote_on;                   /* switched on from here since it was last off */
static double remote_on_at;

static void note_power_on(const char *who) {
    if (!remote_on && opt.idle_off > 0) LOG("radio switched on by %s: it goes off after %g min unused", who, opt.idle_off);
    remote_on = 1; remote_on_at = idle_since = now();
}

static void idle_tick(double t) {
    if (!radio_on(t)) {
        if (t - remote_on_at > 30) remote_on = 0;         /* off; in the first 30 s it may still be starting */
        idle_since = t;
        return;
    }
    if (client_on || nlisten || tx_busy() || wspr_left > 0 || sched_armed || stuck_from > 0) idle_since = t;
    if (opt.idle_off <= 0 || !remote_on || t - idle_since < opt.idle_off * 60) return;
    LOG("radio unused for %g min since it was switched on from here: switching it off (PS0;)", opt.idle_off);
    power_on_second_at = 0;
    cat_write("PS0;");
    remote_on = 0; idle_since = t;
}

/* ---- CAT baud rate ------------------------------------------------------------ */
/* The radio's CAT-1 RATE must match --baud (Yaesu's SCU-LAN10 setup: 115200 on the
 * FT-710, 38400 on the FTDX10/FTDX101). With the radio on (its codec is there) and
 * no valid reply for 8 s, the next rate is tried, so an update with a new default
 * still finds a radio set to the old one; the log says which rate answered.
 * Not in the first 30 s after the codec appears: a radio that is just being
 * switched on does not answer CAT yet, and trying other rates then cost the
 * scheduled WSPR slot half a minute of CAT (2026-11-19, 18:02). */
static void baud_tick(double t) {
    static const int R[] = { 115200, 38400, 19200, 9600, 4800 };   /* the usual two first */
    static int tries;
    static double codec_since;
    if (!codec_present()) { codec_since = 0; return; }
    if (!codec_since) codec_since = t;
    if (t - codec_since < 30) return;
    if (cat_fd < 0 || !cat_unanswered_since || t - cat_unanswered_since < 8 || tx_busy()) return;
    int nb = R[tries++ % 5];
    if (nb == opt.baud) nb = R[tries++ % 5];
    LOG("CAT: no answer for 8 s at %d baud with the radio on; trying %d", opt.baud, nb);
    opt.baud = nb; baud_told = 0;
    struct termios tio;
    if (!tcgetattr(cat_fd, &tio)) {
        cfsetispeed(&tio, baud_const(nb)); cfsetospeed(&tio, baud_const(nb));
        tcsetattr(cat_fd, TCSANOW, &tio); tcflush(cat_fd, TCIOFLUSH);
    }
    cat_rxn = 0; bin_n = bin_total = 0; bin_peek = 0;
    cat_unanswered_since = 0;            /* the next write starts the next 8 s */
}

static int tcp_listen(int port, const char *what) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    int one = 1;
    if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, opt.bind, &a.sin_addr);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 4)) {
        LOG("%s port %d: %s (off)", what, port, strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    return fd;
}

/* ---- listen port: the receiver in the browser ------------------------------------ */
/* GET /rx?sid=SESSION on --listen-port streams the receive audio as 8 kHz mu-law
 * (64 kbit/s, audio/basic) until the browser closes it. The session is the phone
 * page's LuCI login, checked with --listen-auth (ubus session access). Up to three
 * at a time; the capture runs while anyone listens, with or without a client. */
#define LISTEN_MAX 3
static int lis_lfd = -1;
static struct { int fd, streaming; char in[1024]; size_t n; double t0; char ip[16]; } lis[LISTEN_MAX];
static int nlis;                        /* connections; nlisten of them are streaming */
static int16_t dec_hist[31]; static int dec_phase;
/* 31-tap lowpass (3.5 kHz at 16 kHz, Hamming, Q15) before taking every second sample */
static const int16_t DEC_FIR[31] = { 54, 26, -80, -103, 122, 298, -90, -640, -171, 1093, 891, -1560, -2632, 1913, 10108, 14310,
                                     10108, 1913, -2632, -1560, 891, 1093, -171, -640, -90, 298, 122, -103, -80, 26, 54 };

static uint8_t mulaw(int v) {                           /* G.711 mu-law */
    int sign = v < 0 ? 0x80 : 0;
    if (v < 0) v = -v;
    if (v > 32635) v = 32635;
    v += 0x84;
    int exp = 7;
    for (int m = 0x4000; !(v & m) && exp > 0; m >>= 1) exp--;
    int mant = (v >> (exp + 3)) & 0x0F;
    return (uint8_t)~(sign | exp << 4 | mant);
}

static void lis_open_listener(void) {
    if (opt.listen_port <= 0 || (lis_lfd = tcp_listen(opt.listen_port, "listen")) < 0) return;
    LOG("listen port %s:%d: receive audio for the phone page (8 kHz mu-law)%s", opt.bind, opt.listen_port,
        opt.listen_auth[0] ? "" : ", NO session check");
}

static void lis_close(int i, const char *why) {
    if (lis[i].streaming) {
        nlisten--;
        LOG("listen: %s stopped after %.0f s (%s)", lis[i].ip, now() - lis[i].t0, why);
        if (!nlisten && !(client_on && peer_ok[P_AUDIO])) stop_audio();
    }
    close(lis[i].fd);
    lis[i] = lis[--nlis];
}

static void lis_accept(void) {
    struct sockaddr_in from; socklen_t fl = sizeof from;
    int fd = accept4(lis_lfd, (struct sockaddr *)&from, &fl, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    if (nlis >= LISTEN_MAX) {
        static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        if (send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL) < 0) { /* closing anyway */ }
        close(fd);
        return;
    }
    int sb = 16384; setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);   /* ~2 s: a slow phone loses audio, the server waits for nobody */
    memset(&lis[nlis], 0, sizeof lis[nlis]);
    lis[nlis].fd = fd; lis[nlis].t0 = now();
    snprintf(lis[nlis].ip, sizeof lis[nlis].ip, "%s", inet_ntoa(from.sin_addr));
    nlis++;
}

/* 1 if the page session `sid` (32 hex digits) may read the radio's status. */
static int lis_session_ok(const char *sid) {
    if (!opt.listen_auth[0]) return 1;
    if (strlen(sid) != 32 || strspn(sid, "0123456789abcdef") != 32) return 0;
    char cmd[512], b[256] = "";
    snprintf(cmd, sizeof cmd, opt.listen_auth, sid);
    FILE *p = popen(cmd, "r"); if (!p) return 0;
    size_t n = fread(b, 1, sizeof b - 1, p); b[n] = 0;
    pclose(p);
    const char *a = strstr(b, "\"access\"");
    if (!a) return 0;
    a += 8;
    while (*a == ' ' || *a == ':' || *a == '\t') a++;
    return !strncmp(a, "true", 4);
}

static void lis_readable(int i) {
    char tmp[512];
    ssize_t r = lis[i].streaming ? recv(lis[i].fd, tmp, sizeof tmp, 0)
                                 : recv(lis[i].fd, lis[i].in + lis[i].n, sizeof lis[i].in - 1 - lis[i].n, 0);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { lis_close(i, r == 0 ? "closed" : strerror(errno)); return; }
    if (r < 0 || lis[i].streaming) return;
    lis[i].n += (size_t)r; lis[i].in[lis[i].n] = 0;
    if (!strstr(lis[i].in, "\r\n\r\n")) { if (lis[i].n >= sizeof lis[i].in - 1) lis_close(i, "request too long"); return; }
    char sid[64] = "";
    const char *q = strstr(lis[i].in, "sid=");
    int path_ok = !strncmp(lis[i].in, "GET /rx", 7);
    if (path_ok && q && q < strstr(lis[i].in, "\r\n")) sscanf(q + 4, "%63[0-9a-fA-F]", sid);
    if (!path_ok || !lis_session_ok(sid)) {
        static const char no[] = "HTTP/1.1 403 Forbidden\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        if (send(lis[i].fd, no, sizeof no - 1, MSG_NOSIGNAL) < 0) { /* closing anyway */ }
        LOG("listen: %s refused (no valid page session)", lis[i].ip);
        lis_close(i, "refused");
        return;
    }
    if (!codec_present()) {                             /* radio off: say so instead of streaming silence */
        static const char off[] = "HTTP/1.1 409 Conflict\r\nAccess-Control-Allow-Origin: *\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        if (send(lis[i].fd, off, sizeof off - 1, MSG_NOSIGNAL) < 0) { /* closing anyway */ }
        lis_close(i, "radio off");
        return;
    }
    static const char ok[] = "HTTP/1.1 200 OK\r\nContent-Type: audio/basic\r\nCache-Control: no-store\r\n"
                             "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n";
    if (send(lis[i].fd, ok, sizeof ok - 1, MSG_NOSIGNAL) < 0) { lis_close(i, strerror(errno)); return; }
    lis[i].streaming = 1; lis[i].t0 = now(); nlisten++;
    LOG("listen: %s listening (%d now)", lis[i].ip, nlisten);
    idle_since = now();
    if (!rec_pid && codec_present()) start_audio();     /* else the main loop starts it once the codec is there */
}

/* One 10 ms capture frame (16 kHz stereo): the left channel, lowpass, every
 * second sample, mu-law, to everyone listening. */
static void listen_feed(const uint8_t *frame) {
    uint8_t out[FRAME_BYTES / 8];
    size_t k = 0;
    for (size_t s = 0; s < FRAME_BYTES / 4; s++) {
        memmove(dec_hist, dec_hist + 1, 30 * sizeof dec_hist[0]);
        dec_hist[30] = (int16_t)(frame[4 * s] | frame[4 * s + 1] << 8);
        if ((dec_phase ^= 1)) continue;
        int32_t acc = 0;
        for (int j = 0; j < 31; j++) acc += (int32_t)DEC_FIR[j] * dec_hist[j];
        out[k++] = mulaw(acc >> 15);
    }
    for (int i = 0; i < nlis; i++) {
        if (!lis[i].streaming) continue;
        if (send(lis[i].fd, out, k, MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            lis_close(i, strerror(errno)); i--;
        }
    }
}

/* A connection that sends no complete request within 5 s is dropped. */
static void lis_tick(double t) {
    for (int i = 0; i < nlis; i++) if (!lis[i].streaming && t - lis[i].t0 > 5) { lis_close(i, "no request"); i--; }
}

/* ---- rigctld port: the radio for logging programs ------------------------------- */
/* --rigctld-port speaks Hamlib's rigctld network protocol, so that a logging program
 * (WaveLogGate, or anything set to Hamlib model 2, "NET rigctl") sees the radio's
 * frequency, mode and power whoever holds the one SCU-LAN10 session, or with none.
 * Reads come from what the radio last reported (rs, kept fresh by rs_poll and by
 * every reply a client asks for): no extra CAT per read, so a program polling every
 * second costs the radio nothing. Sets (frequency, mode, split) go to the radio
 * unless something transmits. It never keys: PTT, levels and functions are refused,
 * and nothing here reaches the keying code. No login: for the LAN only.
 * WaveLogGate opens a connection per command, so connections are not logged. */
#define RIG_MAX 8
static int rig_lfd = -1, rig_port;
static struct { int fd; char in[256]; size_t n; double t; char ip[16]; } rig[RIG_MAX];
static int nrig;
static double rig_used_t;               /* last command on the port */
static char rig_ip[16];                 /* where it came from */

static int rig_active(double t) { return rig_used_t > 0 && t - rig_used_t < 30; }

#define RIG_VFO_INFO 1                  /* \get_vfo_info: has no one-letter form (w is raw CAT, refused) */
/* Hamlib's error codes, as rigctld reports them */
enum { RIG_EINVAL = -1, RIG_ENIMPL = -4, RIG_ETIMEOUT = -5, RIG_ERJCTED = -9, RIG_ENAVAIL = -11 };

/* FT-710 mode codes (MD0x), Hamlib's names for them, passband reported in Hz */
static const struct { char md; const char *name; int width; } RIG_MODES[] = {
    { '1', "LSB", 3000 }, { '2', "USB", 3000 }, { '3', "CW", 500 }, { '4', "FM", 9000 }, { '5', "AM", 9000 },
    { '6', "RTTY", 3000 }, { '7', "CWR", 500 }, { '8', "PKTLSB", 3000 }, { '9', "RTTYR", 3000 },
    { 'A', "PKTFM", 9000 }, { 'B', "FM", 9000 }, { 'C', "PKTUSB", 3000 }, { 'D', "AM", 9000 },
    { 'E', "PSK", 500 }, { 'F', "PKTFM", 9000 },
};
/* names a program may send to set a mode: Hamlib's, the radio's, and digital modes */
static const struct { const char *name; char md; } RIG_SET_MODES[] = {
    { "LSB", '1' }, { "USB", '2' }, { "CW", '3' }, { "FM", '4' }, { "AM", '5' }, { "RTTY", '6' }, { "CWR", '7' },
    { "PKTLSB", '8' }, { "RTTYR", '9' }, { "PKTFM", 'A' }, { "PKTUSB", 'C' }, { "PSK", 'E' },
    { "CW-U", '3' }, { "CW-L", '7' }, { "CWL", '7' }, { "RTTY-L", '6' }, { "RTTY-U", '9' }, { "RTTY-R", '9' },
    { "DATA-U", 'C' }, { "DATA-L", '8' }, { "DATA", 'C' }, { "DIGI", 'C' }, { "DIGITAL", 'C' }, { "PKT", 'C' },
    { "FT8", 'C' }, { "FT4", 'C' }, { "JT65", 'C' }, { "JT9", 'C' }, { "JS8", 'C' }, { "WSPR", 'C' }, { "Q65", 'C' },
    { "MSK144", 'C' }, { "FST4", 'C' }, { "FST4W", 'C' }, { "MFSK", 'C' }, { "OLIVIA", 'C' },
    { "PSK31", 'E' }, { "PSK63", 'E' }, { "BPSK31", 'E' },
};
#define RIG_MODE_MASK "0x1dbf"          /* AM CW USB LSB RTTY FM CWR RTTYR PKTLSB PKTUSB PKTFM */
/* What Hamlib's network backend (rigctl -m 2) reads first. Hamlib 4.7 wants the newer
 * key=value part ending in "done"; ptt_type 0 tells programs there is no PTT here. */
static const char RIG_DUMP_STATE[] = "1\n2\n0\n"
    "30000.000000 75000000.000000 " RIG_MODE_MASK " -1 -1 0x3 0x1\n0 0 0 0 0 0 0\n"
    "1800000.000000 54000000.000000 " RIG_MODE_MASK " 5000 100000 0x3 0x1\n0 0 0 0 0 0 0\n"
    RIG_MODE_MASK " 10\n0 0\n" RIG_MODE_MASK " 3000\n0 0\n"
    "9999\n9999\n0\n0\n10 20 \n6 12 18 \n0x0\n0x0\n0x1000\n0x0\n0x0\n0x0\n"
    "vfo_ops=0x0\nptt_type=0x0\ntargetable_vfo=0x0\nhas_set_vfo=1\nhas_get_vfo=1\nhas_set_freq=1\nhas_get_freq=1\n"
    "has_set_conf=0\nhas_get_conf=0\nhas_power2mW=1\nhas_mW2power=0\ntimeout=0\nrig_model=1049\ndone\n";

static void rig_open_listener(void) {
    if (opt.rigctld_port <= 0 || (rig_lfd = tcp_listen(opt.rigctld_port, "rigctld")) < 0) return;
    rig_port = opt.rigctld_port;
    LOG("rigctld port %s:%d: frequency, mode and power for logging programs (Hamlib NET rigctl), never keys",
        opt.bind, rig_port);
}

static void rig_close(int i) {
    close(rig[i].fd);
    rig[i] = rig[--nrig];
}

static void rig_accept(void) {
    struct sockaddr_in from; socklen_t fl = sizeof from;
    int fd = accept4(rig_lfd, (struct sockaddr *)&from, &fl, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return;
    if (nrig >= RIG_MAX) { close(fd); return; }
    int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    memset(&rig[nrig], 0, sizeof rig[nrig]);
    rig[nrig].fd = fd; rig[nrig].t = now();
    snprintf(rig[nrig].ip, sizeof rig[nrig].ip, "%s", inet_ntoa(from.sin_addr));
    nrig++;
}

/* The radio's state can be trusted: CAT there, radio on, a frequency read lately.
 * While something transmits rs_poll asks nothing, and nothing changes either. */
static int rig_fresh(double t) {
    return cat_fd >= 0 && radio_on(t) && rs.t_fa > 0 && (tx_busy() || t - rs.t_fa < 20);
}

static int rig_rprt(char *out, size_t n, int code) { return snprintf(out, n, "RPRT %d\n", code); }

static int rig_mode_reply(char *out, size_t n, char md) {
    for (size_t k = 0; k < sizeof RIG_MODES / sizeof RIG_MODES[0]; k++)
        if (RIG_MODES[k].md == md) return snprintf(out, n, "%s\n%d\n", RIG_MODES[k].name, RIG_MODES[k].width);
    return rig_rprt(out, n, RIG_ETIMEOUT);
}

/* A set: frequency (F, I), mode (M), split (S). Refused while anything transmits. */
static int rig_set(int i, char c, char **a, int na, char *out, size_t n) {
    double t = now();
    if (na < 1) return rig_rprt(out, n, RIG_EINVAL);
    if (c == 'M' && !strcmp(a[0], "?"))
        return snprintf(out, n, "AM CW USB LSB RTTY FM CWR RTTYR PKTLSB PKTUSB PKTFM\nRPRT 0\n");
    if (c == 'V') return rig_rprt(out, n, !strcasecmp(a[0], "VFOA") || !strcasecmp(a[0], "Main") || !strcasecmp(a[0], "currVFO") ? 0 : RIG_ENAVAIL);
    if (cat_fd < 0 || !radio_on(t)) return rig_rprt(out, n, RIG_ETIMEOUT);
    char b[24] = "";
    if (c == 'F' || c == 'I') {
        char *e; double hz = strtod(a[0], &e);
        if (e == a[0] || !(hz >= 30000 && hz <= 75000000)) return rig_rprt(out, n, RIG_EINVAL);
        long v = lround(hz);
        snprintf(b, sizeof b, "%s%09ld;", c == 'F' ? "FA" : "FB", v);
    } else if (c == 'S') {
        snprintf(b, sizeof b, "FT%c;", a[0][0] == '1' ? '1' : '0');
    } else if (c == 'M') {
        char md = 0;
        if (!strcasecmp(a[0], "SSB")) md = rs.fa && rs.fa < 10000000 ? '1' : '2';
        for (size_t k = 0; !md && k < sizeof RIG_SET_MODES / sizeof RIG_SET_MODES[0]; k++)
            if (!strcasecmp(a[0], RIG_SET_MODES[k].name)) md = RIG_SET_MODES[k].md;
        if (!md) return rig_rprt(out, n, RIG_EINVAL);
        snprintf(b, sizeof b, "MD0%c;", md);
    }
    if (tx_busy()) {
        note_refusal("rigctld %s: %c %s refused while transmitting", rig[i].ip, c, a[0]);
        return rig_rprt(out, n, RIG_ERJCTED);
    }
    LOG("rigctld %s: %c %s (%s)", rig[i].ip, c, a[0], b);
    cat_write(b);
    /* shown at once; the next read from the radio confirms it */
    if (c == 'F') { rs.fa = atol(b + 2); rs.t_fa = t; }
    else if (c == 'I') { rs.fb = atol(b + 2); rs.t_fb = t; }
    else if (c == 'S') { rs.ft = b[2]; rs.t_ft = t; }
    else { rs.md = b[3]; rs.t_md = t; }
    idle_since = t;                     /* a change counts as use (reads do not) */
    return rig_rprt(out, n, 0);
}

/* One command line; the reply goes to out. Returns 1 to close the connection. */
static int rig_command(int i, char *line, char *out, size_t n) {
    static const struct { const char *l; char s; } LONG[] = {
        { "get_freq", 'f' }, { "set_freq", 'F' }, { "get_mode", 'm' }, { "set_mode", 'M' }, { "get_vfo", 'v' },
        { "set_vfo", 'V' }, { "get_split_vfo", 's' }, { "set_split_vfo", 'S' }, { "get_split_freq", 'i' },
        { "set_split_freq", 'I' }, { "get_split_mode", 'x' }, { "get_ptt", 't' }, { "set_ptt", 'T' },
        { "get_vfo_info", RIG_VFO_INFO }, { "get_level", 'l' }, { "set_level", 'L' }, { "get_func", 'u' }, { "set_func", 'U' }, { "quit", 'q' },
    };
    char *a[8]; int na = 0;
    for (char *s = strtok(line, " \t"); s && na < 8; s = strtok(NULL, " \t")) a[na++] = s;
    out[0] = 0;
    if (!na) return 0;
    double t = now();
    rig_used_t = t;
    if (strcmp(rig_ip, rig[i].ip)) {    /* a program from another computer: once in the log */
        snprintf(rig_ip, sizeof rig_ip, "%s", rig[i].ip);
        LOG("rigctld: commands from %s", rig_ip);
    }
    char *cmd = a[0], c;
    if (cmd[0] == '+' || cmd[0] == ';' || cmd[0] == '|' || cmd[0] == ',') { rig_rprt(out, n, RIG_ENIMPL); return 0; }   /* extended replies */
    if (cmd[0] == '\\') {
        const char *l = cmd + 1;
        if (!strcmp(l, "dump_state")) { snprintf(out, n, "%s", RIG_DUMP_STATE); return 0; }
        if (!strcmp(l, "chk_vfo")) { snprintf(out, n, "0\n"); return 0; }
        /* Hamlib 4.7 asks this before every set_mode and waits for a number: not locked */
        if (!strcmp(l, "get_lock_mode")) { snprintf(out, n, "0\nRPRT 0\n"); return 0; }
        if (!strcmp(l, "get_powerstat")) { snprintf(out, n, "%d\n", radio_on(t) ? 1 : 0); return 0; }
        if (!strcmp(l, "power2mW")) {           /* the FT-710's 100 W */
            char *e; double v = na > 1 ? strtod(a[1], &e) : -1;
            if (na < 2 || e == a[1] || v < 0 || v > 1) rig_rprt(out, n, RIG_EINVAL);
            else snprintf(out, n, "%ld\n", lround(v * 100000));
            return 0;
        }
        c = 0;
        for (size_t k = 0; k < sizeof LONG / sizeof LONG[0]; k++) if (!strcmp(l, LONG[k].l)) c = LONG[k].s;
        if (!c) { rig_rprt(out, n, RIG_ENIMPL); return 0; }
    } else {
        if (cmd[1]) { rig_rprt(out, n, RIG_ENIMPL); return 0; }
        c = cmd[0];
    }
    switch (c) {
    case 'q': case 'Q': return 1;
    case 'F': case 'I': case 'M': case 'S': case 'V': rig_set(i, c, a + 1, na - 1, out, n); return 0;
    case 'T': case 'L': case 'U': rig_rprt(out, n, RIG_ENAVAIL); return 0;   /* never keys, changes nothing else */
    case 'v': snprintf(out, n, "VFOA\n"); return 0;
    case 'u': snprintf(out, n, "0\n"); return 0;
    case 't': snprintf(out, n, "%d\n", keyed_at > 0 || t < cw_watch_until || tune_at > 0 ? 1 : 0); return 0;
    }
    if (!rig_fresh(t)) { rig_rprt(out, n, RIG_ETIMEOUT); return 0; }   /* radio off or not answering */
    switch (c) {
    case 'f': snprintf(out, n, "%ld\n", rs.fa); break;
    case 'i': snprintf(out, n, "%ld\n", rs.ft == '1' && rs.fb ? rs.fb : rs.fa); break;
    case 'm': case 'x': rig_mode_reply(out, n, rs.md); break;
    case 's': snprintf(out, n, rs.ft == '1' ? "1\nVFOB\n" : "0\nVFOA\n"); break;
    case RIG_VFO_INFO: {                /* frequency, mode, width, split, satmode */
        const char *name = "USB"; int width = 3000;
        for (size_t k = 0; k < sizeof RIG_MODES / sizeof RIG_MODES[0]; k++)
            if (RIG_MODES[k].md == rs.md) { name = RIG_MODES[k].name; width = RIG_MODES[k].width; }
        snprintf(out, n, "%ld\n%s\n%d\n%d\n0\n", rs.fa, name, width, rs.ft == '1');
        break;
    }
    case 'l':
        if (na < 2 || strcasecmp(a[1], "RFPOWER")) rig_rprt(out, n, RIG_ENAVAIL);
        else if (rs.pc < 0) rig_rprt(out, n, RIG_ETIMEOUT);
        else snprintf(out, n, "%.6f\n", rs.pc / 100.0);
        break;
    default: rig_rprt(out, n, RIG_ENIMPL);
    }
    return 0;
}

static void rig_readable(int i) {
    ssize_t r = recv(rig[i].fd, rig[i].in + rig[i].n, sizeof rig[i].in - 1 - rig[i].n, 0);
    if (r == 0 || (r < 0 && errno != EAGAIN && errno != EINTR)) { rig_close(i); return; }
    if (r < 0) return;
    rig[i].n += (size_t)r; rig[i].in[rig[i].n] = 0; rig[i].t = now();
    char *nl;
    while ((nl = strchr(rig[i].in, '\n'))) {
        *nl = 0;
        char line[256]; snprintf(line, sizeof line, "%s", rig[i].in);
        line[strcspn(line, "\r")] = 0;
        size_t used = (size_t)(nl + 1 - rig[i].in);
        memmove(rig[i].in, nl + 1, rig[i].n - used + 1);
        rig[i].n -= used;
        char out[sizeof RIG_DUMP_STATE + 64];
        int quit = rig_command(i, line, out, sizeof out);
        size_t k = strlen(out);
        if (k && send(rig[i].fd, out, k, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)k) quit = 1;   /* a few bytes: a full buffer means a dead peer */
        if (quit) { rig_close(i); return; }
    }
    if (rig[i].n >= sizeof rig[i].in - 1) rig_close(i);  /* a line this long is no rigctld command */
}

/* Connections idle for 10 min are closed (a program that went away without closing). */
static void rig_tick(double t) {
    for (int i = 0; i < nrig; i++) if (t - rig[i].t > 600) { rig_close(i); i--; }
}

/* Keep rs fresh for the page and the rigctld port: FA, MD0 and PC, each when the
 * radio has not reported it for a while (a client's own polling counts, so a client
 * that reads them itself adds no traffic). Every 2 s while a logging program uses the
 * rigctld port or someone listens, else every 5 s; nothing while anything transmits
 * or the radio is off. FB only while split is on. */
static void rs_poll(double t) {
    if (cat_fd < 0 || tx_busy() || !radio_on(t)) return;
    double want = rig_active(t) || nlisten ? 2.0 : 5.0;
#define RS_ASK(tt, qq, cmd, every) if (t - (tt) >= (every) && t - (qq) >= (every)) { (qq) = t; own_query(cmd); }
    RS_ASK(rs.t_fa, rs.q_fa, "FA;", want);
    RS_ASK(rs.t_md, rs.q_md, "MD0;", want);
    RS_ASK(rs.t_pc, rs.q_pc, "PC;", want);
    RS_ASK(rs.t_ft, rs.q_ft, "FT;", 3 * want);
    if (rs.ft == '1') RS_ASK(rs.t_fb, rs.q_fb, "FB;", want);
#undef RS_ASK
    if ((panel_open(t) || hass_open(t)) && t - radio_tx_q >= 1.0) { radio_tx_q = t; own_query(is_ft710() ? "RI0;" : "TX;"); }
}

/* ---- status file and control FIFO (for the LuCI page) ---------------------- */
static void json_str(FILE *f, const char *s) {
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') fprintf(f, "\\%c", *s);
        else if ((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s);
        else fputc(*s, f);
    }
    fputc('"', f);
}

static void write_status(double t, double started) {
    static double last_t; static unsigned long last_audio, last_scope;
    if (!opt.status_file[0]) return;
    double dt = last_t > 0 ? t - last_t : 0;
    double audio_fps = dt > 0 ? (st.audio_out - last_audio) / dt : 0;
    double scope_fps = dt > 0 ? (st.scope_out - last_scope) / dt : 0;
    last_t = t; last_audio = st.audio_out; last_scope = st.scope_out;
    char tmp[PATH_MAX]; snprintf(tmp, sizeof tmp, "%s.tmp", opt.status_file);
    FILE *f = fopen(tmp, "w"); if (!f) return;
    fprintf(f, "{\"uptime\":%.0f,\"allow_tx\":%s,\"band_plan\":", t - started, opt.allow_tx ? "true" : "false");
    json_str(f, opt.band_plan);
    fprintf(f, ",\"power_cap\":"); json_str(f, caps_text); fprintf(f, ",\"power_cap_ok\":%s,\"power_cap_paused_s\":%.0f", caps_bad ? "false" : "true", caps_paused_until > t ? caps_paused_until - t : 0);
    fprintf(f, ",\"swr_max\":%.2f,\"client\":", opt.swr_max);
    json_str(f, client_on ? inet_ntoa(client_ip) : "");
    fputs(",\"client_mac\":", f); json_str(f, client_on ? client_mac : "");
    fputs(",\"client_name\":", f); json_str(f, client_on ? client_name : "");
    fputs(",\"client_prog\":", f); json_str(f, client_on ? client_prog : "");
    fprintf(f, ",\"session_s\":%.0f,\"keyed\":", client_on ? t - session_start : 0);
    json_str(f, keyed_at > 0 ? (wspr_state >= W_TX ? "wspr" : "ptt") : t < cw_watch_until ? "cw" : tune_at > 0 ? "tune"
             : radio_tx && t - radio_tx_t < RADIO_TX_FRESH && radio_on(t) ? "radio" : "");
    fputs(",\"tune_last\":", f); json_str(f, tune_last);
    {   /* on: codec there or the radio said PS1; off: no codec and PS0; or no answer */
        int codec = codec_present();
        int answered = ps_answer_t > 0 && t - ps_answer_t < 10;
        const char *power = cat_fd < 0 ? "unknown" : codec ? "on" : (answered && ps_state == '1') ? "on" : "off";
        fprintf(f, ",\"power\":\"%s\"", power);
    }
    fprintf(f, ",\"keyed_s\":%.1f,\"serial\":%s,\"codec\":%s,\"rx_audio_fps\":%.1f,\"scope_fps\":%.1f,",
            keyed_at > 0 ? t - keyed_at : 0, cat_fd >= 0 ? "true" : "false", codec_present() ? "true" : "false",
            audio_fps, scope_fps);
    fprintf(f, "\"swr_last\":%.2f,\"swr_peak\":%.2f,\"swr_lockout_s\":%.0f,\"last_refusal\":",
            swr_last, swr_peak, swr_lockout_until > t ? swr_lockout_until - t : 0);
    json_str(f, last_refusal);
    fprintf(f, ",\"last_refusal_age_s\":%.0f,\"counters\":{\"cat_in\":%lu,\"cat_out\":%lu,\"audio_out\":%lu,"
            "\"tx_audio\":%lu,\"tx_dropped\":%lu,\"blocked\":%lu,\"scope_out\":%lu,\"swr_trips\":%lu,\"stuck\":%lu,"
            "\"scope_skips\":%lu,\"scope_resyncs\":%lu}}\n",
            last_refusal_t > 0 ? t - last_refusal_t : -1, st.cat_in, st.cat_out, st.audio_out, st.tx_audio,
            st.tx_dropped, st.blocked, st.scope_out, st.swr_trips, st.stuck, st.scope_skips, st.scope_resyncs);
    fseek(f, -2, SEEK_CUR);                          /* reopen the object */
    fprintf(f, ",\"freq\":%ld,\"mode\":\"%c\",\"pc_w\":%d,\"split\":%s,\"rigctld_port\":%d,\"rigctld_from\":",
            rs.fa, rs.md, rs.pc, rs.ft == '1' ? "true" : "false", rig_lfd >= 0 ? rig_port : 0);
    json_str(f, rig_active(t) ? rig_ip : "");
    rx_status(f);
    fprintf(f, ",\"listen_port\":%d,\"listeners\":%d,\"idle_off_min\":%g,"
            "\"switched_on_here\":%s,\"idle_off_s\":%.0f",
            lis_lfd >= 0 ? opt.listen_port : 0, nlisten, opt.idle_off,
            remote_on ? "true" : "false",
            opt.idle_off > 0 && remote_on ? fmax(0, opt.idle_off * 60 - (t - idle_since)) : -1);
    {
        double w = wall(), slot = (floor(w / 120) + 1) * 120;
        fprintf(f, ",\"wspr\":{\"enabled\":%s,\"state\":", wspr_enabled() ? "true" : "false");
        json_str(f, W_NAME[wspr_state]);
        double next_tx = slot;                       /* next slot of the series */
        while (wspr_left > 0 && next_tx < wspr_not_before - 1) next_tx += 120;
        fprintf(f, ",\"freq\":%ld,\"next_slot_s\":%.0f,\"share\":%d,\"left\":%d,\"every\":%d,\"next_tx_s\":%.0f,"
                "\"elapsed_s\":%.0f,\"count\":%d,\"dbm\":%d,\"call\":",
                wspr_state != W_IDLE ? wspr_freq
                : wspr_left > 0 ? (wspr_series_freqs[0] ? wspr_pick_from(wspr_series_freqs, wspr_series_idx) : wspr_pick(wspr_series_idx))
                : wspr_pick(wspr_band), slot - w, opt.wspr_share,
                wspr_left, wspr_every, wspr_left > 0 ? next_tx - w : -1,
                wspr_state >= W_TX ? t - wspr_t0 : 0, wspr_count, wspr_dbm_sent);
        json_str(f, opt.wspr_call);
        fputs(",\"schedule\":{\"times\":\"", f);
        for (int i = 0; i < nsched; i++) fprintf(f, "%s%02d:%02d", i ? "," : "", sched_min[i] / 60, sched_min[i] % 60);
        {
            double T = nsched ? (sched_T > 0 ? sched_T : sched_next(w)) : 0;
            fprintf(f, "\",\"freqs\":\"%s\",\"power\":%s,\"next_s\":%.0f,\"armed\":%s,\"radio_switched_on\":%s}",
                    opt.wspr_sched_freqs[0] ? opt.wspr_sched_freqs : opt.wspr_freqs, sched_power ? "true" : "false", nsched ? T - w : -1, sched_armed ? "true" : "false", sched_powered ? "true" : "false");
        }
        fprintf(f, ",\"series_off\":%s", wspr_series_off ? "true" : "false");
        fputs(",\"series_freqs\":", f);
        json_str(f, wspr_left > 0 ? (wspr_series_freqs[0] ? wspr_series_freqs : opt.wspr_freqs) : "");
        fputs(",\"last\":", f);
        json_str(f, wspr_last);
        fputs("}}\n", f);
    }
    fclose(f);
    rename(tmp, opt.status_file);
}

static double power_on_second_at;       /* PS1; is sent twice, ~300 ms apart, as Yaesu's software does */
/* The control file is a plain file, not a FIFO: rpcd (LuCI's file.write) calls
 * fsync after writing, which fails on a FIFO and made every click report an
 * error although the command arrived. The server reads and empties it. */
static void ctl_open(void) {
    if (!opt.ctl_fifo[0]) return;
    struct stat sb;
    if (lstat(opt.ctl_fifo, &sb) == 0 && !S_ISREG(sb.st_mode)) unlink(opt.ctl_fifo);
    int fd = open(opt.ctl_fifo, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) LOG("control file %s: %s", opt.ctl_fifo, strerror(errno));
    else close(fd);
}

/* Only these commands exist: the page cannot send arbitrary CAT. */
static void on_ctl_readable(void) {
    char b[256];
    struct stat sb;
    if (!opt.ctl_fifo[0] || stat(opt.ctl_fifo, &sb) || sb.st_size == 0) return;
    int fd = open(opt.ctl_fifo, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, b, sizeof b - 1);
    if (ftruncate(fd, 0)) { /* nothing to do: the next read sees it again */ }
    close(fd);
    if (n <= 0) return;
    b[n] = 0;
    for (char *line = strtok(b, "\n"); line; line = strtok(NULL, "\n")) {
        if (!strcmp(line, "power on")) {
            LOG("control: radio power on (PS1;)");
            cat_write("PS1;");
            power_on_second_at = now() + 0.3;
            note_power_on("the control page");
        } else if (!strcmp(line, "power off")) {
            if (keyed_at > 0) unkey("power off requested");
            power_on_second_at = 0;                     /* a pending second PS1; must not switch it back on */
            LOG("control: radio power off (PS0;)");
            cat_write("PS0;");
        } else if (!strncmp(line, "tune ", 5) || !strncmp(line, "mode ", 5)) {
            /* the Listen card: receive frequency (VFO A, Hz) and mode; never under a transmission */
            static const struct { const char *name; char md; } MODES[] = {
                { "LSB", '1' }, { "USB", '2' }, { "CW-U", '3' }, { "FM", '4' }, { "AM", '5' }, { "RTTY-L", '6' },
                { "CW-L", '7' }, { "DATA-L", '8' }, { "RTTY-U", '9' }, { "DATA-U", 'C' },
            };
            char b[24] = "";
            if (line[0] == 't') {
                char *e; long hz = strtol(line + 5, &e, 10);
                if (*e || hz < 30000 || hz > 75000000) LOG("control: tune HZ, 30000..75000000");
                else { snprintf(b, sizeof b, "FA%09ld;", hz); rs.fa = hz; }
            } else {
                for (size_t k = 0; k < sizeof MODES / sizeof MODES[0]; k++)
                    if (!strcmp(line + 5, MODES[k].name)) { snprintf(b, sizeof b, "MD0%c;", MODES[k].md); rs.md = MODES[k].md; }
                if (!b[0]) LOG("control: mode LSB|USB|CW-U|CW-L|AM|FM|DATA-U|DATA-L|RTTY-L|RTTY-U");
            }
            if (b[0] && tx_busy()) note_refusal("control: %s refused while transmitting", line);
            else if (b[0]) { LOG("control: %s (%s)", line, b); cat_write(b); idle_since = now(); }
        } else if (!strncmp(line, "power ", 6) && isdigit((unsigned char)line[6])) {
            /* the Power card: the radio's power setting (PC), 5..100 W on the FT-710. Never
             * while anything transmits (the caps are checked against what goes out); a
             * setting above the band plan or a power cap is allowed here, keying then is not. */
            char *e; long w = strtol(line + 6, &e, 10);
            if (*e || w < 5 || w > 100) LOG("control: power W, 5..100");
            else if (tx_busy()) note_refusal("control: %s refused while transmitting", line);
            else if (cat_fd < 0 || !radio_on(now())) note_refusal("control: %s refused, the radio is off", line);
            else {
                char b[16]; snprintf(b, sizeof b, "PC%03ld;", w);
                LOG("control: power %ld W (%s)", w, b);
                cat_write(b);
                rs.pc = (int)w; rs.t_pc = now(); idle_since = now();
            }
        } else if (!strncmp(line, "band ", 5)) {
            /* band buttons: the radio's own band stack (BS), so it comes back on its last frequency
             * and mode there. Never while anything transmits; it keys nothing. */
            static const struct { const char *name; int bs; } BANDS[] = {
                { "160", 0 }, { "80", 1 }, { "60", 2 }, { "40", 3 }, { "30", 4 }, { "20", 5 },
                { "17", 6 }, { "15", 7 }, { "12", 8 }, { "10", 9 }, { "6", 10 },
            };
            int bs = -1;
            for (size_t k = 0; k < sizeof BANDS / sizeof BANDS[0]; k++) if (!strcmp(line + 5, BANDS[k].name)) bs = BANDS[k].bs;
            if (bs < 0) LOG("control: band 160|80|60|40|30|20|17|15|12|10|6");
            else if (tx_busy()) note_refusal("control: %s refused while transmitting", line);
            else if (cat_fd < 0 || !radio_on(now())) note_refusal("control: %s refused, the radio is off", line);
            else {
                char b[8]; snprintf(b, sizeof b, "BS%02d;", bs);
                LOG("control: band %s m (%s)", line + 5, b);
                cat_write(b);
                rs.t_fa = rs.q_fa = rs.t_md = rs.q_md = rs.t_pc = rs.q_pc = 0;   /* read them again at once */
                idle_since = now();
            }
        } else if (!strcmp(line, "panel")) {
            panel_seen = now();                     /* the page is open: keep the Receiver card fresh */
        } else if (!strcmp(line, "hass")) {
            hass_seen = now();                      /* the MQTT bridge is connected: keep them fresh, slowly */
        } else if (!strncmp(line, "rx ", 3) || !strncmp(line, "txc ", 4)) {
            /* the Receiver card (AF/RF gain, squelch, AMP, ATT, AGC, NB, DNR, DNF, notch, width,
             * IF shift, narrow, contour, APF) and the Transmit card (MIC gain, processor, monitor,
             * keyer speed; only with allow_tx). None keys the radio; not while anything transmits. */
            int txc = line[0] == 't';
            char name[12] = "", val[12] = "", cmd[32];
            const char *why = NULL;
            if (sscanf(line + (txc ? 4 : 3), "%11s %11s", name, val) != 2) why = txc ? "txc NAME VALUE" : "rx NAME VALUE";
            else if (tx_busy()) why = "refused while transmitting";
            else if (cat_fd < 0 || !radio_on(now())) why = "refused, the radio is off";
            else why = rx_set(txc, name, val, cmd, sizeof cmd);
            if (why) note_refusal("control: %s: %s", line, why);
            else { LOG("control: %s (%s)", line, cmd); cat_write(cmd); idle_since = now(); }
        } else if (!strcmp(line, "atu tune")) {
            /* the tuner on the dial frequency: AC003; on the FT-710 (it answers ?; to
             * AC002;), AC002; on the others, as Yaesu's software does */
            const char *c = is_ft710() ? "AC003;" : "AC002;";
            if (!opt.allow_tx) { st.blocked++; note_refusal("control: tune refused (receive only)"); snprintf(tune_last, sizeof tune_last, "refused: receive only"); }
            else if (tx_busy()) note_refusal("control: tune refused while transmitting");
            else if (!radio_on(now())) { note_refusal("control: tune refused, the radio is off"); snprintf(tune_last, sizeof tune_last, "refused: radio off"); }
            else { LOG("control: ATU tune requested (%s)", c); idle_since = now(); prekey_start(c); }
        } else if (!strcmp(line, "unkey")) {
            LOG("control: unkey requested");
            if (keyed_at > 0 || now() < cw_watch_until || tune_at > 0) unkey("unkey requested"); else cat_write("TX0;");
        } else if (!strcmp(line, "wspr next") || !strncmp(line, "wspr send ", 10)) {
            int n = 1, k = 1, bad = 0;
            char fl[256] = "", off[8] = "";
            if (line[5] == 's' && sscanf(line + 10, "%d %d %255s %7s", &n, &k, fl, off) < 1) n = 0;
            if (!strcmp(fl, "off")) { fl[0] = 0; snprintf(off, sizeof off, "off"); }   /* no frequencies, just "off" */
            if (off[0] && strcmp(off, "off")) bad = 1;
            for (const char *c = fl; *c; c++) if (!isdigit((unsigned char)*c) && *c != ',') bad = 1;
            if (fl[0] && !wspr_pick_from(fl, 0)) bad = 1;
            if (!wspr_enabled()) LOG("control: WSPR beacon not configured");
            else if (n < 1 || n > 60 || k < 1 || k > 15 || bad) LOG("control: wspr send N K [HZ,HZ...]: N 1..60, K 1..15, dial frequencies in Hz");
            else {
                wspr_left = n; wspr_every = k; wspr_series_idx = 0;
                snprintf(wspr_series_freqs, sizeof wspr_series_freqs, "%s", fl);
                if (fl[0]) LOG("control: WSPR series frequencies %s Hz, in turn from the first", fl);
                wspr_series_off = off[0] != 0;
                if (wspr_series_off) LOG("control: the radio is switched off when the series is over");
                wspr_not_before = wspr_state != W_IDLE ? wspr_slot + 120.0 * k : 0;
                LOG("control: WSPR beacon: %d transmission(s), one every %d min, from the next possible slot", n, 2 * k);
            }
        } else if (!strncmp(line, "cap pause ", 10)) {
            int m = atoi(line + 10);
            if (m < 1 || m > CAP_PAUSE_MAX_MIN) LOG("control: cap pause MIN: 1..%d minutes", CAP_PAUSE_MAX_MIN);
            else if (!ncaps) LOG("control: cap pause: no power caps set");
            else if (caps_bad) note_refusal("control: cap pause refused: the power_cap setting is invalid, fix it first");
            else { caps_paused_until = now() + 60.0 * m; LOG("control: POWER CAPS PAUSED for %d min (%s)", m, caps_text); }
        } else if (!strcmp(line, "cap resume")) {
            if (caps_paused_until > 0) LOG("control: power caps active again (resumed by hand)");
            caps_paused_until = 0;
        } else if (!strcmp(line, "wspr cancel")) {
            LOG("control: WSPR beacon stopped");
            wspr_left = 0;
            if (wspr_series_off) LOG("WSPR series stopped by hand: the radio stays on");
            wspr_series_off = 0;
            wspr_end("stopped from the control page", 0);
        } else if (line[0]) LOG("control: unknown command ignored");
    }
}

/* ---- schedule ------------------------------------------------------------ */
static int parse_schedule(const char *list) {
    nsched = 0;
    for (const char *p = list; *p && nsched < 96; ) {
        int h, m, n = 0;
        if (sscanf(p, "%d:%d%n", &h, &m, &n) == 2 && h >= 0 && h < 24 && m >= 0 && m < 60) {
            if (m % 2) LOG("WSPR schedule: %02d:%02d ignored, WSPR slots start at even minutes", h, m);
            else sched_min[nsched++] = h * 60 + m;
            p += n;
        } else p++;
        while (*p == ',' || *p == ' ') p++;
    }
    return nsched;
}

/* First scheduled time (wall clock) at or after w, in local time. */
static double sched_next(double w) {
    time_t now = (time_t)w; struct tm tm; localtime_r(&now, &tm);
    double best = 0;
    for (int day = 0; day < 2; day++)
        for (int i = 0; i < nsched; i++) {
            struct tm c = tm;
            c.tm_mday += day; c.tm_hour = sched_min[i] / 60; c.tm_min = sched_min[i] % 60; c.tm_sec = 0; c.tm_isdst = -1;
            double T = (double)mktime(&c);
            if (T >= w && (best == 0 || T < best)) best = T;
        }
    return best;
}

static void sched_tick(void) {
    if (!nsched || !wspr_enabled()) return;
    double w = wall();
    if (sched_T == 0) sched_T = sched_next(w);
    if (!sched_armed && w >= sched_T - 90 && w < sched_T - 6.5) {   /* the beacon decides at T-6 */
        sched_armed = 1;
        char hm[8]; time_t ts = (time_t)sched_T; struct tm tm; localtime_r(&ts, &tm); strftime(hm, sizeof hm, "%H:%M", &tm);
        if (client_on) { LOG("WSPR schedule %s: skipped, a client is connected", hm); return; }
        if (wspr_left > 0 || wspr_state != W_IDLE) { LOG("WSPR schedule %s: skipped, a series is running", hm); return; }
        if (sched_power && cat_fd >= 0 && !codec_present()) {
            LOG("WSPR schedule %s: radio off, switching it on (PS1;)", hm);
            cat_write("PS1;");
            power_on_second_at = now() + 0.3;
            note_power_on("the schedule");
            sched_powered = 1;
        }
        wspr_left = 1; wspr_every = 1; wspr_not_before = sched_T;
        /* the schedule's own bands (else --wspr-freqs) in turn, one per scheduled time */
        snprintf(wspr_series_freqs, sizeof wspr_series_freqs, "%s", opt.wspr_sched_freqs);
        wspr_series_idx = sched_count++;
        LOG("WSPR schedule %s: transmission queued on %.4f MHz", hm,
            (wspr_series_freqs[0] ? wspr_pick_from(wspr_series_freqs, wspr_series_idx) : wspr_pick(wspr_series_idx)) / 1e6);
    } else if (!sched_armed && w >= sched_T - 6.5) {
        sched_T = sched_next(w + 1);                    /* came up too late for this one */
    }
    /* after the slot: once the beacon is idle again, switch off what the schedule switched on */
    if (sched_armed && w > sched_T + 2 && wspr_state == W_IDLE) {
        if (wspr_left > 0 && wspr_not_before == sched_T) wspr_left = 0;   /* never went out */
        if (sched_powered) {
            if (client_on) LOG("WSPR schedule: radio stays on, a client is connected");
            else if (keyed_at > 0) LOG("WSPR schedule: radio stays on, it is keyed");
            else { LOG("WSPR schedule: switching the radio off again (PS0;)"); power_on_second_at = 0; cat_write("PS0;"); }
        }
        sched_powered = 0; sched_armed = 0;
        sched_T = sched_next(w + 1);
    }
    if (client_on) sched_powered = 0;                   /* someone uses the radio: never switch it off */
}

/* ---- settings that change without a restart ------------------------------- */
/* --config FILE: key=value lines (written by the init script from UCI). The file
 * is read at start and again whenever it changes, so saving the beacon, schedule
 * or station settings keeps the client session, a running series and the
 * schedule's state. Everything else stays a command-line option (restart). */
static struct {
    char call[16], locator[16], freqs[256], schedule[700], sched_freqs[256], band_plan[8], power_cap[200];
    struct timespec mtime; off_t size;
} cf;

/* Validates the beacon (a bad setting switches the beacon off, not the server),
 * parses the schedule and logs the result. */
static void apply_settings(void) {
    if (wspr_enabled()) {
        uint8_t sym[WSPR_SYMBOLS];
        const char *why = wspr_encode(opt.wspr_call, opt.wspr_locator, wspr_dbm(opt.wspr_power), sym);
        if (!why && !wspr_pick(0)) why = "no beacon frequency";
        if (!why && (opt.wspr_power < 1 || opt.wspr_power > 100)) why = "beacon power must be 1..100 W";
        if (!why && (opt.wspr_share < 0 || opt.wspr_share > 100)) why = "share must be 0..100 %";
        if (why) {
            LOG("WSPR beacon OFF: %s", why);
            snprintf(wspr_last, sizeof wspr_last, "beacon off: %s", why);
            opt.wspr_call = "";
        }
    }
    nsched = 0;
    if (wspr_enabled() && opt.wspr_schedule[0] && parse_schedule(opt.wspr_schedule)) {
        if (!sched_armed) sched_T = 0;                  /* a slot already being prepared keeps its time */
        char first[8]; time_t ts = (time_t)sched_next(wall()); struct tm tm; localtime_r(&ts, &tm); strftime(first, sizeof first, "%H:%M", &tm);
        LOG("WSPR schedule: %d time(s) a day, next %s, dial %s Hz%s", nsched, first,
            opt.wspr_sched_freqs[0] ? opt.wspr_sched_freqs : opt.wspr_freqs, sched_power ? ", radio switched on before and off after" : "");
    } else sched_T = 0;
    if (wspr_enabled())
        LOG("WSPR beacon: %s %.4s, %d W (%d dBm), %d %% of the slots, dial %s Hz, only while no client is connected",
            opt.wspr_call, opt.wspr_locator, opt.wspr_power, wspr_dbm(opt.wspr_power), opt.wspr_share, opt.wspr_freqs);
}

static void read_config_file(void) {
    FILE *f = fopen(opt.config_file, "r");
    if (!f) { LOG("settings file %s: %s", opt.config_file, strerror(errno)); return; }
    struct stat sb; if (fstat(fileno(f), &sb) == 0) { cf.mtime = sb.st_mtim; cf.size = sb.st_size; }
    char line[800];
    cf.call[0] = cf.locator[0] = cf.freqs[0] = cf.schedule[0] = cf.sched_freqs[0] = 0;
    snprintf(cf.band_plan, sizeof cf.band_plan, "de-a");
    cf.power_cap[0] = 0;
    int allow = 0, sched_pw = 0, seen_names = 0;
    double idle = 0;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '='); if (!v) continue;
        *v++ = 0;
        if (!strcmp(line, "allow_tx")) allow = atoi(v) == 1;
        else if (!strcmp(line, "swr_max")) opt.swr_max = atof(v);
        else if (!strcmp(line, "max_tx")) opt.max_tx = atof(v);
        else if (!strcmp(line, "idle_off")) idle = atof(v);
        else if (!strcmp(line, "band_plan") && plan_known(v)) snprintf(cf.band_plan, sizeof cf.band_plan, "%s", v);
        else if (!strcmp(line, "power_cap")) snprintf(cf.power_cap, sizeof cf.power_cap, "%s", v);
        else if (!strcmp(line, "wspr_call")) snprintf(cf.call, sizeof cf.call, "%s", v);
        else if (!strcmp(line, "wspr_locator")) snprintf(cf.locator, sizeof cf.locator, "%s", v);
        else if (!strcmp(line, "wspr_freqs")) snprintf(cf.freqs, sizeof cf.freqs, "%s", v);
        else if (!strcmp(line, "wspr_power")) opt.wspr_power = atoi(v);
        else if (!strcmp(line, "wspr_share")) opt.wspr_share = atoi(v);
        else if (!strcmp(line, "wspr_schedule")) snprintf(cf.schedule, sizeof cf.schedule, "%s", v);
        else if (!strcmp(line, "wspr_schedule_freqs")) snprintf(cf.sched_freqs, sizeof cf.sched_freqs, "%s", v);
        else if (!strcmp(line, "wspr_schedule_power")) sched_pw = atoi(v) == 1;
        else if (!strcmp(line, "client_names")) { snprintf(client_names, sizeof client_names, "%s", v); seen_names = 1; }
    }
    fclose(f);
    if (opt.allow_tx && !allow && (keyed_at > 0 || now() < cw_watch_until)) unkey("transmitting no longer allowed");
    opt.allow_tx = allow;
    opt.band_plan = cf.band_plan;
    set_power_caps(cf.power_cap);
    opt.wspr_call = cf.call; opt.wspr_locator = cf.locator; opt.wspr_freqs = cf.freqs;
    opt.wspr_schedule = cf.schedule; opt.wspr_sched_freqs = cf.sched_freqs; sched_power = sched_pw;
    if (opt.max_tx < 10) opt.max_tx = 10;
    opt.idle_off = idle >= 0 && idle <= 1440 ? idle : 0;
    if (!seen_names) client_names[0] = 0;
    if (client_on && client_mac[0]) client_identify();          /* a name given meanwhile shows at once */
}

/* Called every second: re-read the settings file when it changed. */
static void config_check(void) {
    if (!opt.config_file[0]) return;
    struct stat sb;
    if (stat(opt.config_file, &sb)) return;
    if (sb.st_mtim.tv_sec == cf.mtime.tv_sec && sb.st_mtim.tv_nsec == cf.mtime.tv_nsec && sb.st_size == cf.size) return;
    LOG("settings changed: reloading %s (no restart)", opt.config_file);
    read_config_file();
    if (!wspr_enabled() && wspr_state != W_IDLE) wspr_end("beacon switched off", 0);
    apply_settings();
    if (!wspr_enabled() || !opt.allow_tx) wspr_left = 0;
    if (wspr_state != W_IDLE && !opt.allow_tx) wspr_end("transmitting no longer allowed", 0);
    LOG("settings: %s, SWR limit %.1f, longest PTT %.0f s, band plan %s, idle switch-off %s", opt.allow_tx ? "TX ALLOWED" : "receive only",
        opt.swr_max, opt.max_tx, opt.band_plan, opt.idle_off > 0 ? "on" : "off");
}

/* ---- main ---------------------------------------------------------------- */
static void usage(void) {
    fprintf(stderr,
        "usage: mango-remote [--bind ADDR] [--base-port N] [--credentials FILE] [--allow-tx]\n"
        "               [--cat DEV|auto] [--ptt-port DEV|auto] [--baud N] [--max-tx S] [--idle-timeout S] [--idle-timeout-tx S]\n"
        "               [--rec-cmd CMD] [--play-cmd CMD] [--mixer-cmd CMD] [--alsa-card NAME]\n"
        "               [--tx-prebuffer-ms N] [--scope-div N (SPI 24 MHz >> N, 1..9)] [--swr-max R (0 = off)] [--band-plan de-a|us-e|us-a|us-g|us-t|none]\n"
        "               [--status-file PATH] [--ctl FIFO] [--radio ft710|ftdx10|ftdx101]\n"
        "               [--wspr-call CALL --wspr-locator LOC --wspr-freqs HZ[,HZ...] [--wspr-power W]\n"
        "                [--wspr-share PCT] [--wspr-level 0..1] [--wspr-time-file PATH|\"\"]\n"
        "                [--wspr-schedule HH:MM,... [--wspr-schedule-freqs HZ,...] [--wspr-schedule-power]]]\n"
        "               [--config FILE (key=value: allow_tx swr_max max_tx band_plan power_cap idle_off wspr_*; re-read on change)]\n"
        "               [--power-cap Hz-Hz:W[,Hz-Hz:W...] (the station's own power limits, e.g. 28000000-29700000:5)]\n"
        "               [--listen-port N (receive audio for the page, 0 = off)] [--audio-twice]\n"
        "               [--listen-auth CMD (%%s = session; \"\" = no check)]\n"
        "               [--rigctld-port N (Hamlib rigctld protocol for logging programs, never keys; 0 = off)]\n"
        "               [--no-scope] [-v]\n");
    exit(2);
}

static void load_credentials(void) {
    char b[256];
    if (read_file(opt.credentials, b, sizeof b) < 0) { fprintf(stderr, "mango-remote: cannot read %s: %s\n", opt.credentials, strerror(errno)); exit(1); }
    char *l1 = strtok(b, "\r\n"), *l2 = strtok(NULL, "\r\n");
    if (!l1 || !l2) { fprintf(stderr, "mango-remote: %s needs user on line 1, password on line 2\n", opt.credentials); exit(1); }
    snprintf(user_ok, sizeof user_ok, "%s", l1); snprintf(pass_ok, sizeof pass_ok, "%s", l2);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define ARG(name) (!strcmp(a, name) && i + 1 < argc)
        if (ARG("--bind")) opt.bind = argv[++i];
        else if (ARG("--base-port")) opt.base_port = atoi(argv[++i]);
        else if (ARG("--credentials")) opt.credentials = argv[++i];
        else if (ARG("--cat")) opt.cat = argv[++i];
        else if (ARG("--ptt-port")) opt.ptt_port = argv[++i];
        else if (ARG("--baud")) opt.baud = atoi(argv[++i]);
        else if (ARG("--max-tx")) opt.max_tx = atof(argv[++i]);
        else if (ARG("--idle-timeout")) opt.idle_timeout = atof(argv[++i]);
        else if (ARG("--idle-timeout-tx")) opt.idle_timeout_tx = atof(argv[++i]);
        else if (!strcmp(a, "--audio-twice")) opt.audio_twice = 1;
        else if (ARG("--rec-cmd")) opt.rec_cmd = argv[++i];
        else if (ARG("--play-cmd")) opt.play_cmd = argv[++i];
        else if (ARG("--mixer-cmd")) opt.mixer_cmd = argv[++i];
        else if (ARG("--alsa-card")) opt.alsa_card = argv[++i];
        else if (ARG("--tx-prebuffer-ms")) opt.prebuffer_ms = atoi(argv[++i]);
        else if (ARG("--scope-div")) opt.scope_div = atoi(argv[++i]);   /* SPI clock = 24 MHz >> N */
        else if (ARG("--swr-max")) opt.swr_max = atof(argv[++i]);      /* 0 = SWR guard off */
        else if (ARG("--radio")) opt.radio = argv[++i];                /* ft710 | ftdx10 | ftdx101 */
        else if (ARG("--band-plan")) opt.band_plan = argv[++i];        /* de-a | us-e | us-a | us-g | us-t | none */
        else if (ARG("--power-cap")) set_power_caps(argv[++i]);       /* Hz-Hz:W[,...], e.g. 28000000-29700000:5 */
        else if (ARG("--status-file")) opt.status_file = argv[++i];    /* JSON, rewritten every second; "" = off */
        else if (ARG("--ctl")) opt.ctl_fifo = argv[++i];               /* file: power on|power off|unkey; "" = off */
        else if (ARG("--wspr-call")) opt.wspr_call = argv[++i];
        else if (ARG("--wspr-locator")) opt.wspr_locator = argv[++i];
        else if (ARG("--wspr-freqs")) opt.wspr_freqs = argv[++i];        /* dial frequencies, Hz */
        else if (ARG("--wspr-power")) opt.wspr_power = atoi(argv[++i]);  /* watts, sets PC */
        else if (ARG("--wspr-share")) opt.wspr_share = atoi(argv[++i]);  /* % of the slots */
        else if (ARG("--wspr-level")) opt.wspr_level = atof(argv[++i]);  /* audio amplitude */
        else if (ARG("--wspr-time-file")) opt.wspr_time_file = argv[++i];/* NTP sync marker; "" = no check */
        else if (ARG("--wspr-schedule")) opt.wspr_schedule = argv[++i];  /* HH:MM,... local time, even minutes */
        else if (!strcmp(a, "--wspr-schedule-power")) sched_power = 1;   /* radio on before, off after */
        else if (ARG("--wspr-schedule-freqs")) opt.wspr_sched_freqs = argv[++i]; /* the schedule's own bands */
        else if (ARG("--config")) opt.config_file = argv[++i];           /* key=value, re-read when it changes */
        else if (ARG("--listen-port")) opt.listen_port = atoi(argv[++i]);
        else if (ARG("--listen-auth")) opt.listen_auth = argv[++i];
        else if (ARG("--rigctld-port")) opt.rigctld_port = atoi(argv[++i]);
        else if (!strcmp(a, "--allow-tx")) opt.allow_tx = 1;
        else if (!strcmp(a, "--no-scope")) opt.no_scope = 1;
        else if (!strcmp(a, "-v")) opt.verbose = 1;
        else usage();
    }
    gtable_init();
    if (!plan_known(opt.band_plan)) { fprintf(stderr, "mango-remote: unknown band plan %s\n", opt.band_plan); exit(1); }
    load_credentials();
    if (opt.config_file[0]) read_config_file();
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL);

    for (int i = 0; i < NPORTS; i++) {
        socks[i] = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(opt.base_port + i)) };
        inet_pton(AF_INET, opt.bind, &a.sin_addr);
        if (socks[i] < 0 || bind(socks[i], (struct sockaddr *)&a, sizeof a)) {
            fprintf(stderr, "mango-remote: cannot bind %s:%d: %s\n", opt.bind, opt.base_port + i, strerror(errno));
            return 1;
        }
        /* scope frames and long CAT replies are IP fragments: without DF a router in
         * front of a tunnel with a smaller MTU splits them further instead of dropping them */
        int pmtu = IP_PMTUDISC_DONT;
        setsockopt(socks[i], IPPROTO_IP, IP_MTU_DISCOVER, &pmtu, sizeof pmtu);
    }
    baud_conf = opt.baud;
    LOG("listening on %s:%d-%d, CAT %s @ %d, PTT cat, %s", opt.bind, opt.base_port, opt.base_port + 3,
        opt.cat, opt.baud, opt.allow_tx ? "TX ALLOWED" : "receive only");
    apply_settings();
    lis_open_listener();
    rig_open_listener();

    double last_serial_try = 0, last_stats = now(), started = now(), last_status = 0, last_ctl = 0, bg_poll_t = 0;
    ctl_open();
    static uint8_t buf[17000];
    while (!g_stop) {
        double t = now();
        if (cat_fd < 0 && t - last_serial_try > 0.5) { last_serial_try = t; serial_ensure(); }

        struct pollfd pf[NPORTS + 4 + LISTEN_MAX + RIG_MAX]; int np = 0, cat_i = -1, rec_i = -1, lisl_i = -1, lis_i0, rigl_i = -1, rig_i0;
        for (int i = 0; i < NPORTS; i++) pf[np++] = (struct pollfd){ .fd = socks[i], .events = POLLIN };
        if (cat_fd >= 0) { cat_i = np; pf[np++] = (struct pollfd){ .fd = cat_fd, .events = POLLIN }; }
        if (rec_fd >= 0) { rec_i = np; pf[np++] = (struct pollfd){ .fd = rec_fd, .events = POLLIN }; }
        if (lis_lfd >= 0) { lisl_i = np; pf[np++] = (struct pollfd){ .fd = lis_lfd, .events = POLLIN }; }
        int nlis0 = nlis;
        lis_i0 = np; for (int i = 0; i < nlis0; i++) pf[np++] = (struct pollfd){ .fd = lis[i].fd, .events = POLLIN };
        if (rig_lfd >= 0) { rigl_i = np; pf[np++] = (struct pollfd){ .fd = rig_lfd, .events = POLLIN }; }
        int nrig0 = nrig;
        rig_i0 = np; for (int i = 0; i < nrig0; i++) pf[np++] = (struct pollfd){ .fd = rig[i].fd, .events = POLLIN };
        int r = poll(pf, (nfds_t)np, 100);
        if (r < 0 && errno != EINTR) { LOG("poll: %s", strerror(errno)); break; }
        if (r > 0) {
            for (int i = 0; i < NPORTS; i++) if (pf[i].revents & POLLIN) {
                struct sockaddr_in from; socklen_t fl = sizeof from;
                ssize_t n = recvfrom(socks[i], buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
                if (n > 0) on_packet(i, buf, (size_t)n, &from);
            }
            if (cat_i >= 0 && cat_fd >= 0 && (pf[cat_i].revents & (POLLIN | POLLERR | POLLHUP))) on_cat_readable();
            if (rec_i >= 0 && rec_fd >= 0 && (pf[rec_i].revents & (POLLIN | POLLHUP))) on_rec_readable();
            /* from the last down: closing one moves the last entry into its place */
            for (int i = nlis0 - 1; i >= 0; i--) if (i < nlis && pf[lis_i0 + i].fd == lis[i].fd && (pf[lis_i0 + i].revents & (POLLIN | POLLHUP | POLLERR))) lis_readable(i);
            if (lisl_i >= 0 && (pf[lisl_i].revents & POLLIN)) lis_accept();
            for (int i = nrig0 - 1; i >= 0; i--) if (i < nrig && pf[rig_i0 + i].fd == rig[i].fd && (pf[rig_i0 + i].revents & (POLLIN | POLLHUP | POLLERR))) rig_readable(i);
            if (rigl_i >= 0 && (pf[rigl_i].revents & POLLIN)) rig_accept();
        }

        t = now();
        if (pending_key[0] && t > pending_deadline) {
            st.blocked++;
            note_refusal("CAT %s refused: the radio did not answer all pre-key reads (have %#x of %#x)", pending_key, kc.have, H_ALL);
            if (is_tune(pending_key)) snprintf(tune_last, sizeof tune_last, "refused: the radio did not answer");
            if (pending_client) refuse_to_client();
            pending_key[0] = 0;
        }
        if (delayed_unkey[0] && t >= delayed_unkey_at) flush_delayed_unkey();
        if (power_on_second_at > 0 && t >= power_on_second_at) { cat_write("PS1;"); power_on_second_at = 0; }
        if (bi_forced_off && t >= bi_restore_at && cat_fd >= 0) {
            LOG("BK-IN back on (BI1;) 60 s after stopping a CW message");
            cat_write("BI1;");
            bi_forced_off = 0;
        }
        bin_resend_tick(t); open_wait_tick(t);
        if (t - last_status >= 1.0) { last_status = t; config_check(); idle_tick(t); lis_tick(t); baud_tick(t); rig_tick(t); write_status(t, started); }
        /* frequency, mode and power for the page and the rigctld port, and so that
         * front-panel tuning counts as use (idle switch-off) */
        if (t - bg_poll_t >= 0.5) { bg_poll_t = t; rs_poll(t); rx_poll(t); }
        if (client_on && !client_mac[0] && t - client_mac_try >= 1.0 && t - session_start < 20) client_identify();
        if (!client_on && cat_fd >= 0 && keyed_at <= 0 && !pending_key[0] && wspr_state == W_IDLE &&
            !delayed_unkey[0] && t - ps_query_t >= 3.0) { ps_query_t = t; own_query("PS;"); }
        if (t - last_ctl >= 0.2) { last_ctl = t; on_ctl_readable(); }
        if (stuck_from > 0 && t >= stuck_from && cat_fd >= 0 && !delayed_unkey[0] && t - stuck_last_poll >= 0.3) {
            stuck_last_poll = t;
            own_query("TX;");
        }
        if (t < trace_until && cat_fd >= 0 && !delayed_unkey[0] && t - trace_last_poll >= 0.3) {
            trace_last_poll = t;
            switch (trace_turn++ & 3) {
            case 0: own_query("RM5;"); break;
            case 1: if (!(stuck_from > 0 && t >= stuck_from)) own_query("TX;"); break;
            case 2: own_query("MX;"); break;
            case 3: own_query("VX;"); break;
            }
            int lvl = (int)floor(rx_level_db / 10) * 10;  /* 10 dB steps: muted (-80) vs. band noise */
            if (rec_pid > 0 && lvl != trace_lvl) {
                LOG("CW trace +%.1f s: RX audio %d dBFS", t - trace_start, lvl);
                trace_lvl = lvl;
            }
        }
        if (swr_watching(t) && cat_fd >= 0 && !delayed_unkey[0] && t - swr_last_poll >= 0.2) {
            swr_last_poll = t;
            own_query("RM6;");
        }
        if (ncaps && tx_hi > 0 && cat_fd >= 0 && (keyed_at > 0 || tune_at > 0 || t < cw_watch_until) && t - cap_poll_t >= 1.0) {
            cap_poll_t = t;
            own_query("PC;");
        }
        wspr_tick(t);
        tune_tick(t);
        sched_tick();
        if (caps_paused_until > 0 && t >= caps_paused_until) { caps_paused_until = 0; LOG("power caps active again (pause over)"); }
        if (keyed_at > 0 && wspr_state < W_TX && t - last_rx > 2.0) unkey("client silent for 2 s");
        /* client PTT: --max-tx; the beacon: one WSPR transmission and a margin */
        if (keyed_at > 0 && wspr_state < W_TX && t - keyed_at > opt.max_tx) unkey("longer than --max-tx");
        if (keyed_at > 0 && wspr_state >= W_TX && t - keyed_at > WSPR_SECONDS + 5) unkey("WSPR transmission longer than 116 s");
        if (play_pid && t - play_last > 1.0) stop_play();
        if (rec_pid == -1) rec_pid = 0;                  /* capture ended */
        if (!rec_pid && rec_fd < 0 && ((client_on && peer_ok[P_AUDIO]) || nlisten) && t - rec_started > 2.0) {
            if (codec_present()) {
                if (rec_started > 0) LOG("RX audio capture ended (USB reset?); restarting");
                codec_missing_logged = 0;
                start_audio();
            } else if (!codec_missing_logged) {
                LOG("radio audio codec not present (radio off?); RX audio resumes when it is back");
                codec_missing_logged = 1;
                rec_started = t;
            } else rec_started = t;
        }
        /* a silent client: 60 s as the unit, so a short WLAN gap does not end it; while
         * something transmits 10 s, so a client that died does not hold the key */
        if (client_on && t - last_rx > (tx_busy() ? opt.idle_timeout_tx : opt.idle_timeout)) end_session("client silent");
        if (client_on && t - last_stats > 30) {
            last_stats = t;
            LOG("stats cat_in=%lu cat_out=%lu audio_out=%lu tx_audio=%lu tx_dropped=%lu blocked=%lu scope_out=%lu swr_trips=%lu "
                "scope_skips=%lu scope_resyncs=%lu", st.cat_in, st.cat_out, st.audio_out, st.tx_audio, st.tx_dropped,
                st.blocked, st.scope_out, st.swr_trips, st.scope_skips, st.scope_resyncs);
        }
    }
    LOG("stopping: receive (TX0;)");
    if (cat_fd >= 0) cat_write("TX0;");
    if (wspr_state != W_IDLE) { keyed_at = 0; wspr_end("server stopped", 0); }
    end_session("server stopped");
    stop_audio(); stop_play();
    return 0;
}
