// Guardia di rete per i test (P4.23, "nessuna telemetria" verificabile): libreria da caricare con LD_PRELOAD che
// intercetta connect() / sendto() / sendmsg() di tutto il processo (e dei processi figli, che ereditano LD_PRELOAD).
// Ogni destinazione che non è loopback (127.0.0.0/8, ::1, ::ffff:127.x) né un socket Unix viene rifiutata
// (ECONNREFUSED) e scritta nel file indicato da SV_NETGUARD_LOG. tests/check_offline.sh esegue le suite del server
// così e fallisce se il file non è vuoto.
//   cc -shared -fPIC -o libnetguard.so tests/netguard.c -ldl
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdbool.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// true = destinazione ammessa (loopback, Unix, nessun indirizzo)
static bool allowed(const struct sockaddr* a, socklen_t len, char* out, size_t on) {
    if (!a || len < (socklen_t)sizeof(sa_family_t)) return true;
    if (a->sa_family == AF_UNIX || a->sa_family == AF_UNSPEC) return true;
    if (a->sa_family == AF_INET && len >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in* s4 = (const struct sockaddr_in*)a;
        const unsigned char* b = (const unsigned char*)&s4->sin_addr.s_addr;
        if (b[0] == 127) return true;
        inet_ntop(AF_INET, &s4->sin_addr, out, (socklen_t)on);
        size_t l = strlen(out);
        snprintf(out + l, on - l, ":%u", ntohs(s4->sin_port));
        return false;
    }
    if (a->sa_family == AF_INET6 && len >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)a;
        const unsigned char* b = s6->sin6_addr.s6_addr;
        static const unsigned char loop6[16] = { 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const unsigned char v4map[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
        if (!memcmp(b, loop6, 16) || (!memcmp(b, v4map, 12) && b[12] == 127)) return true;
        out[0] = '[';
        inet_ntop(AF_INET6, &s6->sin6_addr, out + 1, (socklen_t)(on - 1));
        size_t l = strlen(out);
        snprintf(out + l, on - l, "]:%u", ntohs(s6->sin6_port));
        return false;
    }
    snprintf(out, on, "family %d", a->sa_family);
    return false;
}

static void record(const char* what, const char* addr) {
    const char* path = getenv("SV_NETGUARD_LOG");
    if (!path || !path[0]) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    char line[300];
    int n = snprintf(line, sizeof(line), "%s %s (pid %d)\n", what, addr, (int)getpid());
    if (n > 0 && write(fd, line, (size_t)n) < 0) {}
    close(fd);
}

int connect(int fd, const struct sockaddr* a, socklen_t len) {
    static int (*real)(int, const struct sockaddr*, socklen_t);
    if (!real) real = (int (*)(int, const struct sockaddr*, socklen_t))dlsym(RTLD_NEXT, "connect");
    char addr[128];
    if (!allowed(a, len, addr, sizeof(addr))) { record("connect", addr); errno = ECONNREFUSED; return -1; }
    return real(fd, a, len);
}

ssize_t sendto(int fd, const void* buf, size_t n, int flags, const struct sockaddr* a, socklen_t len) {
    static ssize_t (*real)(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
    if (!real) real = (ssize_t (*)(int, const void*, size_t, int, const struct sockaddr*, socklen_t))dlsym(RTLD_NEXT, "sendto");
    char addr[128];
    if (a && !allowed(a, len, addr, sizeof(addr))) { record("sendto", addr); errno = ECONNREFUSED; return -1; }
    return real(fd, buf, n, flags, a, len);
}

ssize_t sendmsg(int fd, const struct msghdr* m, int flags) {
    static ssize_t (*real)(int, const struct msghdr*, int);
    if (!real) real = (ssize_t (*)(int, const struct msghdr*, int))dlsym(RTLD_NEXT, "sendmsg");
    char addr[128];
    if (m && m->msg_name && !allowed((const struct sockaddr*)m->msg_name, m->msg_namelen, addr, sizeof(addr))) {
        record("sendmsg", addr);
        errno = ECONNREFUSED;
        return -1;
    }
    return real(fd, m, flags);
}
