// Shot X11 clock helpers: wall-clock timestamps (local time) and sleep.
#include <stdint.h>
#include <time.h>
#include <string.h>

uint64_t shot_clock_stamp(uint8_t *out, uint64_t cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char tmp[32];
    size_t n = strftime(tmp, sizeof(tmp), "%Y-%m-%dT%H:%M:%S", &tmv);
    if (n == 0 || n > cap) return 0;
    memcpy(out, tmp, n);
    return (uint64_t)n;
}

uint64_t shot_clock_file_stamp(uint8_t *out, uint64_t cap) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char tmp[32];
    size_t n = strftime(tmp, sizeof(tmp), "%Y%m%d-%H%M%S", &tmv);
    if (n == 0 || n > cap) return 0;
    memcpy(out, tmp, n);
    return (uint64_t)n;
}

void shot_clock_sleep_ms(uint64_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000uLL);
    ts.tv_nsec = (long)((ms % 1000uLL) * 1000000uLL);
    nanosleep(&ts, NULL);
}