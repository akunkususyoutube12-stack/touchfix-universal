/*
 * tfbridge - TouchFix Universal v2.1
 *
 * Mengambil alih layar sentuh asli (EVIOCGRAB) lalu meneruskan semua sentuhan
 * lewat layar sentuh virtual (uinput) bernama "touchfix-ts". Di tengah jalan:
 *   - sentuhan yang PUTUS sesaat (chip lapor "jari diangkat" lalu muncul lagi
 *     di dekatnya) disambung jadi satu sentuhan utuh;
 *   - ghost touch (sentuhan super singkat tanpa gerak) bisa disaring;
 *   - usapan cepat (scroll/fling) dilepas hampir seketika supaya scroll tidak
 *     tertahan; tahan/geser lama (analog game) tetap dilindungi penuh;
 *   - opsional: sentuhan yang nyangkut lama dilepas paksa.
 * Berlaku untuk semua aplikasi.
 *
 * Proses:
 *   penjaga/supervisor (prioritas normal) - memantau detak bridge (watchdog),
 *     tombol darurat Vol+ & Vol- (tahan 3 detik), restart kalau crash.
 *   bridge (prioritas real-time rendah) - baca layar asli, tulis ke virtual.
 * Kalau bridge mati/crash, kernel otomatis melepas layar asli (fd ditutup),
 * jadi layar langsung kembali normal.
 *
 * Perintah: start [-f] [-z +HHMM] | stop | reload | live [detik] | status |
 *           stat | probe [-q] | version
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <linux/input.h>
#include <linux/uinput.h>

#define VERSION "v2.2"
#define VNAME "touchfix-ts"
#define MODID "touchfix_universal"

#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000
#endif
#ifndef EPOLLWAKEUP
#define EPOLLWAKEUP (1u << 29)
#endif
#ifndef BUS_VIRTUAL
#define BUS_VIRTUAL 0x06
#endif
#ifndef SYN_DROPPED
#define SYN_DROPPED 3
#endif
#ifndef ABS_MT_TOOL_Y
#define ABS_MT_TOOL_Y 0x3d
#endif
#ifndef UI_GET_SYSNAME
#define UI_GET_SYSNAME(len) _IOC(_IOC_READ, UINPUT_IOCTL_BASE, 44, len)
#endif
#ifndef EVIOCSCLOCKID
#define EVIOCSCLOCKID _IOW('E', 0xa0, int)
#endif
#ifndef INPUT_PROP_CNT
#define INPUT_PROP_CNT 0x20
#endif

/* struct input_event persis seperti yang dipakai kernel untuk proses ini
 * (64-bit: 24 byte, 32-bit/compat: 16 byte). */
struct kev {
    unsigned long sec, usec;
    uint16_t type, code;
    int32_t value;
};

_Static_assert(sizeof(struct kev) == 2 * sizeof(unsigned long) + 8, "struct kev harus sama dengan input_event kernel");

#define LB (8 * sizeof(unsigned long))
#define NL(n) (((n) + LB - 1) / LB)
static int tbit(const unsigned long *a, int b) { return (int)((a[b / LB] >> (b % LB)) & 1UL); }

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ================= jalur file ================= */
static char P_MOD[256], P_CFG[320], P_LOG[320], P_RUN[256], P_DEVCFG[256], P_DUMPSYS[256], P_PSY[256];

static void path_env(char *dst, size_t n, const char *env, const char *def)
{
    const char *e = getenv(env);
    snprintf(dst, n, "%s", (e && *e) ? e : def);
}

static void init_paths(void)
{
    const char *e = getenv("TOUCHFIX_MODDIR");
    char d[320];
    if (e && *e) {
        snprintf(P_MOD, sizeof P_MOD, "%s", e);
    } else {
        char exe[256];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            char *p = strrchr(exe, '/');
            if (p) {
                *p = 0;
                p = strrchr(exe, '/');
                if (p && !strcmp(p, "/bin")) {
                    *p = 0;
                    snprintf(P_MOD, sizeof P_MOD, "%s", exe);
                }
            }
        }
        if (!P_MOD[0]) snprintf(P_MOD, sizeof P_MOD, "/data/adb/modules/%s", MODID);
    }
    snprintf(d, sizeof d, "%s/config.txt", P_MOD);
    path_env(P_CFG, sizeof P_CFG, "TOUCHFIX_CFG", d);
    snprintf(d, sizeof d, "%s/log.txt", P_MOD);
    path_env(P_LOG, sizeof P_LOG, "TOUCHFIX_LOG", d);
    path_env(P_RUN, sizeof P_RUN, "TOUCHFIX_RUNDIR", "/dev/touchfix");
    path_env(P_DEVCFG, sizeof P_DEVCFG, "TOUCHFIX_DEVCFG_OUT", "/data/system/devices");
    path_env(P_DUMPSYS, sizeof P_DUMPSYS, "TOUCHFIX_DUMPSYS", "/system/bin/dumpsys");
    path_env(P_PSY, sizeof P_PSY, "TOUCHFIX_PSY", "/sys/class/power_supply");
}

static void runpath(char *dst, size_t n, const char *name) { snprintf(dst, n, "%s/%s", P_RUN, name); }

/* ================= log ================= */
static int g_logfd = -1, g_fg = 0, g_reopen = 0;
static long g_tz = 0;
static int64_t g_verbose_until = 0;

static long parse_tz(const char *s)
{
    if (!s || (s[0] != '+' && s[0] != '-') || strlen(s) < 5) return 0;
    int hh = (s[1] - '0') * 10 + (s[2] - '0'), mm = (s[3] - '0') * 10 + (s[4] - '0');
    long v = hh * 3600L + mm * 60L;
    return s[0] == '-' ? -v : v;
}

