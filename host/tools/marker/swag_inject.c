// swag-inject: presses a gamepad button on the Odin by writing to the built-in pad's evdev node, so every app
// (swagstream, Artemis) receives it exactly like a thumb press (docs/design/COMPARISON.md section 3).
//
//   swag-inject [--dev /dev/input/eventN] [--code 0x130] [--count N] [--period-ms 400] [--hold-ms 150]
//               [--jitter-ms 8] [--csv FILE] [--find]
//
// Without --dev it picks the first node that has the button (BTN_SOUTH by default). Per press it logs t_in in
// CLOCK_MONOTONIC: the midpoint of the clock reads just before and after the write (and their spread).
// Build (NDK): clang --target=aarch64-linux-android29 -O2 -o swag-inject swag_inject.c
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void sleep_until(int64_t t) {
    struct timespec ts = {(time_t)(t / 1000000000), (long)(t % 1000000000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) != 0) {
    }
}

static int has_key(int fd, int code) {
    unsigned long bits[KEY_MAX / (8 * sizeof(long)) + 1];
    memset(bits, 0, sizeof bits);
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0) return 0;
    return (bits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1;
}

static int find_dev(int code, char* path, size_t n, int list) {
    DIR* d = opendir("/dev/input");
    if (!d) return -1;
    struct dirent* de;
    int found = -1;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "event", 5)) continue;
        char p[64];
        snprintf(p, sizeof p, "/dev/input/%s", de->d_name);
        int fd = open(p, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            if (list) printf("%s: no write access\n", p);
            continue;
        }
        char name[128] = "?";
        ioctl(fd, EVIOCGNAME(sizeof name), name);
        int k = has_key(fd, code);
        if (list) printf("%s: %s%s\n", p, name, k ? "  <- has the button" : "");
        if (k && found < 0) {
            snprintf(path, n, "%s", p);
            found = 0;
        }
        close(fd);
    }
    closedir(d);
    return found;
}

static int emit(int fd, int code, int value, int64_t* t_in, int64_t* spread) {
    struct input_event ev[2];
    memset(ev, 0, sizeof ev);
    ev[0].type = EV_KEY;
    ev[0].code = (unsigned short)code;
    ev[0].value = value;
    ev[1].type = EV_SYN;
    ev[1].code = SYN_REPORT;
    int64_t a = mono_ns();
    ssize_t w = write(fd, ev, sizeof ev);
    int64_t b = mono_ns();
    *t_in = a + (b - a) / 2;
    *spread = b - a;
    return w == (ssize_t)sizeof ev ? 0 : -1;
}

int main(int argc, char** argv) {
    const char* dev = NULL;
    const char* csv_path = NULL;
    int code = BTN_SOUTH, count = 10, period_ms = 400, hold_ms = 150, jitter_ms = 8, list = 0;
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--find")) {
            list = 1;
            continue;
        }
        if (!v) {
            fprintf(stderr, "missing value for %s\n", a);
            return 2;
        }
        i++;
        if (!strcmp(a, "--dev")) dev = v;
        else if (!strcmp(a, "--code")) code = (int)strtol(v, NULL, 0);
        else if (!strcmp(a, "--count")) count = atoi(v);
        else if (!strcmp(a, "--period-ms")) period_ms = atoi(v);
        else if (!strcmp(a, "--hold-ms")) hold_ms = atoi(v);
        else if (!strcmp(a, "--jitter-ms")) jitter_ms = atoi(v);
        else if (!strcmp(a, "--csv")) csv_path = v;
        else {
            fprintf(stderr, "unknown option %s\n", a);
            return 2;
        }
    }
    char path[64];
    if (!dev || list) {
        if (find_dev(code, path, sizeof path, list) < 0) {
            fprintf(stderr, "swag-inject: no writable input node with button 0x%x\n", code);
            return 1;
        }
        if (!dev) dev = path;
        if (list) return 0;
    }
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror(dev);
        return 1;
    }
    FILE* csv = csv_path ? fopen(csv_path, "w") : stdout;
    if (!csv) {
        perror(csv_path);
        return 1;
    }
    fprintf(csv, "press,value,t_in_ns,write_spread_ns\n");
    srand((unsigned)mono_ns());
    int64_t t = mono_ns() + 200000000;
    for (int n = 0; n < count; n++) {
        t += (int64_t)period_ms * 1000000 + (jitter_ms > 0 ? (int64_t)(rand() % (jitter_ms * 1000)) * 1000 : 0);
        sleep_until(t);
        int64_t ti, sp;
        if (emit(fd, code, 1, &ti, &sp) < 0) {
            perror("write");
            return 1;
        }
        fprintf(csv, "%d,1,%lld,%lld\n", n, (long long)ti, (long long)sp);
        sleep_until(ti + (int64_t)hold_ms * 1000000);
        if (emit(fd, code, 0, &ti, &sp) < 0) {
            perror("write");
            return 1;
        }
        fprintf(csv, "%d,0,%lld,%lld\n", n, (long long)ti, (long long)sp);
        fflush(csv);
    }
    close(fd);
    if (csv != stdout) fclose(csv);
    return 0;
}
