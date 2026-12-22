/* evrec <device name> <prefix> <seconds>: records every event of the named input device
 * (re-attaches when the device disappears and comes back). Lines: "<prefix> <mono_us> type code value". */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/input.h>

static long long mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int find(const char *want, char *path)
{
    DIR *d = opendir("/dev/input");
    if (!d) return -1;
    struct dirent *de;
    int fd = -1;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "event", 5)) continue;
        snprintf(path, 64, "/dev/input/%s", de->d_name);
        int f = open(path, O_RDONLY | O_NONBLOCK);
        if (f < 0) continue;
        char name[128] = {0};
        ioctl(f, EVIOCGNAME(sizeof name - 1), name);
        if (!strcmp(name, want)) { fd = f; break; }
        close(f);
    }
    closedir(d);
    return fd;
}

int main(int argc, char **argv)
{
    if (argc < 4) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    long long end = mono() + atoll(argv[3]) * 1000000LL;
    char path[64];
    while (mono() < end) {
        int fd = find(argv[1], path);
        if (fd < 0) { usleep(20000); continue; }
        int clk = CLOCK_MONOTONIC;
        ioctl(fd, EVIOCSCLOCKID, &clk);
        printf("%s %lld OPEN %s\n", argv[2], mono(), path);
        for (;;) {
            struct pollfd p = {fd, POLLIN, 0};
            int r = poll(&p, 1, 200);
            if (mono() >= end) break;
            if (r <= 0) continue;
            if (p.revents & (POLLERR | POLLHUP)) { printf("%s %lld GONE\n", argv[2], mono()); break; }
            struct input_event ev[64];
            ssize_t n = read(fd, ev, sizeof ev);
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) continue;
                printf("%s %lld GONE\n", argv[2], mono());
                break;
            }
            for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++)
                printf("%s %lld %d %d %d\n", argv[2], (long long)ev[i].input_event_sec * 1000000 + ev[i].input_event_usec,
                       ev[i].type, ev[i].code, ev[i].value);
        }
        close(fd);
    }
    return 0;
}