static void log_open(void)
{
    if (g_logfd >= 0) close(g_logfd);
    g_logfd = open(P_LOG, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static void log_rotate_if_big(long limit)
{
    struct stat st;
    if (stat(P_LOG, &st) == 0 && st.st_size > limit) {
        char old[340];
        snprintf(old, sizeof old, "%s.old", P_LOG);
        rename(P_LOG, old);
        log_open();
    }
}

static void log_open(void);
static void logm(const char *fmt, ...)
{
    char buf[700];
    if (g_reopen) log_open();
    time_t t = time(NULL) + g_tz;
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = snprintf(buf, sizeof buf, "%02d-%02d %02d:%02d:%02d ", tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof buf - (size_t)n - 1, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 2) n = (int)sizeof buf - 2;
    buf[n++] = '\n';
    if (g_logfd >= 0 && write(g_logfd, buf, (size_t)n) < 0) { /* abaikan */ }
    if (g_fg && write(2, buf, (size_t)n) < 0) { /* abaikan */ }
}

static char g_vbuf[8192];
static size_t g_vlen;
static int verbose(void);
static void vlog(const char *fmt, ...)
{
    if (!verbose() || g_vlen > sizeof g_vbuf - 300) return;
    time_t t = time(NULL) + g_tz;
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = snprintf(g_vbuf + g_vlen, sizeof g_vbuf - g_vlen, "%02d-%02d %02d:%02d:%02d ", tm.tm_mon + 1,
                     tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (n < 0) return;
    g_vlen += (size_t)n;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(g_vbuf + g_vlen, sizeof g_vbuf - g_vlen - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if ((size_t)n > sizeof g_vbuf - g_vlen - 2) n = (int)(sizeof g_vbuf - g_vlen - 2);
    g_vlen += (size_t)n;
    g_vbuf[g_vlen++] = '\n';
}
static void vlog_flush(void)
{
    if (g_vlen && g_logfd >= 0 && write(g_logfd, g_vbuf, g_vlen) < 0) { /* abaikan */ }
    if (g_vlen && g_fg && write(2, g_vbuf, g_vlen) < 0) { /* abaikan */ }
    g_vlen = 0;
}

/* ================= file kecil ================= */
static int read_file(const char *p, char *buf, size_t n)
{
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { buf[0] = 0; return -1; }
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r < 0) r = 0;
    buf[r] = 0;
    return (int)r;
}

static int write_atomic(const char *p, const char *data, size_t len)
{
    char tmp[520];
    snprintf(tmp, sizeof tmp, "%s.tmp%d", p, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    close(fd);
    if (rename(tmp, p) < 0) { unlink(tmp); return -1; }
    return 0;
}

static int kv(const char *buf, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    const char *p = buf;
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t i = 0;
            while (p[i] && p[i] != '\n' && i + 1 < n) { out[i] = p[i]; i++; }
            out[i] = 0;
            return 1;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    out[0] = 0;
    return 0;
}

static long kvl(const char *buf, const char *key)
{
    char v[32];
    return kv(buf, key, v, sizeof v) ? atol(v) : 0;
}

/* ================= pengaturan ================= */
typedef struct {
    int bridge, hold, tap, ghost, stuck, gms, flick; /* ghost: 0 mati, 1 nyala, 2 otomatis; gms: lama konfirmasi */
    int cas, casms; /* mode cas: filter lebih kuat selama charger terhubung */
    char dev[128];
} Cfg;
static Cfg g_cfg;

static void cfg_default(Cfg *c)
{
    memset(c, 0, sizeof *c);
    c->bridge = 1;
    c->hold = 80;
    c->tap = 20;
    c->ghost = 2;
    c->stuck = 0;
    c->gms = 12;
    c->flick = 1;
    c->cas = 1;
    c->casms = 30;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    if (*s == '"' && e > s + 1 && e[-1] == '"') { e[-1] = 0; s++; }
    return s;
}

static void cfg_load(Cfg *c)
{
    cfg_default(c);
    FILE *f = fopen(P_CFG, "re");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *p = trim(line);
        if (!*p || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = trim(p), *v = trim(eq + 1);
        if (!strcmp(k, "BRIDGE")) c->bridge = atoi(v) ? 1 : 0;
        else if (!strcmp(k, "HOLD")) c->hold = clampi(atoi(v), 0, 300);
        else if (!strcmp(k, "TAP")) c->tap = clampi(atoi(v), 0, 80);
        else if (!strcmp(k, "GHOST"))
            c->ghost = (!strcmp(v, "on") || !strcmp(v, "1")) ? 1 : (!strcmp(v, "off") || !strcmp(v, "0")) ? 0 : 2;
        else if (!strcmp(k, "GHOSTMS")) c->gms = clampi(atoi(v), 5, 60);
        else if (!strcmp(k, "FLICK")) c->flick = (!strcmp(v, "off") || !strcmp(v, "0")) ? 0 : 1;
        else if (!strcmp(k, "CAS")) c->cas = (!strcmp(v, "off") || !strcmp(v, "0")) ? 0 : 1;
        else if (!strcmp(k, "CASMS")) c->casms = clampi(atoi(v), 10, 80);
        else if (!strcmp(k, "STUCK")) {
            int s = atoi(v);
            c->stuck = s <= 0 ? 0 : clampi(s, 2, 3600);
        } else if (!strcmp(k, "DEV")) snprintf(c->dev, sizeof c->dev, "%s", v);
    }
    fclose(f);
}

static int cfg_set(const char *key, const char *val)
{
    char buf[4096], out[4400];
    if (read_file(P_CFG, buf, sizeof buf) < 0) buf[0] = 0;
    size_t kl = strlen(key), o = 0;
    int done = 0;
    const char *p = buf;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        if (!done && ll > kl && !strncmp(p, key, kl) && p[kl] == '=') {
            int w = snprintf(out + o, sizeof out - o, "%s=%s\n", key, val);
            if (w > 0) o += (size_t)w;
            done = 1;
        } else if (o + ll + 2 < sizeof out) {
            memcpy(out + o, p, ll);
            o += ll;
            out[o++] = '\n';
        }
        p += ll;
        if (*p == '\n') p++;
        if (o >= sizeof out - 1) { o = sizeof out - 1; break; }
    }
    if (!done && o + kl + strlen(val) + 3 < sizeof out) {
        int w = snprintf(out + o, sizeof out - o, "%s=%s\n", key, val);
        if (w > 0) o += (size_t)w;
    }
    return write_atomic(P_CFG, out, o);
}

static const char *ghost_name(int g) { return g == 1 ? "on" : g == 0 ? "off" : "auto"; }

/* ================= perangkat input ================= */
typedef struct {
    char path[256];
    char name[128];
    struct input_id id;
    unsigned long ev[NL(EV_CNT)], key[NL(KEY_CNT)], abs[NL(ABS_CNT)], prop[NL(INPUT_PROP_CNT)];
    struct input_absinfo ai[ABS_CNT];
    int nslots;
} Dev;

#ifdef TFTEST
/* ---- lapisan palsu untuk pengujian di PC: FIFO menggantikan /dev/input ---- */
#ifndef _IOC_NR
#define _IOC_NR(nr) (((nr) >> 0) & 0xff)
#define _IOC_TYPE(nr) (((nr) >> 8) & 0xff)
#define _IOC_SIZE(nr) (((nr) >> 16) & 0x3fff)
#define _IOC_DIR(nr) (((nr) >> 30) & 0x3)
#endif
#ifndef _IOC_READ
#define _IOC_READ 2U
#endif
static int fk_fd[16], fk_kind[16], fk_n;
static FILE *fk_out;
static int fk_out_open(void)
{
    if (!fk_out) {
        const char *p = getenv("TF_FAKE_OUT");
        if (p) {
            fk_out = fopen(p, "ae");
            if (fk_out) setvbuf(fk_out, NULL, _IOLBF, 0);
        }
    }
    return fk_out != NULL;
}
static void fk_reg(int fd, int kind)
{
    for (int i = 0; i < 16; i++)
        if (fk_kind[i] == 0) { fk_fd[i] = fd; fk_kind[i] = kind; if (i >= fk_n) fk_n = i + 1; return; }
}
static int fk_kindof(int fd)
{
    for (int i = 0; i < fk_n; i++) if (fk_kind[i] && fk_fd[i] == fd) return fk_kind[i];
    return 0;
}
static void fk_unreg(int fd)
{
    for (int i = 0; i < fk_n; i++) if (fk_kind[i] && fk_fd[i] == fd) fk_kind[i] = 0;
}
static void setb(unsigned long *a, int b) { a[b / LB] |= 1UL << (b % LB); }
static void fk_desc(int kind, Dev *d)
{
    memset(d, 0, sizeof *d);
    if (kind == 1) {
        snprintf(d->name, sizeof d->name, "%s", getenv("TF_FAKE_NAME") ? getenv("TF_FAKE_NAME") : "fts_ts");
        d->id.bustype = BUS_I2C;
        setb(d->ev, EV_SYN); setb(d->ev, EV_KEY); setb(d->ev, EV_ABS);
        setb(d->key, BTN_TOUCH); setb(d->key, KEY_WAKEUP); setb(d->key, KEY_UP);
        setb(d->prop, INPUT_PROP_DIRECT);
        static const int ax[][3] = {{ABS_MT_SLOT, 0, 9}, {ABS_MT_TRACKING_ID, 0, 15},
                                    {ABS_MT_POSITION_X, 0, 1079}, {ABS_MT_POSITION_Y, 0, 2399},
                                    {ABS_MT_TOUCH_MAJOR, 0, 255}, {ABS_MT_PRESSURE, 0, 255}};
        for (unsigned i = 0; i < sizeof ax / sizeof ax[0]; i++) {
            setb(d->abs, ax[i][0]);
            d->ai[ax[i][0]].minimum = ax[i][1];
            d->ai[ax[i][0]].maximum = ax[i][2];
        }
    } else if (kind == 2) {
        snprintf(d->name, sizeof d->name, "gpio-keys");
        d->id.bustype = BUS_HOST;
        setb(d->ev, EV_SYN); setb(d->ev, EV_KEY);
        setb(d->key, KEY_VOLUMEDOWN); setb(d->key, KEY_VOLUMEUP); setb(d->key, KEY_POWER);
    }
}
static int fake_ioctl(int fd, unsigned long req, void *arg)
{
    int kind = fk_kindof(fd);
    if (kind == 3) {
        if (req == UI_DEV_CREATE) { if (fk_out_open()) fprintf(fk_out, "CREATE %s\n", VNAME); return 0; }
        if (req == UI_DEV_DESTROY) { if (fk_out_open()) fprintf(fk_out, "DESTROY\n"); return 0; }
        if (_IOC_TYPE(req) == UINPUT_IOCTL_BASE && _IOC_NR(req) == 44) {
            snprintf((char *)arg, _IOC_SIZE(req), "input99");
            return 0;
        }
        if (req == UI_ABS_SETUP && fk_out_open()) {
            const struct uinput_abs_setup *s = arg;
            fprintf(fk_out, "ABS %d %d %d\n", s->code, s->absinfo.minimum, s->absinfo.maximum);
        }
        return 0;
    }
    if (kind == 1 || kind == 2) {
        Dev d;
        fk_desc(kind, &d);
        unsigned nr = _IOC_NR(req), sz = _IOC_SIZE(req);
        if (_IOC_TYPE(req) != 'E') { errno = ENOTTY; return -1; }
        if (nr == 0x06) { snprintf((char *)arg, sz, "%s", d.name); return (int)strlen(d.name) + 1; }
        if (nr == 0x02) { memcpy(arg, &d.id, sizeof d.id); return 0; }
        if (nr >= 0x20 && nr < 0x40) {
            int ev = (int)nr - 0x20;
            const void *src = NULL;
            size_t sl = 0;
            if (ev == 0) { src = d.ev; sl = sizeof d.ev; }
            else if (ev == EV_KEY) { src = d.key; sl = sizeof d.key; }
            else if (ev == EV_ABS) { src = d.abs; sl = sizeof d.abs; }
            memset(arg, 0, sz);
            if (src) memcpy(arg, src, sz < sl ? sz : sl);
            return 0;
        }
        if (nr == 0x09) { memset(arg, 0, sz); memcpy(arg, d.prop, sz < sizeof d.prop ? sz : sizeof d.prop); return 0; }
        if (nr >= 0x40 && nr < 0x80 && _IOC_DIR(req) == _IOC_READ) {
            memcpy(arg, &d.ai[nr - 0x40], sizeof(struct input_absinfo));
            return 0;
        }
        if (nr == 0x0a) {
            uint32_t code;
            memcpy(&code, arg, 4);
            int n = ((int)sz - 4) / 4;
            int32_t *v = (int32_t *)((char *)arg + 4);
            for (int i = 0; i < n; i++) v[i] = code == ABS_MT_TRACKING_ID ? -1 : 0;
            return 0;
        }
        if (nr == 0x18) { memset(arg, 0, sz); return 0; }
        if (nr == 0x90) { if (kind == 1 && fk_out_open()) fprintf(fk_out, "GRAB %d\n", arg ? 1 : 0); return 0; }
        if (nr == 0xa0 || nr == 0x01) return 0;
        errno = EINVAL;
        return -1;
    }
    return ioctl(fd, req, arg);
}
#define XIOCTL(fd, req, arg) fake_ioctl((fd), (unsigned long)(req), (void *)(uintptr_t)(arg))
#else
#define XIOCTL(fd, req, arg) ioctl((fd), (req), (arg))
#endif

static int open_input(const char *path)
{
#ifdef TFTEST
    const char *ts = getenv("TF_FAKE_TS"), *ks = getenv("TF_FAKE_KEYS");
    int kind = (ts && !strcmp(path, ts)) ? 1 : (ks && !strcmp(path, ks)) ? 2 : 0;
    if (kind) {
        int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) fk_reg(fd, kind);
        return fd;
    }
#endif
    return open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

static void close_input(int fd)
{
#ifdef TFTEST
    fk_unreg(fd);
#endif
    close(fd);
}

static int dev_query(int fd, Dev *d)
{
    memset(d, 0, sizeof *d);
    if (XIOCTL(fd, EVIOCGNAME(sizeof d->name - 1), d->name) < 0) d->name[0] = 0;
    XIOCTL(fd, EVIOCGID, &d->id);
    if (XIOCTL(fd, EVIOCGBIT(0, sizeof d->ev), d->ev) < 0) return -1;
    if (tbit(d->ev, EV_KEY)) XIOCTL(fd, EVIOCGBIT(EV_KEY, sizeof d->key), d->key);
    if (tbit(d->ev, EV_ABS)) XIOCTL(fd, EVIOCGBIT(EV_ABS, sizeof d->abs), d->abs);
    XIOCTL(fd, EVIOCGPROP(sizeof d->prop), d->prop);
    for (int a = 0; a < ABS_CNT; a++)
        if (tbit(d->abs, a)) XIOCTL(fd, EVIOCGABS(a), &d->ai[a]);
    d->nslots = tbit(d->abs, ABS_MT_SLOT) ? d->ai[ABS_MT_SLOT].maximum + 1 : 0;
    return 0;
}

typedef int (*scan_fn)(int fd, const Dev *d, void *ctx); /* 1 = fd disimpan pemanggil */

static void scan_inputs(scan_fn fn, void *ctx)
{
    Dev d;
#ifdef TFTEST
    const char *fp[2] = {getenv("TF_FAKE_TS"), getenv("TF_FAKE_KEYS")};
    for (int i = 0; i < 2; i++) {
        if (!fp[i] || !*fp[i]) continue;
        int fd = open_input(fp[i]);
        if (fd < 0) continue;
        if (dev_query(fd, &d) == 0) {
            snprintf(d.path, sizeof d.path, "%s", fp[i]);
            if (fn(fd, &d, ctx)) continue;
        }
        close_input(fd);
    }
#else
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *de;
    while ((de = readdir(dir))) {
        if (strncmp(de->d_name, "event", 5)) continue;
        char path[300];
        snprintf(path, sizeof path, "/dev/input/%s", de->d_name);
        int fd = open_input(path);
        if (fd < 0) continue;
        if (dev_query(fd, &d) == 0) {
            snprintf(d.path, sizeof d.path, "%s", path);
            if (fn(fd, &d, ctx)) continue;
        }
        close_input(fd);
    }
    closedir(dir);
#endif
}

static int has_hint(const char *name)
{
    static const char *h[] = {"touch", "_ts", "-ts", "fts", "goodix", "gt9", "gtx", "synaptics", "nvt",
                              "novatek", "ilitek", "himax", "focal", "sec_", "atmel", "elan", "melfas",
                              "chipone", "tpd", "xiaomi", "mtk-tpd", "hx", "ft5", "ft8", NULL};
    char low[128];
    size_t i;
    for (i = 0; name[i] && i + 1 < sizeof low; i++) low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = 0;
    if (!strcmp(low, "ts")) return 1;
    for (i = 0; h[i]; i++) if (strstr(low, h[i])) return 1;
    return 0;
}

static int ts_score(const Dev *d, const char *want)
{
    if (!tbit(d->ev, EV_ABS) || !tbit(d->abs, ABS_MT_POSITION_X) || !tbit(d->abs, ABS_MT_POSITION_Y)) return -1;
    if (!strcmp(d->name, VNAME) || strstr(d->name, "touchfix")) return -1;
    int s = 10;
    if (want && *want && (!strcmp(want, d->name) || !strcmp(want, d->path))) s += 1000;
    if (tbit(d->prop, INPUT_PROP_DIRECT)) s += 100;
    if (tbit(d->prop, INPUT_PROP_POINTER)) s -= 60;
    if (tbit(d->abs, ABS_MT_SLOT)) s += 20;
    if (has_hint(d->name)) s += 15;
    if (d->id.bustype == BUS_USB || d->id.bustype == BUS_BLUETOOTH) s -= 80;
    if (d->id.bustype == BUS_VIRTUAL) s -= 40;
    return s;
}

typedef struct {
    Dev best;
    int score;
    const char *want;
    int list; /* cetak semua kandidat (probe) */
} FindCtx;

static int find_cb(int fd, const Dev *d, void *ctx)
{
    FindCtx *c = ctx;
    (void)fd;
    int s = ts_score(d, c->want);
    if (c->list && s >= 0)
        printf("  kandidat: %-22s %-20s skor %d\n", d->name, d->path, s);
    if (s > c->score) {
        c->best = *d;
        c->score = s;
    }
    return 0;
}

static int find_touch(Dev *out, const char *want, int list)
{
    FindCtx *c = calloc(1, sizeof *c);
    if (!c) return -1;
    c->score = -1;
    c->want = want;
    c->list = list;
    scan_inputs(find_cb, c);
    int s = c->score;
    if (s >= 0) *out = c->best;
    free(c);
    return s;
}

typedef struct {
    int fds[8];
    char names[8][64];
    int n;
} KeyCtx;

static int key_cb(int fd, const Dev *d, void *ctx)
{
    KeyCtx *k = ctx;
    if (!strcmp(d->name, VNAME) || !tbit(d->ev, EV_KEY)) return 0;
    if (!(tbit(d->key, KEY_VOLUMEUP) || tbit(d->key, KEY_VOLUMEDOWN))) return 0;
    if (k->n >= 8) return 0;
    snprintf(k->names[k->n], sizeof k->names[0], "%s", d->name);
    k->fds[k->n++] = fd;
    return 1;
}

/* ================= file konfigurasi Android (IDC/KL/KCM) ================= */
static void canon(const char *name, char *out, size_t n)
{
    size_t i;
    for (i = 0; name[i] && i + 1 < n; i++) {
        char ch = name[i];
        out[i] = (isalnum((unsigned char)ch) || ch == '-' || ch == '_') ? ch : '_';
    }
    out[i] = 0;
}

static int find_devfile(const Dev *d, const char *sub, const char *ext, char *out, size_t outlen)
{
    char names[3][160];
    int nn = 0;
    if (d->id.vendor && d->id.product) {
        if (d->id.version)
            snprintf(names[nn++], sizeof names[0], "Vendor_%04x_Product_%04x_Version_%04x", d->id.vendor,
                     d->id.product, d->id.version);
        snprintf(names[nn++], sizeof names[0], "Vendor_%04x_Product_%04x", d->id.vendor, d->id.product);
    }
    canon(d->name, names[nn++], sizeof names[0]);
    const char *roots = getenv("TOUCHFIX_DEVCFG_ROOTS");
    if (!roots || !*roots)
        roots = "/product/usr:/system_ext/usr:/odm/usr:/vendor/usr:/system/usr:/data/system/devices";
    for (int i = 0; i < nn; i++) {
        const char *r = roots;
        while (*r) {
            const char *c = strchr(r, ':');
            size_t rl = c ? (size_t)(c - r) : strlen(r);
            snprintf(out, outlen, "%.*s/%s/%s.%s", (int)rl, r, sub, names[i], ext);
            if (access(out, R_OK) == 0) return 1;
            r += rl;
            if (*r == ':') r++;
        }
    }
    out[0] = 0;
    return 0;
}

static void label_sys(const char *p)
{
#ifndef TFTEST
    static const char ctx[] = "u:object_r:system_data_file:s0";
    lsetxattr(p, "security.selinux", ctx, sizeof ctx, 0);
#else
    (void)p;
#endif
}

static void mkdir_lbl(const char *p)
{
    if (mkdir(p, 0755) == 0) label_sys(p);
}

static int write_if_changed(const char *p, const char *data, size_t len)
{
    static char old[65536 + 512];
    int n = read_file(p, old, sizeof old);
    if (n == (int)len && !memcmp(old, data, len)) return 0;
    if (write_atomic(p, data, len) < 0) return -1;
    chmod(p, 0644);
    label_sys(p);
    return 1;
}

static void copy_cfg(const Dev *d, const char *sub, const char *ext, char *src, size_t srclen)
{
    char dst[400];
    snprintf(dst, sizeof dst, "%s/%s/%s.%s", P_DEVCFG, sub, VNAME, ext);
    if (find_devfile(d, sub, ext, src, srclen)) {
        static char buf[65536];
        int n = read_file(src, buf, sizeof buf);
        if (n >= 0) write_if_changed(dst, buf, (size_t)n);
    } else {
        unlink(dst);
    }
}

static char g_idc_src[300], g_kl_src[300];

static void devcfg_prepare(const Dev *d)
{
    char p[400];
    mkdir_lbl(P_DEVCFG);
    snprintf(p, sizeof p, "%s/idc", P_DEVCFG); mkdir_lbl(p);
    snprintf(p, sizeof p, "%s/keylayout", P_DEVCFG); mkdir_lbl(p);
    snprintf(p, sizeof p, "%s/keychars", P_DEVCFG); mkdir_lbl(p);

    static char idc[65536 + 512];
    size_t o = 0;
    int w = snprintf(idc, sizeof idc, "# Dibuat otomatis oleh TouchFix untuk layar virtual.\n# Salinan dari: %s\n",
                     find_devfile(d, "idc", "idc", g_idc_src, sizeof g_idc_src) ? g_idc_src : "(tidak ada, bawaan Android)");
    if (w > 0) o = (size_t)w;
    if (g_idc_src[0]) {
        static char buf[65536];
        int n = read_file(g_idc_src, buf, sizeof buf - 1);
        if (n > 0 && o + (size_t)n + 2 < sizeof idc) {
            memcpy(idc + o, buf, (size_t)n);
            o += (size_t)n;
            if (idc[o - 1] != '\n') idc[o++] = '\n';
        }
    }
    idc[o] = 0;
    if (!strstr(idc, "device.internal")) o += (size_t)snprintf(idc + o, sizeof idc - o, "device.internal = 1\n");
    if (!strstr(idc, "touch.deviceType")) o += (size_t)snprintf(idc + o, sizeof idc - o, "touch.deviceType = touchScreen\n");
    snprintf(p, sizeof p, "%s/idc/%s.idc", P_DEVCFG, VNAME);
    write_if_changed(p, idc, o);

    copy_cfg(d, "keylayout", "kl", g_kl_src, sizeof g_kl_src);
    char kcm[300];
    copy_cfg(d, "keychars", "kcm", kcm, sizeof kcm);
}

/* ================= layar virtual (uinput) ================= */
static int g_vfd = -1;
static char g_vpath[64];

static int vdev_create(const Dev *r, int nslots)
{
    static const char *cands[] = {"/dev/uinput", "/dev/input/uinput", "/dev/misc/uinput", NULL};
    int fd = -1;
#ifdef TFTEST
    fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) fk_reg(fd, 3);
    (void)cands;
#else
    for (int i = 0; cands[i] && fd < 0; i++) fd = open(cands[i], O_WRONLY | O_NONBLOCK | O_CLOEXEC);
#endif
    if (fd < 0) {
        logm("GAGAL: /dev/uinput tidak bisa dibuka (%s). Kernel tanpa uinput tidak didukung.", strerror(errno));
        return -1;
    }
    if (XIOCTL(fd, UI_SET_EVBIT, EV_SYN) < 0 || XIOCTL(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        XIOCTL(fd, UI_SET_EVBIT, EV_ABS) < 0) {
        logm("GAGAL: uinput UI_SET_EVBIT: %s", strerror(errno));
        close(fd);
        return -1;
    }
    for (int k = 0; k < KEY_CNT; k++)
        if (tbit(r->key, k)) XIOCTL(fd, UI_SET_KEYBIT, k);
    XIOCTL(fd, UI_SET_KEYBIT, BTN_TOUCH);
    for (int p = 0; p < INPUT_PROP_CNT; p++)
        if (tbit(r->prop, p)) XIOCTL(fd, UI_SET_PROPBIT, p);
    XIOCTL(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

    struct input_absinfo ai[ABS_CNT];
    int use[ABS_CNT];
    memset(ai, 0, sizeof ai);
    memset(use, 0, sizeof use);
    for (int a = ABS_MT_SLOT; a <= ABS_MT_TOOL_Y; a++) {
        if (!tbit(r->abs, a)) continue;
        use[a] = 1;
        ai[a] = r->ai[a];
        ai[a].value = 0;
        ai[a].fuzz = 0; /* layar asli sudah menyaring, jangan disaring dua kali */
        ai[a].flat = 0;
        XIOCTL(fd, UI_SET_ABSBIT, a);
    }
    ai[ABS_MT_SLOT].minimum = 0;
    ai[ABS_MT_SLOT].maximum = nslots - 1;
    /* ID pelacakan dibuat sendiri; pakai rentang standar kernel */
    ai[ABS_MT_TRACKING_ID].minimum = 0;
    ai[ABS_MT_TRACKING_ID].maximum = 65535;

    int modern = 1;
    for (int a = 0; a < ABS_CNT && modern; a++) {
        if (!use[a]) continue;
        struct uinput_abs_setup s;
        memset(&s, 0, sizeof s);
        s.code = (uint16_t)a;
        s.absinfo = ai[a];
        if (XIOCTL(fd, UI_ABS_SETUP, &s) < 0) modern = 0;
    }
    if (modern) {
        struct uinput_setup us;
        memset(&us, 0, sizeof us);
        us.id.bustype = BUS_VIRTUAL;
        us.id.version = 1;
        snprintf(us.name, sizeof us.name, "%s", VNAME);
        if (XIOCTL(fd, UI_DEV_SETUP, &us) < 0) modern = 0;
    }
    if (!modern) { /* kernel lama (< 4.5) */
        struct uinput_user_dev ud;
        memset(&ud, 0, sizeof ud);
        snprintf(ud.name, sizeof ud.name, "%s", VNAME);
        ud.id.bustype = BUS_VIRTUAL;
        ud.id.version = 1;
        for (int a = 0; a < ABS_CNT; a++)
            if (use[a]) { ud.absmin[a] = ai[a].minimum; ud.absmax[a] = ai[a].maximum; }
        if (write(fd, &ud, sizeof ud) != (ssize_t)sizeof ud) {
            logm("GAGAL: setup uinput lama: %s", strerror(errno));
            close(fd);
            return -1;
        }
    }
    if (XIOCTL(fd, UI_DEV_CREATE, 0) < 0) {
        logm("GAGAL: UI_DEV_CREATE: %s", strerror(errno));
        close(fd);
        return -1;
    }
    char sys[64] = {0};
    snprintf(g_vpath, sizeof g_vpath, "?");
    if (XIOCTL(fd, UI_GET_SYSNAME(sizeof sys), sys) >= 0 && sys[0]) {
        char sp[160];
        snprintf(sp, sizeof sp, "/sys/devices/virtual/input/%s", sys);
        DIR *dir = opendir(sp);
        if (dir) {
            struct dirent *de;
            while ((de = readdir(dir)))
                if (!strncmp(de->d_name, "event", 5)) { snprintf(g_vpath, sizeof g_vpath, "/dev/input/%s", de->d_name); break; }
            closedir(dir);
        } else {
            snprintf(g_vpath, sizeof g_vpath, "%s", sys);
        }
    }
    return fd;
}

static int vwrite(const struct kev *ev, int n)
{
#ifdef TFTEST
    if (!fk_out_open()) return 0;
    int64_t t = now_us();
    for (int i = 0; i < n; i++) fprintf(fk_out, "E %lld %d %d %d\n", (long long)t, ev[i].type, ev[i].code, ev[i].value);
    return 0;
#else
    const char *p = (const char *)ev;
    size_t left = (size_t)n * sizeof *ev;
    int spins = 0;
    while (left) {
        ssize_t w = write(g_vfd, p, left);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN && ++spins < 50) { usleep(200); continue; }
            return -1;
        }
        p += w;
        left -= (size_t)w;
    }
    return 0;
#endif
}

/* ================= keadaan bridge ================= */
enum { PH_VERIFY, PH_WAIT, PH_RUN };
enum { OF = 0, OT, OA, OP }; /* bebas, tunggu-konfirmasi, aktif, ditahan (jari baru diangkat) */
enum { TAG_TS = 1, TAG_TIMER, TAG_TICK, TAG_SIG, TAG_DUMP };
enum { DUMP_VERIFY = 1, DUMP_LIVE };
enum { V_OK, V_NOTFOUND, V_BAD, V_MISMATCH };

#define MAXSL 32
#define AXF ABS_MT_TOUCH_MAJOR
#define AXL ABS_MT_TOOL_Y
#define NAX (AXL - AXF + 1)
#define AXI(c) ((c) - AXF)
#define IX AXI(ABS_MT_POSITION_X)
#define IY AXI(ABS_MT_POSITION_Y)
#define ITID AXI(ABS_MT_TRACKING_ID)

#define LONG_US 120000    /* sentuhan >= 120 ms dianggap tahan/geser */
#define BLIP_US 12000     /* sentuhan < 12 ms tanpa gerak = calon ghost */
#define NEAR_US 300000
#define FLICK_US 300000   /* usapan cepat: sentuhan <= 300 ms ... */
#define SPIKE_US 25000    /* mode cas: loncatan posisi ditahan paling lama 25 ms */

typedef struct {
    int tid, ptid;
    int v[NAX];
    unsigned chg;
} InS;

typedef struct {
    int st, tid, src, lastsrc, islong, flick;
    int cas, spk, spx, spy, nf, ext; /* dibuat saat dicas, loncatan ditahan (posisinya), frame gerak,
                                      * masa konfirmasi sudah diperpanjang */
    int v[NAX]; /* cermin nilai yang sudah dikirim untuk slot ini */
    int64_t tdown, tpend, dl, tlast, tchg, sdl;
    double vx, vy, travel, maxstep; /* kecepatan dalam unit/ms */
    int lx, ly, sx, sy;
} OutS;

typedef struct {
    long total, stitch, stitch_tap, g[8], near, n[3], gseen, gdrop, stuck, evict, dropped, guard, flick, casg, spike;
} Stats;

static const char *GAPLBL[8] = {"0-10", "10-20", "20-40", "40-60", "60-80", "80-120", "120-200", ">200"};

static Dev g_ts;
static int g_tsfd = -1, g_ns, g_phase = PH_VERIFY;
static InS g_in[MAXSL];
static OutS g_out[MAXSL];
static int g_map[MAXSL];
static int g_curin;
static int g_hasax[NAX];
static int g_has_btn_touch, g_btn_touch;
static int g_toolmode, g_toolstate[5];
static const int g_toolcodes[5] = {BTN_TOOL_FINGER, BTN_TOOL_DOUBLETAP, BTN_TOOL_TRIPLETAP, BTN_TOOL_QUADTAP,
                                   BTN_TOOL_QUINTTAP};
static int g_tid;
static double g_base, g_cap, g_travel_long, g_blip_move, g_confirm_move, g_near_r, g_flick_disp, g_flick_v;
static double g_jump, g_spike_r;
static int g_chg, g_cas_was; /* g_chg: charger terhubung; g_cas_was: mode cas sedang aktif */
static int64_t g_chg_off_since;
static int g_xmin, g_xmax, g_ymin, g_ymax;
static struct kev g_ob[1024];
static int g_on, g_vslot;
static struct { int code, val; } g_kq[64];
static int g_nkq, g_dropping;
static unsigned g_freed;
static Stats g_st;
static int g_st_dirty;
static int64_t g_st_written;
static int g_fatal, g_quit;
static int g_ep = -1, g_tfd = -1, g_tickfd = -1, g_sigfd = -1, g_hbfd = -1;
static long g_loops;
static int g_spin;
static int64_t g_blips[8];
static int g_nb, g_ghost_auto_on;
static struct { int x, y, used; int64_t tpend; } g_rec[8];
static int g_nrec;
static int g_vid = -1, g_vtries;
static int64_t g_verify_at, g_wait_start, g_live_at, g_t0;
static int g_live, g_live_fails; /* g_live: 0 belum, 1 ok, 2 tak pasti */
static char g_verify_txt[200] = "belum", g_status[200] = "mulai";
static int g_was_active;
static long g_since;

static struct {
    pid_t pid;
    int fd, purpose;
    char *buf;
    size_t len, cap;
    int64_t start;
} g_dump;

static int ghost_on(void) { return g_cfg.ghost == 1 || (g_cfg.ghost == 2 && g_ghost_auto_on); }
static int cas_active(void) { return g_cfg.cas && g_chg; }

/* lama konfirmasi sentuhan baru (ms), 0 = langsung tampil */
static int confirm_ms(void)
{
    int ms = ghost_on() ? g_cfg.gms : 0;
    if (cas_active() && g_cfg.casms > ms) ms = g_cfg.casms;
    return ms;
}

static void state_write(void)
{
    char b[2048], p[300];
    const char *ph = g_phase == PH_RUN ? "run" : g_phase == PH_WAIT ? "wait" : "verify";
    const char *lv = g_live == 1 ? "ok" : g_live == 2 ? "tak-pasti" : g_phase == PH_RUN ? "menunggu-sentuhan" : "-";
    int n = snprintf(b, sizeof b,
                     "pid=%d\nphase=%s\nstatus=%s\ndev=%s\ndevname=%s\nslots=%d\nres=%dx%d\nvdev=%s\nvid=%d\n"
                     "verify=%s\nlive=%s\nghost_auto=%d\nhold=%d\ntap=%d\nghost=%d\ngms=%d\nstuck=%d\nflick=%d\nsince=%ld\n"
                     "idc=%s\nkl=%s\ncas=%d\ncasms=%d\nchg=%d\n",
                     (int)getpid(), ph, g_status, g_ts.path, g_ts.name, g_ns, g_xmax - g_xmin + 1,
                     g_ymax - g_ymin + 1, g_vpath, g_vid, g_verify_txt, lv, g_ghost_auto_on, g_cfg.hold, g_cfg.tap,
                     g_cfg.ghost, g_cfg.gms, g_cfg.stuck, g_cfg.flick, g_since, g_idc_src[0] ? g_idc_src : "-",
                     g_kl_src[0] ? g_kl_src : "-", g_cfg.cas, g_cfg.casms, g_chg);
    runpath(p, sizeof p, "state");
    if (n > 0) write_atomic(p, b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}

static void stat_load(void)
{
    char b[2048], p[300];
    runpath(p, sizeof p, "stat");
    if (read_file(p, b, sizeof b) <= 0) return;
    g_st.total = kvl(b, "total"); g_st.stitch = kvl(b, "stitch"); g_st.stitch_tap = kvl(b, "stitch_tap");
    for (int i = 0; i < 8; i++) { char k[8]; snprintf(k, sizeof k, "g%d", i); g_st.g[i] = kvl(b, k); }
    g_st.near = kvl(b, "near");
    for (int i = 0; i < 3; i++) { char k[8]; snprintf(k, sizeof k, "n%d", i); g_st.n[i] = kvl(b, k); }
    g_st.gseen = kvl(b, "gseen"); g_st.gdrop = kvl(b, "gdrop"); g_st.stuck = kvl(b, "stuck");
    g_st.evict = kvl(b, "evict"); g_st.dropped = kvl(b, "dropped"); g_st.guard = kvl(b, "guard");
    g_st.flick = kvl(b, "flick");
    g_st.casg = kvl(b, "casg"); g_st.spike = kvl(b, "spike");
    long s = kvl(b, "since");
    if (s) g_since = s;
}

static void stat_write(int64_t t)
{
    char b[1024], p[300];
    int n = snprintf(b, sizeof b,
                     "since=%ld\ntotal=%ld\nstitch=%ld\nstitch_tap=%ld\ng0=%ld\ng1=%ld\ng2=%ld\ng3=%ld\ng4=%ld\n"
                     "g5=%ld\ng6=%ld\ng7=%ld\nnear=%ld\nn0=%ld\nn1=%ld\nn2=%ld\ngseen=%ld\ngdrop=%ld\nstuck=%ld\n"
                     "evict=%ld\ndropped=%ld\nguard=%ld\nhold=%d\nflick=%ld\ncasg=%ld\nspike=%ld\n",
                     g_since, g_st.total, g_st.stitch, g_st.stitch_tap, g_st.g[0], g_st.g[1], g_st.g[2], g_st.g[3],
                     g_st.g[4], g_st.g[5], g_st.g[6], g_st.g[7], g_st.near, g_st.n[0], g_st.n[1], g_st.n[2],
                     g_st.gseen, g_st.gdrop, g_st.stuck, g_st.evict, g_st.dropped, g_st.guard, g_cfg.hold, g_st.flick,
                     g_st.casg, g_st.spike);
    runpath(p, sizeof p, "stat");
    if (n > 0) write_atomic(p, b, (size_t)n);
    g_st_dirty = 0;
    g_st_written = t;
}

static int verbose(void) { return g_verbose_until && now_us() < g_verbose_until; }

static void hb_send(char c)
{
    if (g_hbfd < 0) return;
    if (write(g_hbfd, &c, 1) < 0 && errno == EPIPE) {
        logm("Penjaga (supervisor) hilang -> bridge berhenti demi keamanan");
        g_fatal = 6;
    }
}

/* ---------- keluaran ke layar virtual ---------- */
static void ob(int type, int code, int val)
{
    if (g_on < (int)(sizeof g_ob / sizeof g_ob[0]) - 2) {
        g_ob[g_on].sec = g_ob[g_on].usec = 0;
        g_ob[g_on].type = (uint16_t)type;
        g_ob[g_on].code = (uint16_t)code;
        g_ob[g_on].value = val;
        g_on++;
    }
}

static void ob_slot(int o)
{
    if (g_vslot != o) {
        ob(EV_ABS, ABS_MT_SLOT, o);
        g_vslot = o;
    }
}

static void ob_flush(void)
{
    if (!g_on) return;
    ob(EV_SYN, SYN_REPORT, 0);
    if (vwrite(g_ob, g_on) < 0) {
        logm("GAGAL menulis ke layar virtual: %s", strerror(errno));
        g_fatal = 6;
    }
    g_on = 0;
}

static int next_tid(void)
{
    for (int tries = 0; tries < 70000; tries++) {
        if (++g_tid > 65535) g_tid = 1;
        int used = 0;
        for (int o = 0; o < g_ns; o++)
            if ((g_out[o].st == OA || g_out[o].st == OP) && g_out[o].tid == g_tid) used = 1;
        if (!used) break;
    }
    return g_tid;
}

static void out_axes(int o, const int *vals)
{
    OutS *c = &g_out[o];
    for (int a = 0; a < NAX; a++) {
        if (!g_hasax[a] || a == ITID) continue;
        if (c->v[a] != vals[a]) {
            ob_slot(o);
            ob(EV_ABS, AXF + a, vals[a]);
            c->v[a] = vals[a];
        }
    }
}

static void kin(OutS *c, int nx, int ny, int64_t t)
{
    double dt = (double)(t - c->tlast) / 1000.0;
    if (dt < 1) dt = 1;
    double dx = nx - c->lx, dy = ny - c->ly;
    double ivx = dx / dt, ivy = dy / dt;
    if (dt > 60) {
        c->vx = ivx * 0.5;
        c->vy = ivy * 0.5;
    } else {
        c->vx = 0.6 * ivx + 0.4 * c->vx;
        c->vy = 0.6 * ivy + 0.4 * c->vy;
    }
    c->travel += sqrt(dx * dx + dy * dy);
    c->lx = nx;
    c->ly = ny;
    c->tlast = t;
}

static void out_down(int o, int s, int64_t t)
{
    OutS *c = &g_out[o];
    c->st = OA;
    c->tid = next_tid();
    c->src = s;
    c->lastsrc = s;
    ob_slot(o);
    ob(EV_ABS, ABS_MT_TRACKING_ID, c->tid);
    out_axes(o, g_in[s].v);
    c->lx = g_in[s].v[IX];
    c->ly = g_in[s].v[IY];
    c->tlast = t;
    c->vx = c->vy = 0;
    c->travel = 0;
    c->tchg = t;
    c->nf = 0;
    c->spk = 0;
    g_st.total++;
    g_st_dirty = 1;
}

static void out_release(int o)
{
    OutS *c = &g_out[o];
    if (c->st == OA || c->st == OP) {
        ob_slot(o);
        ob(EV_ABS, ABS_MT_TRACKING_ID, -1);
    }
    c->st = OF;
    c->src = -1;
    g_freed |= 1u << o;
}

static void sync_buttons(void)
{
    int cnt = 0;
    for (int o = 0; o < g_ns; o++)
        if (g_out[o].st == OA || g_out[o].st == OP) cnt++;
    if (g_has_btn_touch && (cnt > 0) != g_btn_touch) {
        g_btn_touch = cnt > 0;
        ob(EV_KEY, BTN_TOUCH, g_btn_touch);
    }
    if (g_toolmode == 1) {
        if ((cnt > 0) != g_toolstate[0]) {
            g_toolstate[0] = cnt > 0;
            ob(EV_KEY, BTN_TOOL_FINGER, g_toolstate[0]);
        }
    } else if (g_toolmode == 2) {
        int want[5] = {cnt == 1, cnt == 2, cnt == 3, cnt == 4, cnt >= 5};
        for (int i = 0; i < 5; i++)
            if (tbit(g_ts.key, g_toolcodes[i]) && want[i] != g_toolstate[i]) {
                g_toolstate[i] = want[i];
                ob(EV_KEY, g_toolcodes[i], want[i]);
            }
    }
}

static void arm_timer(void)
{
    int64_t m = 0;
    for (int o = 0; o < g_ns; o++) {
        const OutS *c = &g_out[o];
        int64_t d = (c->st == OP || c->st == OT) ? c->dl : (c->st == OA && c->spk) ? c->sdl : 0;
        if (d > 0 && (m == 0 || d < m)) m = d;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    if (m > 0) {
        its.it_value.tv_sec = (time_t)(m / 1000000);
        its.it_value.tv_nsec = (long)(m % 1000000) * 1000;
    }
    timerfd_settime(g_tfd, TFD_TIMER_ABSTIME, &its, NULL);
}

static int gap_bucket(int64_t us)
{
    int ms = (int)(us / 1000);
    return ms < 10 ? 0 : ms < 20 ? 1 : ms < 40 ? 2 : ms < 60 ? 3 : ms < 80 ? 4 : ms < 120 ? 5 : ms < 200 ? 6 : 7;
}

/* jarak calon sambungan dan ambang batasnya */
static double match_dist(const OutS *c, int nx, int ny, int64_t t, double *thr)
{
    double gap = (double)(t - c->tpend) / 1000.0;
    double d1 = hypot(nx - c->lx, ny - c->ly);
    if (!c->islong) {
        *thr = g_base;
        return d1;
    }
    double still = (double)(c->tpend - c->tlast) / 1000.0; /* diam sebelum diangkat */
    double decay = 1.0 - still / 100.0;
    if (decay < 0) decay = 0;
    double vx = c->vx * decay, vy = c->vy * decay;
    double pg = gap < 60 ? gap : 60;
    double px = c->lx + vx * pg, py = c->ly + vy * pg;
    if (px < g_xmin) px = g_xmin;
    if (px > g_xmax) px = g_xmax;
    if (py < g_ymin) py = g_ymin;
    if (py > g_ymax) py = g_ymax;
    double d2 = hypot(nx - px, ny - py);
    double sp = hypot(vx, vy);
    double th = g_base + sp * (gap + 8) * 1.2;
    if (th > g_cap) th = g_cap;
    *thr = th;
    return d1 < d2 ? d1 : d2;
}

/* Usapan cepat (scroll/fling): singkat, cukup jauh, cukup lurus, dan jari masih
 * bergerak cepat saat diangkat. Analog game (tahan lama / gerak di area kecil)
 * tidak masuk kategori ini, jadi tetap ditahan selama jeda penuh. */
static int is_flick(const OutS *c, int64_t t, int64_t dur)
{
    if (dur > FLICK_US) return 0;
    double disp = hypot(c->lx - c->sx, c->ly - c->sy);
    if (disp < g_flick_disp) return 0;
    if (disp < 0.8 * c->travel) return 0;
    double still = (double)(t - c->tlast) / 1000.0;
    double decay = 1.0 - still / 100.0;
    if (decay <= 0) return 0;
    return hypot(c->vx, c->vy) * decay >= g_flick_v;
}

/* filter ketat: filter ghost sedang aktif atau HP sedang dicas */
static int strict(void) { return ghost_on() || cas_active(); }

/* gerak bolak-balik (zig-zag) di awal sentuhan: ciri ghost, jari asli tidak bergerak begitu */
static int zigzag(const OutS *c)
{
    return c->travel >= g_confirm_move && hypot(c->lx - c->sx, c->ly - c->sy) < 0.5 * c->travel;
}

/* Masa konfirmasi sentuhan baru habis: tampilkan sekarang? Sentuhan yang zig-zag diberi waktu
 * tambahan sekali (2x lama konfirmasi). Kalau sudah hilang sebelum itu, dibuang sebagai ghost. */
static int confirm_due(OutS *c, int64_t t)
{
    if (!c->ext && zigzag(c)) {
        c->ext = 1;
        c->dl = t + 2 * (c->dl - c->tdown);
        return 0;
    }
    return 1;
}

/* Derau (charger, layar pengganti) bisa membuat posisi jari meloncat jauh sesaat. Posisi yang tiba-tiba
 * jauh dari posisi terakhir DAN dari posisi perkiraan (kecepatan gerak) ditahan satu frame.
 * Kalau frame berikutnya kembali ke dekat posisi lama, loncatan itu dibuang. Kalau jari memang
 * pindah ke sana, posisinya dikirim di frame berikutnya atau paling lambat SPIKE_US.
 * 1 = frame ini ditahan, jangan dikirim. */
static int spike_hold(OutS *c, int nx, int ny, int64_t t)
{
    if (c->spk) {
        c->spk = 0;
        if (hypot(nx - c->lx, ny - c->ly) <= g_spike_r && hypot(nx - c->spx, ny - c->spy) > g_spike_r) {
            g_st.spike++;
            g_st_dirty = 1;
            vlog("loncatan ke %d,%d dibuang (jari tetap di %d,%d)", c->spx, c->spy, nx, ny);
        }
        return 0;
    }
    if (!strict() || c->nf < 3) return 0;
    double dt = (double)(t - c->tlast) / 1000.0;
    if (dt > 30) dt = 30;
    if (dt < 0) dt = 0;
    double px = c->lx + c->vx * dt, py = c->ly + c->vy * dt;
    if (hypot(nx - c->lx, ny - c->ly) <= g_spike_r || hypot(nx - px, ny - py) <= g_spike_r) return 0;
    c->spk = 1;
    c->spx = nx;
    c->spy = ny;
    c->sdl = t + SPIKE_US;
    return 1;
}

static void blip_seen(int64_t t, const OutS *c, int64_t dur)
{
    g_st.gseen++;
    g_st_dirty = 1;
    vlog("ghost? sentuhan %lld ms di %d,%d%s", (long long)(dur / 1000), c->lx, c->ly,
                        ghost_on() ? "" : " (filter belum aktif)");
    g_blips[g_nb++ % 8] = t;
    if (g_cfg.ghost == 2 && !g_ghost_auto_on) {
        int n = 0;
        for (int i = 0; i < 8; i++)
            if (g_blips[i] && t - g_blips[i] <= 600000000LL) n++;
        if (n >= 6) {
            g_ghost_auto_on = 1;
            logm("Ghost touch terdeteksi %d kali dalam 10 menit -> filter ghost AKTIF otomatis", n);
            state_write();
        }
    }
}

static void recent_add(const OutS *c)
{
    int i = g_nrec++ % 8;
    g_rec[i].x = c->lx;
    g_rec[i].y = c->ly;
    g_rec[i].tpend = c->tpend;
    g_rec[i].used = 1;
}

static void near_check(int s, int64_t t)
{
    for (int i = 0; i < 8; i++) {
        if (!g_rec[i].used) continue;
        if (t - g_rec[i].tpend > NEAR_US) { g_rec[i].used = 0; continue; }
        if (hypot(g_in[s].v[IX] - g_rec[i].x, g_in[s].v[IY] - g_rec[i].y) <= g_near_r) {
            int64_t gap = t - g_rec[i].tpend;
            int over = (int)(gap / 1000) - g_cfg.hold;
            g_st.near++;
            g_st.n[over < 40 ? 0 : over < 100 ? 1 : 2]++;
            g_st_dirty = 1;
            vlog("putus %lld ms -> lebih lama dari jeda %d ms, tidak tersambung", (long long)(gap / 1000), g_cfg.hold);
            g_rec[i].used = 0;
            break;
        }
    }
}

static int pick_out(void)
{
    int o, best = -1;
    for (o = 0; o < g_ns; o++)
        if (g_out[o].st == OF && !(g_freed >> o & 1)) return o;
    for (o = 0; o < g_ns; o++)
        if (g_out[o].st == OF) return o;
    for (o = 0; o < g_ns; o++)
        if (g_out[o].st == OP && (best < 0 || g_out[o].dl < g_out[best].dl)) best = o;
    if (best >= 0) {
        out_release(best);
        g_st.evict++;
        return best;
    }
    return -1;
}

static int any_input(void)
{
    for (int s = 0; s < g_ns; s++)
        if (g_in[s].tid >= 0) return 1;
    return 0;
}

/* ---------- inti: satu frame dari layar asli ---------- */
static void frame_run(int64_t t)
{
    unsigned ended = 0, started = 0, moved = 0;
    int s, o;
    g_freed = 0;
    for (s = 0; s < g_ns; s++) {
        InS *in = &g_in[s];
        if (in->ptid != in->tid) {
            if (in->ptid >= 0) ended |= 1u << s;
            if (in->tid >= 0) started |= 1u << s;
        } else if (in->tid >= 0 && in->chg) {
            moved |= 1u << s;
        }
    }

    /* 1. jari diangkat (menurut chip) */
    for (s = 0; s < g_ns; s++) {
        if (!(ended >> s & 1)) continue;
        o = g_map[s];
        g_map[s] = -1;
        if (o < 0) continue;
        OutS *c = &g_out[o];
        if (c->st == OT && t >= c->dl && !(started >> s & 1) && confirm_due(c, t))
            out_down(o, s, t); /* masa konfirmasi sudah lewat (timer belum sempat jalan): sentuhan asli */
        if (c->st == OT) { /* belum pernah ditampilkan: ghost dibuang */
            g_st.gseen++;
            g_st.gdrop++;
            if (c->cas) g_st.casg++;
            g_st_dirty = 1;
            vlog("ghost dibuang%s: %lld ms di %d,%d%s", c->cas ? " (dicas)" : "", (long long)((t - c->tdown) / 1000),
                 c->sx, c->sy, zigzag(c) ? ", zig-zag" : c->maxstep > g_jump ? ", meloncat" : "");
            c->st = OF;
            c->src = -1;
            continue;
        }
        if (c->st != OA) { c->src = -1; continue; }
        c->spk = 0; /* loncatan yang masih ditahan tidak dikirim */
        int64_t dur = t - c->tdown;
        vlog("sentuhan %lld ms: %d,%d -> %d,%d, gerak %d px%s", (long long)(dur / 1000), c->sx, c->sy, c->lx, c->ly,
             (int)c->travel, c->cas ? " (dicas)" : "");
        int lng = dur >= LONG_US || c->travel >= g_travel_long;
        if (!lng && dur < BLIP_US && c->travel < g_blip_move) blip_seen(t, c, dur);
        else if (dur < LONG_US && zigzag(c)) blip_seen(t, c, dur); /* singkat dan bolak-balik: ghost */
        int hold = lng ? g_cfg.hold : g_cfg.tap;
        c->flick = 0;
        if (lng && g_cfg.flick && is_flick(c, t, dur)) {
            c->flick = 1;
            if (g_cfg.tap < hold) hold = g_cfg.tap;
            g_st.flick++;
            g_st_dirty = 1;
            vlog("usapan cepat %lld ms -> dilepas %d ms", (long long)(dur / 1000), hold);
        }
        if (hold > 0) {
            c->st = OP;
            c->src = -1;
            c->tpend = t;
            c->dl = t + hold * 1000LL;
            c->islong = lng;
        } else {
            out_release(o);
        }
    }

    /* 2. jari baru: lanjutkan sentuhan yang sedang ditahan bila dekat */
    if (started) {
        static struct { double d; int s, o; } cand[MAXSL * MAXSL];
        int nc = 0;
        for (s = 0; s < g_ns; s++) {
            if (!(started >> s & 1)) continue;
            for (o = 0; o < g_ns; o++) {
                if (g_out[o].st != OP) continue;
                double thr, d = match_dist(&g_out[o], g_in[s].v[IX], g_in[s].v[IY], t, &thr);
                if (d <= thr) {
                    cand[nc].d = g_out[o].lastsrc == s ? d * 0.8 : d;
                    cand[nc].s = s;
                    cand[nc].o = o;
                    nc++;
                }
            }
        }
        for (int i = 1; i < nc; i++) { /* urutkan dari yang terdekat */
            for (int j = i; j > 0 && cand[j].d < cand[j - 1].d; j--) {
                double td = cand[j].d; int ts = cand[j].s, to = cand[j].o;
                cand[j] = cand[j - 1];
                cand[j - 1].d = td; cand[j - 1].s = ts; cand[j - 1].o = to;
            }
        }
        unsigned useds = 0, usedo = 0;
        for (int i = 0; i < nc; i++) {
            s = cand[i].s;
            o = cand[i].o;
            if ((useds >> s & 1) || (usedo >> o & 1)) continue;
            useds |= 1u << s;
            usedo |= 1u << o;
            OutS *c = &g_out[o];
            int64_t gap = t - c->tpend;
            int dist = (int)hypot(g_in[s].v[IX] - c->lx, g_in[s].v[IY] - c->ly);
            c->st = OA;
            c->src = s;
            c->lastsrc = s;
            c->flick = 0;
            c->spk = 0;
            c->nf = 0;
            g_map[s] = o;
            if (c->islong) g_st.stitch++;
            else g_st.stitch_tap++;
            g_st.g[gap_bucket(gap)]++;
            g_st_dirty = 1;
            vlog("SAMBUNG: putus %lld ms, geser %d px%s", (long long)(gap / 1000), dist, c->islong ? "" : " (tap)");
            out_axes(o, g_in[s].v);
            kin(c, g_in[s].v[IX], g_in[s].v[IY], t);
            c->tchg = t;
        }
        started &= ~useds;
        for (s = 0; s < g_ns; s++) {
            if (!(started >> s & 1)) continue;
            near_check(s, t);
            o = pick_out();
            if (o < 0) { g_map[s] = -2; continue; }
            OutS *c = &g_out[o];
            c->src = s;
            c->lastsrc = s;
            c->tdown = t;
            c->travel = 0;
            c->vx = c->vy = 0;
            c->lx = c->sx = g_in[s].v[IX];
            c->ly = c->sy = g_in[s].v[IY];
            c->tlast = c->tchg = t;
            c->islong = 0;
            c->flick = 0;
            c->spk = 0;
            c->nf = 0;
            c->maxstep = 0;
            c->ext = 0;
            c->cas = cas_active();
            g_map[s] = o;
            int cms = confirm_ms();
            if (cms > 0) {
                c->st = OT;
                c->dl = t + cms * 1000LL;
            } else {
                out_down(o, s, t);
            }
        }
    }

    /* 3. jari bergerak */
    for (s = 0; s < g_ns; s++) {
        if (!(moved >> s & 1)) continue;
        o = g_map[s];
        if (o < 0) continue;
        OutS *c = &g_out[o];
        c->tchg = t;
        if (c->st == OT) {
            int nx = g_in[s].v[IX], ny = g_in[s].v[IY];
            double step = hypot(nx - c->lx, ny - c->ly), net = hypot(nx - c->sx, ny - c->sy);
            c->travel += step;
            if (step > c->maxstep) c->maxstep = step;
            c->lx = nx;
            c->ly = ny;
            /* Bergerak = jari asli, langsung ditampilkan, asalkan geraknya wajar: searah dan tanpa
             * loncatan. Ghost (derau charger, layar pengganti) sering melompat-lompat. */
            if (net >= g_confirm_move && net >= 0.7 * c->travel && c->maxstep <= g_jump) out_down(o, s, t);
        } else if (c->st == OA) {
            int nx = g_in[s].v[IX], ny = g_in[s].v[IY];
            if (spike_hold(c, nx, ny, t)) continue;
            out_axes(o, g_in[s].v);
            if (nx != c->lx || ny != c->ly) kin(c, nx, ny, t);
            if (c->nf < 1000) c->nf++;
        }
    }

    /* 4. tombol lain dari layar (gesture layar mati, dll) diteruskan apa adanya */
    for (int i = 0; i < g_nkq; i++) ob(EV_KEY, g_kq[i].code, g_kq[i].val);
    g_nkq = 0;
    sync_buttons();
    ob_flush();
    arm_timer();
    vlog_flush();
}

static void session_track(int64_t t)
{
    int act = any_input();
    if (g_was_active && !act && g_live == 0 && !g_live_at) g_live_at = t + 300000;
    g_was_active = act;
}

static void try_grab(int64_t t);

static void frame_end(int64_t t)
{
    if (g_phase == PH_RUN) {
        frame_run(t);
        session_track(t);
    } else {
        g_nkq = 0;
    }
    for (int s = 0; s < g_ns; s++) {
        g_in[s].ptid = g_in[s].tid;
        g_in[s].chg = 0;
    }
    if (g_phase == PH_WAIT && !any_input()) try_grab(t);
}

static int resync(void)
{
    struct { uint32_t code; int32_t v[MAXSL]; } req;
    size_t len = sizeof(uint32_t) + (size_t)g_ns * sizeof(int32_t);
    memset(&req, 0, sizeof req);
    req.code = ABS_MT_TRACKING_ID;
    if (XIOCTL(g_tsfd, EVIOCGMTSLOTS(len), &req) < 0) return -1;
    for (int s = 0; s < g_ns; s++) g_in[s].tid = req.v[s] < 0 ? -1 : req.v[s];
    for (int a = 0; a < NAX; a++) {
        if (!g_hasax[a] || a == ITID) continue;
        memset(&req, 0, sizeof req);
        req.code = (uint32_t)(AXF + a);
        if (XIOCTL(g_tsfd, EVIOCGMTSLOTS(len), &req) < 0) continue;
        for (int s = 0; s < g_ns; s++)
            if (g_in[s].v[a] != req.v[s]) {
                g_in[s].v[a] = req.v[s];
                g_in[s].chg |= 1u << a;
            }
    }
    struct input_absinfo ai;
    if (XIOCTL(g_tsfd, EVIOCGABS(ABS_MT_SLOT), &ai) >= 0) g_curin = (ai.value >= 0 && ai.value < g_ns) ? ai.value : -1;
    g_nkq = 0;
    return 0;
}

static int slots_active_now(void)
{
    struct { uint32_t code; int32_t v[MAXSL]; } req;
    memset(&req, 0, sizeof req);
    req.code = ABS_MT_TRACKING_ID;
    if (XIOCTL(g_tsfd, EVIOCGMTSLOTS(sizeof(uint32_t) + (size_t)g_ns * sizeof(int32_t)), &req) < 0) return 0;
    for (int s = 0; s < g_ns; s++)
        if (req.v[s] >= 0) return 1;
    return 0;
}

static void in_event(const struct kev *e)
{
    if (g_dropping) {
        if (e->type == EV_SYN && e->code == SYN_REPORT) {
            g_dropping = 0;
            resync();
            int64_t t = now_us();
            frame_end(t);
        }
        return;
    }
    switch (e->type) {
    case EV_SYN:
        if (e->code == SYN_REPORT) {
            int64_t n = now_us();
            int64_t et = (int64_t)e->sec * 1000000 + (int64_t)e->usec;
            if (et <= 0 || et > n + 2000 || n - et > 500000) et = n;
            frame_end(et);
        } else if (e->code == SYN_DROPPED) {
            g_dropping = 1;
            g_st.dropped++;
            g_st_dirty = 1;
        }
        break;
    case EV_ABS:
        if (e->code == ABS_MT_SLOT) {
            g_curin = (e->value >= 0 && e->value < g_ns) ? e->value : -1;
        } else if (e->code == ABS_MT_TRACKING_ID) {
            if (g_curin >= 0) g_in[g_curin].tid = e->value < 0 ? -1 : e->value;
        } else if (e->code >= AXF && e->code <= AXL) {
            if (g_curin >= 0) {
                g_in[g_curin].v[AXI(e->code)] = e->value;
                g_in[g_curin].chg |= 1u << AXI(e->code);
            }
        }
        break;
    case EV_KEY:
        if (e->code == BTN_TOUCH || e->code == BTN_TOOL_FINGER || e->code == BTN_TOOL_DOUBLETAP ||
            e->code == BTN_TOOL_TRIPLETAP || e->code == BTN_TOOL_QUADTAP || e->code == BTN_TOOL_QUINTTAP)
            break; /* dihitung sendiri dari jumlah jari */
        if (g_nkq < 64) {
            g_kq[g_nkq].code = e->code;
            g_kq[g_nkq].val = e->value;
            g_nkq++;
        }
        break;
    default:
        break;
    }
}

static void set_rt(void)
{
#ifndef TFTEST
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = 2;
    if (syscall(SYS_sched_setscheduler, 0, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) < 0)
        setpriority(PRIO_PROCESS, 0, -10);
#endif
}

static void try_grab(int64_t t)
{
    if (XIOCTL(g_tsfd, EVIOCGRAB, 1) < 0) {
        logm("GAGAL mengambil alih layar (EVIOCGRAB): %s", strerror(errno));
        g_fatal = 2;
        return;
    }
    if (slots_active_now()) { /* ada jari mendarat barusan: lepas dulu, coba lagi nanti */
        XIOCTL(g_tsfd, EVIOCGRAB, 0);
        return;
    }
    for (int s = 0; s < g_ns; s++) g_map[s] = -1;
    g_phase = PH_RUN;
    hb_send('G');
    set_rt();
    snprintf(g_status, sizeof g_status, "aktif");
    logm("AKTIF: %s diambil alih, sentuhan lewat %s (%s)", g_ts.name, VNAME, g_vpath);
    state_write();
    (void)t;
}

/* ---------- pemeriksaan lewat dumpsys input ---------- */
static const char *find_section(const char *txt, const char *hdr)
{
    size_t hl = strlen(hdr);
    const char *p = txt;
    while (p && *p) {
        if (!strncmp(p, hdr, hl)) return p;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

static const char *section_end(const char *sec)
{
    const char *p = strchr(sec, '\n');
    while (p) {
        p++;
        if (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') return p;
        p = strchr(p, '\n');
    }
    return sec + strlen(sec);
}

typedef struct { const char *b, *e; int id; } Blk;

static int find_dev_block(const char *sec, const char *end, const char *name, Blk *out)
{
    const char *p = sec;
    int found = 0;
    size_t nl0 = strlen(name);
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        if (le - p > 9 && !strncmp(p, "  Device ", 9)) {
            char *ep;
            long id = strtol(p + 9, &ep, 10);
            if (ep != p + 9 && ep[0] == ':' && ep[1] == ' ') {
                const char *nm = ep + 2;
                const char *ne = le;
                while (ne > nm && (ne[-1] == '\r' || ne[-1] == ' ')) ne--;
                if ((size_t)(ne - nm) == nl0 && !strncmp(nm, name, nl0)) {
                    const char *bp = nl ? nl + 1 : end, *q = bp;
                    while (q < end) {
                        int deep = q[0] == ' ' && q[1] == ' ' && q[2] == ' ';
                        int empty = q[0] == '\n' || q[0] == '\r';
                        if (!deep && !empty) break;
                        const char *qn = memchr(q, '\n', (size_t)(end - q));
                        q = qn ? qn + 1 : end;
                    }
                    out->b = bp;
                    out->e = q;
                    out->id = (int)id;
                    found = 1;
                }
            }
        }
        p = nl ? nl + 1 : end;
    }
    return found;
}

static const char *SIGKEYS[] = {"Touch Input Mapper", "DeviceType:", "Viewport", "XScale:", "YScale:",
                                "XTranslate:", "YTranslate:", "OrientationAware:", "SurfaceOrientation:",
                                "IsExternal:", NULL};

static void line_trim(const char **b, const char **e)
{
    while (*b < *e && (**b == ' ' || **b == '\t')) (*b)++;
    while (*e > *b && ((*e)[-1] == ' ' || (*e)[-1] == '\r' || (*e)[-1] == '\t')) (*e)--;
}

static int block_has_line(const Blk *k, const char *l, size_t n)
{
    const char *p = k->b;
    while (p < k->e) {
        const char *nl = memchr(p, '\n', (size_t)(k->e - p));
        const char *b = p, *e = nl ? nl : k->e;
        line_trim(&b, &e);
        if ((size_t)(e - b) == n && !memcmp(b, l, n)) return 1;
        p = nl ? nl + 1 : k->e;
    }
    return 0;
}

static int verify_parse(const char *txt, char *why, size_t wl, int *vid)
{
    const char *sec = find_section(txt, "Input Reader State");
    if (!sec) { snprintf(why, wl, "bagian 'Input Reader State' tidak ada"); return V_NOTFOUND; }
    const char *end = section_end(sec);
    Blk ours, real;
    if (!find_dev_block(sec, end, VNAME, &ours)) { snprintf(why, wl, "layar virtual belum terdaftar di Android"); return V_NOTFOUND; }
    *vid = ours.id;
    const char *tm = memmem(ours.b, (size_t)(ours.e - ours.b), "Touch Input Mapper", 18);
    if (!tm) { snprintf(why, wl, "Android tidak menganggapnya layar sentuh"); return V_BAD; }
    const char *tme = memchr(tm, '\n', (size_t)(ours.e - tm));
    if (!tme) tme = ours.e;
    if (memmem(tm, (size_t)(tme - tm), "DISABLED", 8)) { snprintf(why, wl, "layar virtual tidak terhubung ke display (DISABLED)"); return V_BAD; }
    if (find_dev_block(sec, end, g_ts.name, &real)) {
        const char *p = real.b;
        while (p < real.e) {
            const char *nl = memchr(p, '\n', (size_t)(real.e - p));
            const char *b = p, *e = nl ? nl : real.e;
            line_trim(&b, &e);
            for (int i = 0; SIGKEYS[i]; i++) {
                if (memmem(b, (size_t)(e - b), SIGKEYS[i], strlen(SIGKEYS[i]))) {
                    if (!block_has_line(&ours, b, (size_t)(e - b))) {
                        snprintf(why, wl, "beda dengan layar asli: %.*s", (int)(e - b > 120 ? 120 : e - b), b);
                        return V_MISMATCH;
                    }
                    break;
                }
            }
            p = nl ? nl + 1 : real.e;
        }
        snprintf(why, wl, "ok (sama dengan %s)", g_ts.name);
    } else {
        snprintf(why, wl, "ok (layar asli tidak tampil di dumpsys, dibandingkan seadanya)");
    }
    return V_OK;
}

static int live_parse(const char *txt, int vid)
{
    const char *sec = find_section(txt, "Input Dispatcher State");
    if (!sec) return -1;
    const char *end = section_end(sec), *p = sec;
    int any = 0;
    while (p < end && (p = memmem(p, (size_t)(end - p), "deviceId=", 9))) {
        p += 9;
        char *ep;
        long id = strtol(p, &ep, 10);
        if (ep != p) {
            any = 1;
            if (id == vid) return 1;
        }
    }
    return any ? 0 : -1;
}

static void dump_finish(int timeout);

static int dump_start(int purpose)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        sigset_t ss;
        sigemptyset(&ss);
        sigprocmask(SIG_SETMASK, &ss, NULL);
        dup2(pfd[1], 1);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 2); }
        execl(P_DUMPSYS, "dumpsys", "input", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    if (!g_dump.buf) {
        g_dump.cap = 1u << 20;
        g_dump.buf = malloc(g_dump.cap);
        if (!g_dump.buf) { close(pfd[0]); kill(pid, SIGKILL); waitpid(pid, NULL, 0); return -1; }
    }
    g_dump.pid = pid;
    g_dump.fd = pfd[0];
    g_dump.len = 0;
    g_dump.start = now_us();
    g_dump.purpose = purpose;
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    ev.events = EPOLLIN;
    ev.data.u32 = TAG_DUMP;
    epoll_ctl(g_ep, EPOLL_CTL_ADD, pfd[0], &ev);
    return 0;
}

static void verify_result(const char *txt)
{
    char why[200] = "dumpsys gagal/timeout";
    int vid = -1;
    int r = txt ? verify_parse(txt, why, sizeof why, &vid) : V_NOTFOUND;
    if (r == V_OK) {
        g_vid = vid;
        snprintf(g_verify_txt, sizeof g_verify_txt, "%s", why);
        logm("Cek 1 OK: Android mengenali %s sebagai layar sentuh (id %d), %s", VNAME, vid, why);
        g_phase = PH_WAIT;
        g_wait_start = now_us();
        snprintf(g_status, sizeof g_status, "menunggu jari diangkat");
        state_write();
        if (!any_input()) try_grab(now_us());
        return;
    }
    if (r == V_NOTFOUND && ++g_vtries < 16) {
        g_verify_at = now_us() + 600000;
        return;
    }
    snprintf(g_verify_txt, sizeof g_verify_txt, "GAGAL: %s", why);
    logm("GAGAL cek 1: %s -> layar asli tidak diambil alih", why);
    g_fatal = 4;
}

static void live_result(const char *txt)
{
    int r = txt ? live_parse(txt, g_vid) : -1;
    if (r == 1) {
        g_live = 1;
        logm("Cek 2 OK: sentuhan dari %s diterima Android", VNAME);
    } else if (r < 0) {
        g_live = 2;
        logm("Cek 2: tidak bisa dipastikan (format dumpsys beda) - tetap lanjut");
    } else if (++g_live_fails >= 2) {
        logm("GAGAL cek 2: Android tidak menerima sentuhan dari layar virtual -> berhenti, layar asli dipakai lagi");
        g_fatal = 5;
    } else {
        logm("Cek 2 belum terlihat, diulang setelah sentuhan berikutnya");
    }
    state_write();
}

static void dump_finish(int timeout)
{
    if (!g_dump.pid) return;
    epoll_ctl(g_ep, EPOLL_CTL_DEL, g_dump.fd, NULL);
    close(g_dump.fd);
    if (timeout) kill(g_dump.pid, SIGKILL);
    waitpid(g_dump.pid, NULL, 0);
    g_dump.pid = 0;
    g_dump.buf[g_dump.len] = 0;
    const char *txt = timeout ? NULL : g_dump.buf;
    if (g_dump.purpose == DUMP_VERIFY) verify_result(txt);
    else live_result(txt);
    if (g_dump.cap > (1u << 20)) {
        free(g_dump.buf);
        g_dump.buf = NULL;
        g_dump.cap = 0;
    }
}

static void dump_read(void)
{
    for (;;) {
        if (g_dump.len + 65536 + 1 > g_dump.cap) {
            if (g_dump.cap < (8u << 20)) {
                char *nb = realloc(g_dump.buf, g_dump.cap * 2);
                if (nb) { g_dump.buf = nb; g_dump.cap *= 2; }
            }
            if (g_dump.len + 65536 + 1 > g_dump.cap) { /* terlalu besar: buang sisanya */
                char tmp[4096];
                ssize_t r = read(g_dump.fd, tmp, sizeof tmp);
                if (r > 0) continue;
                if (r == 0 || errno != EAGAIN) dump_finish(0);
                return;
            }
        }
        ssize_t r = read(g_dump.fd, g_dump.buf + g_dump.len, g_dump.cap - g_dump.len - 1);
        if (r > 0) { g_dump.len += (size_t)r; continue; }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && errno == EAGAIN) return;
        dump_finish(0);
        return;
    }
}

/* ---------- timer & tick ---------- */
static void on_timer(int64_t t)
{
    for (int o = 0; o < g_ns; o++) {
        OutS *c = &g_out[o];
        if (c->st == OP && c->dl <= t) {
            if (c->islong && !c->flick) recent_add(c);
            out_release(o);
        } else if (c->st == OT && c->dl <= t) {
            if (c->src >= 0 && g_in[c->src].tid >= 0 && g_map[c->src] == o) {
                if (confirm_due(c, t)) out_down(o, c->src, t);
            } else {
                c->st = OF;
                c->src = -1;
            }
        } else if (c->st == OA && c->spk && c->sdl <= t) {
            c->spk = 0; /* tidak ada frame lanjutan: jari memang pindah, kirim posisinya */
            if (c->src >= 0 && g_in[c->src].tid >= 0 && g_map[c->src] == o) {
                out_axes(o, g_in[c->src].v);
                kin(c, g_in[c->src].v[IX], g_in[c->src].v[IY], t);
            }
        }
    }
    sync_buttons();
    ob_flush();
    arm_timer();
    vlog_flush();
}

/* ---------- deteksi charger ---------- */
static char g_psy[8][540];
static int g_npsy;
static int64_t g_psy_scan;

static int psy_external(const char *type)
{
    static const char *T[] = {"Mains", "USB", "Wireless", "UPS", "Dock"};
    for (unsigned i = 0; i < sizeof T / sizeof T[0]; i++)
        if (!strncmp(type, T[i], strlen(T[i]))) return 1;
    return 0;
}

static void psy_scan(void)
{
    g_npsy = 0;
    DIR *d = opendir(P_PSY);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && g_npsy < 8) {
        if (e->d_name[0] == '.') continue;
        char p[540], b[64];
        snprintf(p, sizeof p, "%s/%s/type", P_PSY, e->d_name);
        if (read_file(p, b, sizeof b) <= 0 || !psy_external(trim(b))) continue;
        snprintf(g_psy[g_npsy], sizeof g_psy[0], "%s/%s/online", P_PSY, e->d_name);
        if (access(g_psy[g_npsy], R_OK) == 0) g_npsy++;
    }
    closedir(d);
}

/* charger/USB/wireless terhubung? Sama seperti Android: power_supply bertipe Mains/USB/Wireless
 * yang "online". Kalau tidak ada sama sekali, pakai status baterai. */
static int psy_plugged(int64_t t)
{
    char b[32], p[300];
    if (!g_psy_scan || t - g_psy_scan > 60000000) {
        psy_scan();
        g_psy_scan = t;
    }
    for (int i = 0; i < g_npsy; i++)
        if (read_file(g_psy[i], b, sizeof b) > 0 && atoi(b) > 0) return 1;
    if (g_npsy) return 0;
    snprintf(p, sizeof p, "%s/battery/status", P_PSY);
    return read_file(p, b, sizeof b) > 0 && (!strncmp(b, "Charging", 8) || !strncmp(b, "Full", 4));
}

static void cas_poll(int64_t t)
{
    int prev = g_chg;
    if (psy_plugged(t)) {
        g_chg = 1;
        g_chg_off_since = 0;
    } else if (g_chg) { /* dicabut: tunggu 2 kali cek (sekitar 2 detik) supaya tidak bolak-balik */
        if (!g_chg_off_since) g_chg_off_since = t;
        else if (t - g_chg_off_since >= 1900000) {
            g_chg = 0;
            g_chg_off_since = 0;
        }
    }
    int act = cas_active(), changed = g_chg != prev;
    if (act != g_cas_was) {
        g_cas_was = act;
        changed = 1;
        if (act) logm("Charger terhubung -> mode cas AKTIF (sentuhan baru dicek %d ms, loncatan posisi diredam)",
                      confirm_ms());
        else if (g_chg) logm("Mode cas dimatikan lewat pengaturan");
        else logm("Charger dilepas -> mode cas selesai, kembali normal");
    }
    if (changed) state_write();
}

static void on_tick(int64_t t)
{
    hb_send('h');
    vlog_flush();
    if (g_loops > 2500) {
        if (++g_spin >= 6) {
            logm("Loop terlalu cepat (%ld per 0,5 s) -> berhenti demi keamanan", g_loops);
            g_fatal = 7;
        }
    } else {
        g_spin = 0;
    }
    g_loops = 0;

    if (g_phase == PH_VERIFY && !g_dump.pid && g_verify_at && t >= g_verify_at) {
        g_verify_at = 0;
        if (dump_start(DUMP_VERIFY) < 0) verify_result(NULL);
    }
    if (g_phase == PH_WAIT) {
        if (!any_input()) try_grab(t);
        else if (t - g_wait_start > 20000000) {
            logm("Ada sentuhan nyangkut di layar asli > 20 detik, tetap diambil alih");
            for (int s = 0; s < g_ns; s++) g_in[s].ptid = g_in[s].tid;
            if (XIOCTL(g_tsfd, EVIOCGRAB, 1) == 0) {
                for (int s = 0; s < g_ns; s++) g_map[s] = -1;
                g_phase = PH_RUN;
                hb_send('G');
                set_rt();
                snprintf(g_status, sizeof g_status, "aktif");
                state_write();
            }
        }
    }
    static unsigned ticks;
    if (++ticks % 2 == 0) cas_poll(t); /* status charger dicek tiap 1 detik */
    if (g_phase == PH_RUN && !g_dropping) {
        for (int o = 0; o < g_ns; o++) {
            OutS *c = &g_out[o];
            if (c->st == OP && t - c->tpend > 1000000) { out_release(o); g_st.guard++; }
            else if (c->st == OT && t - c->dl > 1000000) { c->st = OF; c->src = -1; g_st.guard++; }
            else if (c->st == OA && (c->src < 0 || g_in[c->src].tid < 0 || g_map[c->src] != o)) { out_release(o); g_st.guard++; }
            else if (c->st == OA && g_cfg.stuck > 0 && t - c->tchg >= g_cfg.stuck * 1000000LL) {
                int s = c->src;
                logm("Sentuhan nyangkut %d detik di %d,%d -> dilepas paksa", g_cfg.stuck, c->lx, c->ly);
                out_release(o);
                g_map[s] = -2;
                g_st.stuck++;
                g_st_dirty = 1;
            }
        }
        sync_buttons();
        ob_flush();
        arm_timer();
        if (g_live == 0 && g_live_at && t >= g_live_at && !g_dump.pid) {
            g_live_at = 0;
            if (dump_start(DUMP_LIVE) < 0) live_result(NULL);
        }
    }
    if (g_dump.pid && t - g_dump.start > 8000000) dump_finish(1);
    if (g_verbose_until && t >= g_verbose_until) {
        g_verbose_until = 0;
        logm("Mode pantau selesai");
    }
    if (g_st_dirty && t - g_st_written > 2000000) stat_write(t);
    static int64_t lastrot;
    if (t - lastrot > 60000000) {
        lastrot = t;
        log_rotate_if_big(1L << 20);
    }
}

static void apply_cfg(const Cfg *c)
{
    g_cfg = *c;
}

static void on_signal(void)
{
    struct signalfd_siginfo si;
    while (read(g_sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
        if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
            g_quit = 1;
        } else if (si.ssi_signo == SIGHUP) {
            Cfg c;
            cfg_load(&c);
            if (!c.bridge) {
                logm("Pengaturan: BRIDGE=0 -> berhenti");
                g_quit = 1;
            } else {
                apply_cfg(&c);
                logm("Pengaturan dimuat ulang: jeda %d ms, tap %d ms, ghost %s (%d ms), macet %s, scroll cepat %s, "
                     "mode cas %s (%d ms)", c.hold, c.tap, ghost_name(c.ghost), c.gms, c.stuck ? "on" : "off",
                     c.flick ? "on" : "off", c.cas ? "on" : "off", c.casms);
                state_write();
            }
        } else if (si.ssi_signo == SIGUSR2) {
            int was = verbose();
            g_verbose_until = now_us() + 120000000;
            if (!was) logm("Mode pantau: tiap sentuhan, sambungan, dan ghost dicatat satu per satu");
        }
    }
}

static void bridge_cleanup(void)
{
    if (g_vfd >= 0) {
        if (g_phase == PH_RUN) {
            for (int o = 0; o < g_ns; o++) {
                if (g_out[o].st == OA || g_out[o].st == OP) out_release(o);
                else g_out[o].st = OF;
            }
            sync_buttons();
            ob_flush();
        }
        XIOCTL(g_vfd, UI_DEV_DESTROY, 0);
        close(g_vfd);
        g_vfd = -1;
    }
    if (g_tsfd >= 0) {
        XIOCTL(g_tsfd, EVIOCGRAB, 0);
        close_input(g_tsfd);
        g_tsfd = -1;
    }
    if (g_dump.pid) {
        kill(g_dump.pid, SIGKILL);
        waitpid(g_dump.pid, NULL, 0);
        g_dump.pid = 0;
    }
    stat_write(now_us());
}

static int bridge_main(int hbfd)
{
    g_hbfd = hbfd;
    g_reopen = 0;
    g_since = (long)time(NULL);
    cfg_load(&g_cfg);
    stat_load();
    snprintf(g_status, sizeof g_status, "mencari layar sentuh");

    int score = -1;
    for (int i = 0; i < 20 && score < 0; i++) {
        score = find_touch(&g_ts, g_cfg.dev, 0);
        if (score < 0) sleep(1);
    }
    if (score < 0) {
        logm("GAGAL: layar sentuh multi-touch tidak ditemukan");
        return 2;
    }
    if (!tbit(g_ts.abs, ABS_MT_SLOT) || !tbit(g_ts.abs, ABS_MT_TRACKING_ID) || g_ts.nslots < 1) {
        logm("GAGAL: %s memakai protokol multi-touch A (tanpa slot) - tidak didukung", g_ts.name);
        return 2;
    }
    g_ns = g_ts.nslots > MAXSL ? MAXSL : g_ts.nslots;
    g_xmin = g_ts.ai[ABS_MT_POSITION_X].minimum;
    g_xmax = g_ts.ai[ABS_MT_POSITION_X].maximum;
    g_ymin = g_ts.ai[ABS_MT_POSITION_Y].minimum;
    g_ymax = g_ts.ai[ABS_MT_POSITION_Y].maximum;
    double W = g_xmax - g_xmin + 1, H = g_ymax - g_ymin + 1;
    double ref = W < H ? W : H;
    if (ref < 100) ref = 100;
    g_base = 0.08 * ref;
    g_cap = 0.35 * ref;
    g_travel_long = 0.04 * ref;
    g_blip_move = 0.02 * ref;
    g_confirm_move = 0.03 * ref;
    g_near_r = 0.12 * ref;
    g_flick_disp = 0.12 * ref;
    g_flick_v = 0.0003 * ref; /* unit/ms: 0,32 px/ms di layar 1080 */
    g_jump = 0.12 * ref;      /* gerak > 12% per frame di awal sentuhan = loncatan, bukan geser jari */
    g_spike_r = 0.08 * ref;   /* posisi meloncat > 8% dalam satu frame lalu kembali = derau */
    for (int a = 0; a < NAX; a++) g_hasax[a] = tbit(g_ts.abs, AXF + a);
    g_has_btn_touch = 1;
    if (tbit(g_ts.key, BTN_TOOL_DOUBLETAP)) g_toolmode = 2;
    else if (tbit(g_ts.key, BTN_TOOL_FINGER)) g_toolmode = 1;
    for (int s = 0; s < MAXSL; s++) {
        g_in[s].tid = g_in[s].ptid = -1;
        g_map[s] = -1;
        g_out[s].st = OF;
        g_out[s].src = -1;
    }

    g_tsfd = open_input(g_ts.path);
    if (g_tsfd < 0) {
        logm("GAGAL membuka %s: %s", g_ts.path, strerror(errno));
        return 2;
    }
    int clk = CLOCK_MONOTONIC;
    XIOCTL(g_tsfd, EVIOCSCLOCKID, &clk);
    resync();
    for (int s = 0; s < g_ns; s++) { g_in[s].ptid = g_in[s].tid; g_in[s].chg = 0; }

    devcfg_prepare(&g_ts);
    g_vfd = vdev_create(&g_ts, g_ns);
    if (g_vfd < 0) {
        close_input(g_tsfd);
        g_tsfd = -1;
        return 2;
    }
    logm("Layar asli: %s (%s) %d jari, %dx%d | virtual: %s (%s) | IDC: %s", g_ts.name, g_ts.path, g_ns,
         g_xmax - g_xmin + 1, g_ymax - g_ymin + 1, VNAME, g_vpath, g_idc_src[0] ? g_idc_src : "bawaan");
    logm("Pengaturan: jeda %d ms, tap %d ms, ghost %s (%d ms), macet %s, scroll cepat %s, mode cas %s (%d ms)",
         g_cfg.hold, g_cfg.tap, ghost_name(g_cfg.ghost), g_cfg.gms, g_cfg.stuck ? "on" : "off",
         g_cfg.flick ? "on" : "off", g_cfg.cas ? "on" : "off", g_cfg.casms);

    g_ep = epoll_create1(EPOLL_CLOEXEC);
    g_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    g_tickfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGHUP); sigaddset(&ss, SIGUSR2);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    g_sigfd = signalfd(-1, &ss, SFD_NONBLOCK | SFD_CLOEXEC);
    if (g_ep < 0 || g_tfd < 0 || g_tickfd < 0 || g_sigfd < 0) {
        logm("GAGAL setup epoll/timer: %s", strerror(errno));
        bridge_cleanup();
        return 7;
    }
    struct itimerspec tick;
    memset(&tick, 0, sizeof tick);
    tick.it_value.tv_nsec = 500000000;
    tick.it_interval.tv_nsec = 500000000;
    timerfd_settime(g_tickfd, 0, &tick, NULL);
    struct epoll_event ev;
    memset(&ev, 0, sizeof ev);
    int er = 0;
    ev.events = EPOLLIN | EPOLLWAKEUP; ev.data.u32 = TAG_TS;
    if (epoll_ctl(g_ep, EPOLL_CTL_ADD, g_tsfd, &ev) < 0) {
        ev.events = EPOLLIN; /* tanpa wakelock */
        er |= epoll_ctl(g_ep, EPOLL_CTL_ADD, g_tsfd, &ev);
    }
    ev.events = EPOLLIN; ev.data.u32 = TAG_TIMER; er |= epoll_ctl(g_ep, EPOLL_CTL_ADD, g_tfd, &ev);
    ev.events = EPOLLIN; ev.data.u32 = TAG_TICK; er |= epoll_ctl(g_ep, EPOLL_CTL_ADD, g_tickfd, &ev);
    ev.events = EPOLLIN; ev.data.u32 = TAG_SIG; er |= epoll_ctl(g_ep, EPOLL_CTL_ADD, g_sigfd, &ev);
    if (er < 0) {
        logm("GAGAL epoll_ctl: %s", strerror(errno));
        bridge_cleanup();
        return 7;
    }

    g_t0 = now_us();
    g_phase = PH_VERIFY;
    g_verify_at = g_t0 + 500000;
    snprintf(g_status, sizeof g_status, "memeriksa layar virtual");
    state_write();

    while (!g_fatal && !g_quit) {
        struct epoll_event evs[8];
        int n = epoll_wait(g_ep, evs, 8, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            logm("epoll_wait: %s", strerror(errno));
            g_fatal = 7;
            break;
        }
        g_loops++;
        for (int i = 0; i < n && !g_fatal; i++) {
            uint32_t tag = evs[i].data.u32;
            if (tag == TAG_TS) {
                if (evs[i].events & (EPOLLERR | EPOLLHUP)) {
                    logm("Layar sentuh asli error/hilang");
                    g_fatal = 6;
                    break;
                }
                struct kev buf[64];
                for (;;) {
                    ssize_t r = read(g_tsfd, buf, sizeof buf);
                    if (r < 0) {
                        if (errno == EINTR) continue;
                        if (errno != EAGAIN) { logm("Baca layar asli gagal: %s", strerror(errno)); g_fatal = 6; }
                        break;
                    }
                    if (r == 0) break;
                    int k = (int)(r / (ssize_t)sizeof(struct kev));
                    for (int j = 0; j < k && !g_fatal; j++) in_event(&buf[j]);
                    if (g_fatal) break;
                }
            } else if (tag == TAG_TIMER) {
                uint64_t x;
                if (read(g_tfd, &x, sizeof x) > 0 && g_phase == PH_RUN) on_timer(now_us());
            } else if (tag == TAG_TICK) {
                uint64_t x;
                if (read(g_tickfd, &x, sizeof x) > 0) on_tick(now_us());
            } else if (tag == TAG_SIG) {
                on_signal();
            } else if (tag == TAG_DUMP) {
                dump_read();
            }
        }
    }
    int rc = g_fatal ? g_fatal : 0;
    snprintf(g_status, sizeof g_status, rc ? "berhenti (kode %d)" : "berhenti", rc);
    bridge_cleanup();
    logm("Bridge berhenti%s, layar asli dipakai lagi", rc ? " (ada masalah)" : "");
    state_write();
    return rc;
}

/* ================= supervisor / penjaga ================= */
static void super_state(const char *status, pid_t child, int restarts)
{
    char b[512], p[300];
    int n = snprintf(b, sizeof b, "pid=%d\nchild=%d\nstatus=%s\nrestarts=%d\n", (int)getpid(), (int)child, status, restarts);
    runpath(p, sizeof p, "super");
    if (n > 0) write_atomic(p, b, (size_t)n);
}

static void notify(const char *msg)
{
    logm("Notifikasi: %s", msg);
#ifndef TFTEST
    pid_t p = fork();
    if (p == 0) {
        if (fork() == 0) {
            setsid();
            sigset_t ss;
            sigemptyset(&ss);
            sigprocmask(SIG_SETMASK, &ss, NULL);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); }
            char cmd[900];
            snprintf(cmd, sizeof cmd,
                     "cmd notification post -S bigtext -t TouchFix touchfix '%s' || "
                     "su 2000 -c \"cmd notification post -S bigtext -t TouchFix touchfix '%s'\"; "
                     "cmd vibrator vibrate -f 400 touchfix || cmd vibrator vibrate 400 touchfix",
                     msg, msg);
            execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (p > 0) waitpid(p, NULL, 0);
#endif
}

static pid_t pid_alive(pid_t p)
{
    if (p <= 1) return 0;
    if (kill(p, 0) < 0 && errno == ESRCH) return 0;
    char path[64], cl[512];
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)p);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, cl, sizeof cl - 1);
    close(fd);
    if (n <= 0) return 0;
    if (!memmem(cl, (size_t)n, "tfbridge", 8)) return 0;
    return p;
}

