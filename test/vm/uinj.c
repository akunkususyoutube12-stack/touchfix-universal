/* uinj: creates a fake FocalTech-like touchscreen ("fts_ts") and a "gpio-keys" device via uinput,
 * waits for /tmp/go, then plays a scenario file. Prints "IN <mono_us> <line>" for every command. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/uinput.h>

static long long mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void msleep(int ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void absset(int fd, int code, int min, int max)
{
    struct uinput_abs_setup s;
    memset(&s, 0, sizeof s);
    s.code = code;
    s.absinfo.minimum = min;
    s.absinfo.maximum = max;
    if (ioctl(fd, UI_SET_ABSBIT, code) < 0 || ioctl(fd, UI_ABS_SETUP, &s) < 0) { perror("abs"); exit(1); }
}

static int mkdev(const char *name, int ts)
{
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) { perror("uinput"); exit(1); }
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    if (ts) {
        ioctl(fd, UI_SET_EVBIT, EV_ABS);
        ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);
        int gk[] = {KEY_WAKEUP, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT, KEY_O, KEY_E, KEY_M, KEY_W, KEY_C, KEY_Z};
        for (unsigned i = 0; i < sizeof gk / sizeof gk[0]; i++) ioctl(fd, UI_SET_KEYBIT, gk[i]);
        ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
        absset(fd, ABS_MT_SLOT, 0, 9);
        absset(fd, ABS_MT_TOUCH_MAJOR, 0, 255);
        absset(fd, ABS_MT_POSITION_X, 0, 1079);
        absset(fd, ABS_MT_POSITION_Y, 0, 2399);
        absset(fd, ABS_MT_TRACKING_ID, 0, 15);
        absset(fd, ABS_MT_PRESSURE, 0, 255);
    } else {
        ioctl(fd, UI_SET_KEYBIT, KEY_VOLUMEUP);
        ioctl(fd, UI_SET_KEYBIT, KEY_VOLUMEDOWN);
        ioctl(fd, UI_SET_KEYBIT, KEY_POWER);
    }
    struct uinput_setup us;
    memset(&us, 0, sizeof us);
    us.id.bustype = ts ? BUS_I2C : BUS_HOST;
    snprintf(us.name, sizeof us.name, "%s", name);
    if (ioctl(fd, UI_DEV_SETUP, &us) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) { perror("create"); exit(1); }
    return fd;
}

static int g_ts, g_keys, g_tid = 100, g_active;
static int g_slot_on[10];

static void em(int fd, int type, int code, int val)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.code = code;
    e.value = val;
    if (write(fd, &e, sizeof e) != sizeof e) perror("write");
}

static void syn(int fd) { em(fd, EV_SYN, SYN_REPORT, 0); }

static void down(int s, int x, int y)
{
    em(g_ts, EV_ABS, ABS_MT_SLOT, s);
    em(g_ts, EV_ABS, ABS_MT_TRACKING_ID, ++g_tid);
    em(g_ts, EV_ABS, ABS_MT_POSITION_X, x);
    em(g_ts, EV_ABS, ABS_MT_POSITION_Y, y);
    em(g_ts, EV_ABS, ABS_MT_TOUCH_MAJOR, 8 + (g_tid % 3));
    em(g_ts, EV_ABS, ABS_MT_PRESSURE, 40 + (g_tid % 5));
    if (!g_slot_on[s]) { g_slot_on[s] = 1; if (g_active++ == 0) em(g_ts, EV_KEY, BTN_TOUCH, 1); }
    syn(g_ts);
}

static void move(int s, int x, int y)
{
    em(g_ts, EV_ABS, ABS_MT_SLOT, s);
    em(g_ts, EV_ABS, ABS_MT_POSITION_X, x);
    em(g_ts, EV_ABS, ABS_MT_POSITION_Y, y);
    syn(g_ts);
}

static void up(int s)
{
    em(g_ts, EV_ABS, ABS_MT_SLOT, s);
    em(g_ts, EV_ABS, ABS_MT_TRACKING_ID, -1);
    if (g_slot_on[s]) { g_slot_on[s] = 0; if (--g_active == 0) em(g_ts, EV_KEY, BTN_TOUCH, 0); }
    syn(g_ts);
}

int main(int argc, char **argv)
{
    if (argc < 2) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    g_ts = mkdev("fts_ts", 1);
    g_keys = mkdev("gpio-keys", 0);
    printf("READY %lld\n", mono());
    while (access("/tmp/go", F_OK)) msleep(20);
    FILE *f = fopen(argv[1], "r");
    if (!f) { perror("scenario"); return 1; }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        int a, b, c, d, e, ms;
        printf("IN %lld %s\n", mono(), line);
        if (!strncmp(line, "mark ", 5)) continue;
        switch (line[0]) {
        case 'd': sscanf(line + 1, "%d %d %d", &a, &b, &c); down(a, b, c); break;
        case 'm': sscanf(line + 1, "%d %d %d", &a, &b, &c); move(a, b, c); break;
        case 'u': sscanf(line + 1, "%d", &a); up(a); break;
        case 'w': sscanf(line + 1, "%d", &ms); msleep(ms); break;
        case 'k': sscanf(line + 1, "%d %d", &a, &b); em(g_ts, EV_KEY, a, b); syn(g_ts); break;
        case 'v': sscanf(line + 1, "%d %d", &a, &b); em(g_keys, EV_KEY, a, b); syn(g_keys); break;
        case 'g': {
            int n;
            sscanf(line + 1, "%d %d %d %d %d %d", &a, &b, &c, &d, &e, &ms);
            n = ms / 8 < 1 ? 1 : ms / 8;
            for (int i = 1; i <= n; i++) {
                msleep(8);
                move(a, b + (d - b) * i / n, c + (e - c) * i / n);
            }
            break;
        }
        case 'x': {
            int rc = system(line + 2);
            printf("X rc=%d\n", rc);
            break;
        }
        }
    }
    printf("DONE %lld\n", mono());
    msleep(300);
    return 0;
}
