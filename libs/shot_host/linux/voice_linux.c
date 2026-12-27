// perception-voice Unix-socket client: one request/response round-trip per call.
// Protocol: 4-byte big-endian length prefix followed by a JSON body, each way.
// The server closes the connection after each response, so each call connects fresh.
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <unistd.h>

static int read_full(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

static int write_full(int fd, const uint8_t *buf, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, buf + sent, n - sent);
        if (w <= 0) return 0;
        sent += (size_t)w;
    }
    return 1;
}

// Returns the response body length copied into out (capped at out_cap), or 0 on failure.
uint64_t shot_voice_request(const uint8_t *sock, uint64_t sock_len,
                            const uint8_t *req, uint64_t req_len,
                            uint8_t *out, uint64_t out_cap) {
    if (sock_len == 0 || sock_len >= sizeof(((struct sockaddr_un *)0)->sun_path)) return 0;
    if (req_len > 4u * 1024u * 1024u) return 0;

    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    memcpy(path, sock, (size_t)sock_len);
    path[sock_len] = '\0';

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return 0;

    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, (size_t)sock_len + 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 0;
    }

    uint8_t hdr[4];
    uint32_t n = (uint32_t)req_len;
    hdr[0] = (uint8_t)(n >> 24);
    hdr[1] = (uint8_t)(n >> 16);
    hdr[2] = (uint8_t)(n >> 8);
    hdr[3] = (uint8_t)(n);
    if (!write_full(fd, hdr, 4) || (req_len > 0 && !write_full(fd, req, (size_t)req_len))) {
        close(fd);
        return 0;
    }

    if (!read_full(fd, hdr, 4)) { close(fd); return 0; }
    uint32_t resp_len = ((uint32_t)hdr[0] << 24) | ((uint32_t)hdr[1] << 16) |
                        ((uint32_t)hdr[2] << 8) | (uint32_t)hdr[3];
    if (resp_len > 4u * 1024u * 1024u) { close(fd); return 0; }

    size_t cap = (size_t)out_cap;
    size_t want = resp_len < cap ? resp_len : cap;
    if (want > 0 && !read_full(fd, out, want)) { close(fd); return 0; }
    // Drain any remaining response bytes so the server sees a clean close.
    uint8_t sink[512];
    size_t left = (size_t)resp_len - want;
    while (left > 0) {
        size_t chunk = left < sizeof(sink) ? left : sizeof(sink);
        if (!read_full(fd, sink, chunk)) break;
        left -= chunk;
    }
    close(fd);
    return (uint64_t)want;
}