static pid_t super_pid(void)
{
    char b[64], p[300];
    runpath(p, sizeof p, "super.pid");
    if (read_file(p, b, sizeof b) <= 0) return 0;
    return pid_alive((pid_t)atoi(b));
}

/* tidur yang bisa dibangunkan sinyal stop; 1 = diminta berhenti */
static int sleep_sig(int sigfd, int ms)
{
    int64_t end = now_us() + (int64_t)ms * 1000;
    for (;;) {
        int64_t left = (end - now_us()) / 1000;
        if (left <= 0) return 0;
        struct pollfd pf = {sigfd, POLLIN, 0};
        if (poll(&pf, 1, (int)left) > 0) {
            struct signalfd_siginfo si;
            while (read(sigfd, &si, sizeof si) == (ssize_t)sizeof si)
                if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) return 1;
        }
    }
}

typedef struct {
    int stop, emerg, watchdog;
} WatchRes;

static int watch_child(pid_t pid, int hbfd, int sigfd, KeyCtx *keys, WatchRes *wr)
{
    struct pollfd pf[10];
    int vup = 0, vdn = 0, grabbed = 0, status = 0;
    int64_t last_hb = now_us(), kill_at = 0, combo0 = 0;
    for (;;) {
        int nf = 0;
        pf[nf].fd = hbfd; pf[nf].events = POLLIN; pf[nf].revents = 0; nf++;
        pf[nf].fd = sigfd; pf[nf].events = POLLIN; pf[nf].revents = 0; nf++;
        for (int i = 0; i < keys->n; i++) { pf[nf].fd = keys->fds[i]; pf[nf].events = POLLIN; pf[nf].revents = 0; nf++; }
        poll(pf, (nfds_t)nf, 250);
        int64_t t = now_us();
        if (pf[0].revents & POLLIN) {
            char b[64];
            ssize_t r = read(hbfd, b, sizeof b);
            if (r > 0) {
                for (ssize_t i = 0; i < r; i++) {
                    if (b[i] == 'G') grabbed = 1;
                    else if (b[i] == 'U') grabbed = 0;
                }
                last_hb = t;
            } else if (r == 0) {
                hbfd = -1;
            }
        } else if (pf[0].revents & (POLLHUP | POLLERR)) {
            hbfd = -1;
        }
        if (pf[1].revents & POLLIN) {
            struct signalfd_siginfo si;
            while (read(sigfd, &si, sizeof si) == (ssize_t)sizeof si) {
                if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
                    wr->stop = 1;
                    kill(pid, SIGTERM);
                    kill_at = t + 2500000;
                } else if (si.ssi_signo == SIGHUP || si.ssi_signo == SIGUSR2) {
                    kill(pid, (int)si.ssi_signo);
                }
            }
        }
        for (int i = 0; i < keys->n; i++) {
            if (!(pf[2 + i].revents & POLLIN)) continue;
            struct kev kb[32];
            ssize_t r;
            while ((r = read(keys->fds[i], kb, sizeof kb)) > 0) {
                for (int j = 0; j < (int)(r / (ssize_t)sizeof(struct kev)); j++) {
                    if (kb[j].type != EV_KEY) continue;
                    if (kb[j].code == KEY_VOLUMEUP) vup = kb[j].value != 0;
                    if (kb[j].code == KEY_VOLUMEDOWN) vdn = kb[j].value != 0;
                }
            }
        }
        if (vup && vdn) {
            if (!combo0) combo0 = t;
            else if (t - combo0 >= 3000000 && !wr->emerg) {
                wr->emerg = 1;
                logm("DARURAT: Vol+ dan Vol- ditahan 3 detik -> TouchFix dimatikan");
                kill(pid, SIGTERM);
                kill_at = t + 2000000;
            }
        } else {
            combo0 = 0;
        }
        if (grabbed && !wr->stop && !wr->emerg && t - last_hb > 3000000) {
            logm("Watchdog: bridge tidak merespons %lld ms -> dihentikan paksa", (long long)((t - last_hb) / 1000));
            kill(pid, SIGKILL);
            grabbed = 0;
            wr->watchdog = 1;
        }
        if (kill_at && t > kill_at) {
            kill(pid, SIGKILL);
            kill_at = 0;
        }
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) return status;
        if (w < 0 && errno == ECHILD) return 0;
    }
}

static int supervise(void)
{
    char pp[300], b[32];
    mkdir(P_RUN, 0755);
    log_open();
    log_rotate_if_big(200L * 1024);
    g_reopen = 1;
    runpath(pp, sizeof pp, "super.pid");
    int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    write_atomic(pp, b, (size_t)n);

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM); sigaddset(&ss, SIGINT); sigaddset(&ss, SIGHUP); sigaddset(&ss, SIGUSR2);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    int sigfd = signalfd(-1, &ss, SFD_NONBLOCK | SFD_CLOEXEC);

    KeyCtx *keys = calloc(1, sizeof *keys);
    if (keys) scan_inputs(key_cb, keys);
    logm("=== TouchFix Universal %s mulai (pid %d) | tombol darurat: %s ===", VERSION, (int)getpid(),
         keys && keys->n ? "Vol+ & Vol- tahan 3 detik" : "TIDAK ADA (tombol volume tidak ditemukan)");

    int crashes = 0, verify_retry = 0, restarts = 0;
    int64_t crash_t[8];
    memset(crash_t, 0, sizeof crash_t);
    for (;;) {
        Cfg c;
        cfg_load(&c);
        if (!c.bridge) {
            logm("TouchFix dimatikan di pengaturan (BRIDGE=0)");
            super_state("mati (BRIDGE=0)", 0, restarts);
            break;
        }
        int hb[2];
        if (pipe2(hb, O_CLOEXEC) < 0) { logm("pipe: %s", strerror(errno)); break; }
        pid_t pid = fork();
        if (pid < 0) { logm("fork: %s", strerror(errno)); close(hb[0]); close(hb[1]); break; }
        if (pid == 0) {
            close(hb[0]);
            close(sigfd);
            if (keys) for (int i = 0; i < keys->n; i++) close_input(keys->fds[i]);
            _exit(bridge_main(hb[1]));
        }
        close(hb[1]);
        fcntl(hb[0], F_SETFL, O_NONBLOCK);
        super_state("berjalan", pid, restarts);
        WatchRes wr = {0, 0, 0};
        KeyCtx none;
        memset(&none, 0, sizeof none);
        int st = watch_child(pid, hb[0], sigfd, keys ? keys : &none, &wr);
        close(hb[0]);
        if (wr.stop) { super_state("dihentikan", 0, restarts); break; }
        if (wr.emerg) {
            cfg_set("BRIDGE", "0");
            super_state("mati (tombol darurat)", 0, restarts);
            notify("TouchFix dimatikan (tombol darurat). Nyalakan lagi: su -c touchfix on");
            break;
        }
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (!wr.watchdog && code == 0) { super_state("berhenti", 0, restarts); break; }
        if (code == 2) { super_state("berhenti: perangkat tidak didukung (lihat log)", 0, restarts); break; }
        if (code == 4) {
            if (!verify_retry++) {
                logm("Cek 1 gagal, dicoba sekali lagi 20 detik lagi");
                super_state("cek gagal, mencoba lagi", 0, restarts);
                if (sleep_sig(sigfd, getenv("TOUCHFIX_RETRY_MS") ? atoi(getenv("TOUCHFIX_RETRY_MS")) : 20000)) break;
                restarts++;
                continue;
            }
            super_state("gagal: Android tidak menerima layar virtual (lihat log)", 0, restarts);
            notify("TouchFix gagal: layar virtual tidak cocok dengan Android. Layar tetap normal.");
            break;
        }
        if (code == 5) {
            cfg_set("BRIDGE", "0");
            super_state("gagal: sentuhan virtual tidak sampai ke Android (dimatikan)", 0, restarts);
            notify("TouchFix dimatikan otomatis: sentuhan virtual tidak diterima Android. Layar kembali normal.");
            break;
        }
        int64_t t = now_us();
        crash_t[crashes % 8] = t;
        crashes++;
        int recent = 0;
        for (int i = 0; i < 8; i++)
            if (crash_t[i] && t - crash_t[i] < 600000000LL) recent++;
        if (WIFSIGNALED(st)) logm("Bridge mati oleh sinyal %d", WTERMSIG(st));
        else logm("Bridge keluar dengan kode %d", code);
        if (recent >= 5) {
            logm("Terlalu sering berhenti (%d kali dalam 10 menit) -> TouchFix tidak dijalankan lagi sampai reboot", recent);
            super_state("berhenti: terlalu sering error (lihat log)", 0, restarts);
            notify("TouchFix berhenti karena error berulang. Layar kembali normal. Cek: su -c touchfix log");
            break;
        }
        int wait_ms = 1000 << (recent > 4 ? 4 : recent);
        super_state("restart setelah error", 0, restarts);
        if (sleep_sig(sigfd, wait_ms)) break;
        restarts++;
    }
    unlink(pp);
    free(keys);
    logm("=== TouchFix supervisor selesai ===");
    return 0;
}

/* ================= perintah ================= */
static void clean_env(void)
{
    unsetenv("LD_PRELOAD");
    unsetenv("LD_LIBRARY_PATH");
    setenv("PATH", "/system/bin:/system/xbin:/vendor/bin:/bin:/usr/bin", 1);
}

static void daemonize(void)
{
    pid_t p = fork();
    if (p < 0) exit(1);
    if (p > 0) _exit(0);
    setsid();
    p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    if (chdir("/") < 0) { /* abaikan */ }
    umask(022);
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
        dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
        if (dn > 2) close(dn);
    }
}

static int cmd_start(int argc, char **argv)
{
    int fg = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-f")) fg = 1;
        else if (!strcmp(argv[i], "-z") && i + 1 < argc) g_tz = parse_tz(argv[++i]);
    }
    mkdir(P_RUN, 0755);
    pid_t p = super_pid();
    if (p > 0) { printf("TouchFix sudah berjalan (pid %d).\n", (int)p); return 0; }
    Cfg c;
    cfg_load(&c);
    if (!c.bridge) { printf("TouchFix sedang dimatikan (BRIDGE=0). Nyalakan: su -c 'touchfix on'\n"); return 0; }
    char tzs[16], pz[300];
    int n = snprintf(tzs, sizeof tzs, "%ld\n", g_tz);
    runpath(pz, sizeof pz, "tz");
    write_atomic(pz, tzs, (size_t)n);
    clean_env();
    if (fg) g_fg = 1;
    else daemonize();
    return supervise();
}

static int cmd_stop(void)
{
    char b[2048], p[300], v[32];
    pid_t sp = super_pid();
    runpath(p, sizeof p, "state");
    read_file(p, b, sizeof b);
    kv(b, "pid", v, sizeof v);
    pid_t bp = pid_alive((pid_t)atoi(v));
    if (!sp && !bp) { printf("TouchFix tidak sedang berjalan.\n"); return 0; }
    if (sp) kill(sp, SIGTERM);
    else kill(bp, SIGTERM);
    for (int i = 0; i < 50; i++) {
        usleep(100000);
        if (!pid_alive(sp) && !pid_alive(bp)) break;
    }
    if (pid_alive(bp)) kill(bp, SIGKILL);
    if (pid_alive(sp)) kill(sp, SIGKILL);
    printf("TouchFix berhenti. Layar memakai jalur asli lagi.\n");
    return 0;
}

static int cmd_signal(int sig, const char *msg)
{
    pid_t sp = super_pid();
    if (!sp) { printf("TouchFix tidak sedang berjalan (pengaturan tersimpan, berlaku saat dinyalakan).\n"); return 0; }
    kill(sp, sig);
    if (msg) printf("%s\n", msg);
    return 0;
}

static void load_tz(void)
{
    char b[32], p[300];
    runpath(p, sizeof p, "tz");
    if (read_file(p, b, sizeof b) > 0) g_tz = atol(b);
}

static int cmd_live(int sec)
{
    if (sec <= 0 || sec > 600) sec = 60;
    pid_t sp = super_pid();
    if (!sp) { printf("TouchFix tidak sedang berjalan.\n"); return 1; }
    int fd = open(P_LOG, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) lseek(fd, 0, SEEK_END);
    kill(sp, SIGUSR2);
    printf("Pantau %d detik (Ctrl+C untuk berhenti). Geser/tahan layar seperti biasa...\n", sec);
    fflush(stdout);
    int64_t end = now_us() + (int64_t)sec * 1000000, renew = now_us() + 60000000;
    char buf[4096];
    while (now_us() < end) {
        if (now_us() >= renew) { /* mode pantau di bridge berlaku 120 detik: perpanjang */
            kill(sp, SIGUSR2);
            renew += 60000000;
        }
        if (fd >= 0) {
            ssize_t r;
            while ((r = read(fd, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)r, stdout);
            fflush(stdout);
        }
        usleep(200000);
    }
    if (fd >= 0) close(fd);
    return 0;
}

static void print_stat_lines(const char *s, int detail)
{
    long total = kvl(s, "total"), st = kvl(s, "stitch"), stt = kvl(s, "stitch_tap"), near = kvl(s, "near");
    long gseen = kvl(s, "gseen"), gdrop = kvl(s, "gdrop"), stuck = kvl(s, "stuck");
    printf("Sentuhan    : %ld\n", total);
    printf("Disambung   : %ld (tahan/geser) + %ld (tap)", st, stt);
    if (total > 0) printf("  = %.1f%% sentuhan", 100.0 * (double)(st + stt) / (double)total);
    printf("\n");
    printf("Putus>jeda  : %ld (terlalu lama, tidak tersambung)\n", near);
    long casg = kvl(s, "casg"), spike = kvl(s, "spike");
    printf("Ghost       : %ld terdeteksi, %ld dibuang", gseen, gdrop);
    if (casg) printf(" (%ld saat dicas)", casg);
    printf("\n");
    if (spike || detail) printf("Loncatan    : %ld posisi meloncat diredam\n", spike);
    if (stuck) printf("Nyangkut    : %ld dilepas paksa\n", stuck);
    if (!detail) return;
    printf("Scroll cepat: %ld usapan dilepas tanpa jeda\n", kvl(s, "flick"));
    long g[8], mx = 1;
    for (int i = 0; i < 8; i++) {
        char k[8];
        snprintf(k, sizeof k, "g%d", i);
        g[i] = kvl(s, k);
        if (g[i] > mx) mx = g[i];
    }
    printf("\nLama putus yang disambung (ms):\n");
    for (int i = 0; i < 8; i++) {
        int bar = (int)(g[i] * 24 / mx);
        printf("  %-8s %6ld ", GAPLBL[i], g[i]);
        for (int j = 0; j < bar; j++) putchar('#');
        putchar('\n');
    }
    long n0 = kvl(s, "n0"), n1 = kvl(s, "n1"), n2 = kvl(s, "n2");
    int hold = (int)kvl(s, "hold");
    if (near) printf("Putus > jeda: %ld lewat <40ms, %ld lewat 40-100ms, %ld lewat >100ms\n", n0, n1, n2);
    printf("\nSaran: ");
    long sum = st + stt;
    if (n0 + n1 >= 5 && (n0 + n1) * 4 >= sum && hold < 200)
        printf("banyak putus sedikit lebih lama dari jeda -> naikkan: su -c 'touchfix jeda %d'\n", hold + 40 > 200 ? 200 : hold + 40);
    else if (sum >= 30 && g[5] + g[6] + g[7] == 0 && g[4] * 20 < sum && hold > 50)
        printf("hampir semua putus < 60 ms -> jeda bisa diturunkan agar lepas jari lebih cepat: su -c 'touchfix jeda 60'\n");
    else if (sum == 0 && total > 50)
        printf("belum ada sentuhan putus yang tertangkap. Coba tes Pointer location / main game, lalu cek lagi.\n");
    else
        printf("pengaturan sekarang sudah pas.\n");
}

static int cmd_stat(void)
{
    char s[2048], p[300];
    runpath(p, sizeof p, "stat");
    if (read_file(p, s, sizeof s) <= 0) { printf("Belum ada statistik (TouchFix belum aktif sejak boot).\n"); return 0; }
    load_tz();
    time_t since = (time_t)kvl(s, "since") + g_tz;
    struct tm tm;
    gmtime_r(&since, &tm);
    printf("Statistik sejak %02d-%02d %02d:%02d (direset saat reboot)\n\n", tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
    print_stat_lines(s, 1);
    return 0;
}

/* Mode charger chip FocalTech (fts_charger_mode): kernel menyalakannya sendiri saat dicas.
 * Hanya DIBACA untuk info di status, tidak pernah diubah. */
static int chip_charger(const char *st, char *out, size_t n)
{
    char node[600] = "", b[256], dv[128];
    const char *e = getenv("TOUCHFIX_CHGNODE");
    if (e) {
        snprintf(node, sizeof node, "%s", e);
    } else {
        kv(st, "dev", dv, sizeof dv);
        const char *ev = strrchr(dv, '/');
        if (ev) {
            snprintf(node, sizeof node, "/sys/class/input/%s/device/device/fts_charger_mode", ev + 1);
            if (access(node, R_OK)) node[0] = 0;
        }
        DIR *d = node[0] ? NULL : opendir("/sys/bus/i2c/devices");
        if (d) {
            struct dirent *de;
            while ((de = readdir(d))) {
                if (de->d_name[0] == '.') continue;
                snprintf(node, sizeof node, "/sys/bus/i2c/devices/%s/fts_charger_mode", de->d_name);
                if (!access(node, R_OK)) break;
                node[0] = 0;
            }
            closedir(d);
        }
    }
    if (!node[0] || read_file(node, b, sizeof b) <= 0) return 0;
    int reg = -1, on;
    const char *r = strstr(b, "0x8B)");
    if (r) {
        r += 5;
        while (*r == ':' || *r == '=' || *r == ' ') r++;
        if (isdigit((unsigned char)*r)) reg = atoi(r);
    }
    if (reg >= 0) on = reg != 0;
    else if (strstr(b, "Mode:On")) on = 1;
    else if (strstr(b, "Mode:Off")) on = 0;
    else if (b[0] == '0' || b[0] == '1') on = b[0] == '1';
    else return 0;
    if (reg >= 0) snprintf(out, n, "%s (register 0x8B=%d)", on ? "ON" : "off", reg);
    else snprintf(out, n, "%s", on ? "ON" : "off");
    return 1;
}

static int cmd_status(void)
{
    Cfg c;
    cfg_load(&c);
    char st[2048], su[512], sta[2048], p[300], v[200];
    runpath(p, sizeof p, "state"); read_file(p, st, sizeof st);
    runpath(p, sizeof p, "super"); read_file(p, su, sizeof su);
    runpath(p, sizeof p, "stat"); read_file(p, sta, sizeof sta);
    pid_t sp = super_pid();
    char phase[32], vs[200];
    kv(st, "phase", phase, sizeof phase);
    printf("TouchFix Universal %s\n", VERSION);
    printf("------------------------------------------\n");
    if (!c.bridge) {
        kv(su, "status", vs, sizeof vs);
        printf("Status      : MATI%s%s%s\n", vs[0] ? " (" : "", vs, vs[0] ? ")" : "");
        printf("              nyalakan: su -c 'touchfix on'\n");
    } else if (!sp) {
        kv(su, "status", vs, sizeof vs);
        printf("Status      : TIDAK BERJALAN%s%s%s\n", vs[0] ? " - " : "", vs, "");
        printf("              jalankan: su -c 'touchfix on'  | lihat: su -c 'touchfix log'\n");
    } else if (!strcmp(phase, "run")) {
        printf("Status      : AKTIF (sentuhan lewat layar virtual)\n");
    } else {
        kv(st, "status", vs, sizeof vs);
        printf("Status      : %s...\n", vs[0] ? vs : "memulai");
    }
    if (st[0]) {
        char dn[128], dv[128], sl[16], rs[32], vd[64], vid[16];
        kv(st, "devname", dn, sizeof dn); kv(st, "dev", dv, sizeof dv); kv(st, "slots", sl, sizeof sl);
        kv(st, "res", rs, sizeof rs); kv(st, "vdev", vd, sizeof vd); kv(st, "vid", vid, sizeof vid);
        printf("Layar asli  : %s (%s), %s jari, %s\n", dn, dv, sl, rs);
        printf("Layar virt. : %s (%s), id Android %s\n", VNAME, vd, vid);
        kv(st, "verify", v, sizeof v);
        printf("Cek Android : %s\n", v);
        kv(st, "live", v, sizeof v);
        printf("Cek sentuh  : %s\n", v);
        if (sp && kvl(st, "ghost_auto")) printf("Ghost       : terdeteksi -> filter ghost aktif otomatis\n");
    }
    printf("Pengaturan  : jeda %d ms | tap %d ms | ghost %s (%d ms)\n", c.hold, c.tap, ghost_name(c.ghost), c.gms);
    printf("              scroll cepat %s | macet %s\n", c.flick ? "on" : "off", c.stuck ? "on" : "off");
    if (c.stuck) printf("              lepas paksa setelah %d detik diam\n", c.stuck);
    printf("Mode cas    : %s", c.cas ? "on" : "off");
    if (c.cas) printf(", filter %d ms saat dicas", c.casms);
    if (sp && st[0] && !strcmp(phase, "run"))
        printf(" | %s", kvl(st, "chg") ? (c.cas ? "SEDANG DICAS -> aktif" : "sedang dicas") : "tidak dicas");
    printf("\n");
    char chip[64];
    if (chip_charger(st, chip, sizeof chip)) printf("Chip layar  : mode charger %s\n", chip);
    if (sta[0]) {
        printf("------------------------------------------\n");
        print_stat_lines(sta, 0);
    }
    printf("------------------------------------------\n");
    printf("Darurat     : tahan Vol+ & Vol- 3 detik = TouchFix mati\n");
    printf("Bantuan     : su -c 'touchfix help'\n");
    return 0;
}

static int cmd_probe(int quiet)
{
    Dev d;
    int s = find_touch(&d, NULL, !quiet);
    int uin = !access("/dev/uinput", F_OK) || !access("/dev/input/uinput", F_OK) || !access("/dev/misc/uinput", F_OK);
#ifdef TFTEST
    uin = 1;
#endif
    if (quiet) return (s >= 0 && d.nslots > 0 && uin) ? 0 : 1;
    if (s < 0) { printf("Layar sentuh multi-touch TIDAK ditemukan.\n"); return 1; }
    printf("Layar sentuh: %s (%s)\n", d.name, d.path);
    printf("  bus 0x%02x, vendor %04x, product %04x\n", d.id.bustype, d.id.vendor, d.id.product);
    printf("  jari maks : %d %s\n", d.nslots, d.nslots ? "(protokol B, didukung)" : "(protokol A, TIDAK didukung)");
    printf("  X %d..%d  Y %d..%d\n", d.ai[ABS_MT_POSITION_X].minimum, d.ai[ABS_MT_POSITION_X].maximum,
           d.ai[ABS_MT_POSITION_Y].minimum, d.ai[ABS_MT_POSITION_Y].maximum);
    printf("  langsung  : %s\n", tbit(d.prop, INPUT_PROP_DIRECT) ? "ya (INPUT_PROP_DIRECT)" : "tidak");
    char f[300];
    printf("  IDC asli  : %s\n", find_devfile(&d, "idc", "idc", f, sizeof f) ? f : "(tidak ada, bawaan Android)");
    printf("  KL asli   : %s\n", find_devfile(&d, "keylayout", "kl", f, sizeof f) ? f : "(tidak ada, Generic.kl)");
    printf("uinput      : %s\n", uin ? "ada" : "TIDAK ADA (modul tidak bisa jalan)");
    KeyCtx *k = calloc(1, sizeof *k);
    if (k) {
        scan_inputs(key_cb, k);
        printf("Tombol vol. : ");
        for (int i = 0; i < k->n; i++) { printf("%s%s", i ? ", " : "", k->names[i]); close_input(k->fds[i]); }
        printf("%s\n", k->n ? "" : "tidak ditemukan (tombol darurat tidak bisa dipakai)");
        free(k);
    }
    return (d.nslots > 0 && uin) ? 0 : 1;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    init_paths();
    const char *cmd = argc > 1 ? argv[1] : "status";
    if (!strcmp(cmd, "start")) return cmd_start(argc - 1, argv + 1);
    if (!strcmp(cmd, "stop")) return cmd_stop();
    if (!strcmp(cmd, "reload")) return cmd_signal(SIGHUP, "Pengaturan baru dipakai sekarang.");
    if (!strcmp(cmd, "live")) return cmd_live(argc > 2 ? atoi(argv[2]) : 60);
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "stat")) return cmd_stat();
    if (!strcmp(cmd, "probe")) return cmd_probe(argc > 2 && !strcmp(argv[2], "-q"));
    if (!strcmp(cmd, "version")) { printf("%s\n", VERSION); return 0; }
    fprintf(stderr, "pakai: tfbridge start|stop|reload|live|status|stat|probe|version\n");
    return 1;
}
