// Test del Redis compatibile (src/server/resp.c, P4.11) con un client RESP minimo su socket veri:
// tipi, scadenze, pipeline, BLPOP fra thread, MULTI / EXEC / WATCH, pub/sub, SCAN, tetto di memoria, solo 127.0.0.1.
//   make test_redis && ./test_redis
#include "src/server/server.h"
#include "src/bridge/db_api.h"
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "harness.h"

static int g_port;

static int conn_to(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) { close(fd); return -1; }
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}
static void wr(int fd, const char* p, size_t n) { while (n) { ssize_t w = send(fd, p, n, MSG_NOSIGNAL); if (w <= 0) return; p += w; n -= (size_t)w; } }

// comando come array RESP di argomenti (binari con lunghezza)
static void cmdv(int fd, int n, const char** a, const size_t* l) {
    char b[64];
    int k = snprintf(b, sizeof(b), "*%d\r\n", n);
    wr(fd, b, (size_t)k);
    for (int i = 0; i < n; i++) {
        size_t li = l ? l[i] : strlen(a[i]);
        k = snprintf(b, sizeof(b), "$%llu\r\n", (unsigned long long)li);
        wr(fd, b, (size_t)k);
        wr(fd, a[i], li);
        wr(fd, "\r\n", 2);
    }
}

// risposta in forma di testo: +OK -> "OK", -ERR x -> "-ERR x", :5 -> "5", $ -> testo, nil -> "(nil)",
// array -> "[a,b,c]" (annidati compresi)
typedef struct { int fd; char b[65536]; size_t n, at; } In;
static int rd_byte(In* in) {
    if (in->at == in->n) {
        ssize_t g = recv(in->fd, in->b, sizeof(in->b), 0);
        if (g <= 0) return -1;
        in->n = (size_t)g;
        in->at = 0;
    }
    return (unsigned char)in->b[in->at++];
}
static bool rd_line(In* in, char* out, size_t n) {
    size_t k = 0;
    int c;
    while ((c = rd_byte(in)) >= 0) {
        if (c == '\r') { rd_byte(in); out[k] = 0; return true; }
        if (k + 1 < n) out[k++] = (char)c;
    }
    return false;
}
static void reply(In* in, char* out, size_t on) {
    char line[4096];
    if (!rd_line(in, line, sizeof(line))) { snprintf(out, on, "(closed)"); return; }
    switch (line[0]) {
    case '+': snprintf(out, on, "%s", line + 1); return;
    case '-': snprintf(out, on, "%s", line); return;
    case ':': snprintf(out, on, "%s", line + 1); return;
    case '$': {
        long n = atol(line + 1);
        if (n < 0) { snprintf(out, on, "(nil)"); return; }
        size_t k = 0;
        for (long i = 0; i < n + 2; i++) { int c = rd_byte(in); if (c < 0) break; if (i < n && k + 1 < on) out[k++] = (char)c; }
        out[k] = 0;
        return;
    }
    case '*': {
        long n = atol(line + 1);
        if (n < 0) { snprintf(out, on, "(nil)"); return; }
        size_t k = (size_t)snprintf(out, on, "[");
        for (long i = 0; i < n; i++) {
            char sub[8192];
            reply(in, sub, sizeof(sub));
            k += (size_t)snprintf(out + k, k < on ? on - k : 0, "%s%s", i ? "," : "", sub);
        }
        snprintf(out + (k < on ? k : on - 1), k < on ? on - k : 1, "]");
        return;
    }
    }
    snprintf(out, on, "(?%s)", line);
}

// comando da una stringa con argomenti separati da spazi (niente spazi negli argomenti)
static void q(In* in, const char* text, char* out, size_t on) {
    char buf[2048];
    snprintf(buf, sizeof(buf), "%s", text);
    const char* a[64];
    int n = 0;
    for (char* t = strtok(buf, " "); t && n < 64; t = strtok(NULL, " ")) a[n++] = t;
    cmdv(in->fd, n, a, NULL);
    reply(in, out, on);
}
static bool eq(In* in, const char* text, const char* want) {
    char got[16384];
    q(in, text, got, sizeof(got));
    if (strcmp(got, want)) { printf("   %s -> %s (want %s)\n", text, got, want); return false; }
    return true;
}

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }
static void* run_server(void* s) { sv_server_run((SvServer*)s); return NULL; }
static void* pusher(void* arg) {
    (void)arg;
    usleep(300000);
    In in = { conn_to(g_port), {0}, 0, 0 };
    char out[256];
    q(&in, "RPUSH jobs job-1", out, sizeof(out));
    close(in.fd);
    return NULL;
}

int main(void) {
    test_enter_tmpdir();
    char tmp[] = "/tmp/sv_redis_XXXXXX";
    if (!mkdtemp(tmp)) return 1;
    char data[300];
    snprintf(data, sizeof(data), "%s/data", tmp);
    mkdir(data, 0755);
    if (!db_init(data)) { printf("db_init failed\n"); return 1; }
    SvServerConfig cfg = { .port = 0, .quiet = true, .redis = true, .redis_port = 0, .redis_max_mb = 2, .bind_addr = "0.0.0.0" };
    char err[300];
    SvServer* s = sv_server_start(&cfg, err, sizeof(err));
    if (!s) { printf("server: %s\n", err); return 1; }
    pthread_t th;
    pthread_create(&th, NULL, run_server, s);
    g_port = sv_server_redis_port(s);
    CHECK(g_port > 0, "redis port: %d", g_port);
    In in = { conn_to(g_port), {0}, 0, 0 };
    CHECK(in.fd >= 0, "connected");
    char out[16384];

    // stringhe, contatori, scadenze
    CHECK(eq(&in, "PING", "PONG") && eq(&in, "SET a 1", "OK") && eq(&in, "GET a", "1") && eq(&in, "GET nope", "(nil)"), "PING, SET, GET");
    CHECK(eq(&in, "SET a 2 NX", "(nil)") && eq(&in, "SET b 2 XX", "(nil)") && eq(&in, "SET a 3 XX GET", "1") && eq(&in, "GET a", "3"), "SET NX / XX / GET");
    CHECK(eq(&in, "INCR n", "1") && eq(&in, "INCRBY n 41", "42") && eq(&in, "DECRBY n 2", "40") && eq(&in, "INCR a", "4") &&
          eq(&in, "SET t x", "OK") && eq(&in, "INCR t", "-ERR value is not an integer or out of range"), "counters");
    CHECK(eq(&in, "MSET k1 v1 k2 v2", "OK") && eq(&in, "MGET k1 k2 k3", "[v1,v2,(nil)]") && eq(&in, "APPEND k1 xx", "4") && eq(&in, "STRLEN k1", "4"), "MSET / MGET / APPEND");
    CHECK(eq(&in, "SET e v PX 150", "OK") && eq(&in, "EXISTS e", "1"), "SET PX");
    usleep(250000);
    CHECK(eq(&in, "GET e", "(nil)") && eq(&in, "TTL e", "-2") && eq(&in, "TTL a", "-1"), "the key expired");
    CHECK(eq(&in, "EXPIRE a 100", "1") && eq(&in, "TTL a", "100") && eq(&in, "PERSIST a", "1") && eq(&in, "TTL a", "-1"), "EXPIRE / TTL / PERSIST");
    CHECK(eq(&in, "SETEX sx 10 v", "OK") && eq(&in, "TYPE sx", "string") && eq(&in, "DEL sx a nope", "2"), "SETEX / TYPE / DEL");
    CHECK(eq(&in, "SET o v EX 9223372036854775807", "-ERR invalid expire time in 'set' command") &&
          eq(&in, "SETEX o 9223372036854775807 v", "-ERR invalid expire time in 'setex' command") &&
          eq(&in, "SET o v", "OK") && eq(&in, "EXPIRE o 9223372036854775807", "-ERR invalid expire time in 'expire' command") &&
          eq(&in, "PEXPIRE o 9223372036854775807", "-ERR invalid expire time in 'expire' command") && eq(&in, "TTL o", "-1"),
          "expire times that overflow are refused");
    // binari
    const char* ba[3] = { "SET", "bin", "\0\xff\r\n" };
    size_t bl[3] = { 3, 3, 4 };
    cmdv(in.fd, 3, ba, bl);
    reply(&in, out, sizeof(out));
    cmdv(in.fd, 2, (const char*[]){ "GET", "bin" }, NULL);
    reply(&in, out, sizeof(out));
    CHECK(!memcmp(out, "\0\xff\r\n", 4), "binary-safe values");
    // hash, liste, insiemi, insiemi ordinati
    CHECK(eq(&in, "HSET h f1 a f2 b", "2") && eq(&in, "HGET h f1", "a") && eq(&in, "HINCRBY h c 5", "5") && eq(&in, "HLEN h", "3") &&
          eq(&in, "HDEL h f1", "1") && eq(&in, "HEXISTS h f1", "0") && eq(&in, "GET h", "-WRONGTYPE Operation against a key holding the wrong kind of value"), "hashes");
    CHECK(eq(&in, "RPUSH l a b c", "3") && eq(&in, "LPUSH l z", "4") && eq(&in, "LRANGE l 0 -1", "[z,a,b,c]") && eq(&in, "LPOP l", "z") &&
          eq(&in, "RPOP l 2", "[c,b]") && eq(&in, "LLEN l", "1") && eq(&in, "LINDEX l 0", "a") && eq(&in, "LPOP l", "a") && eq(&in, "EXISTS l", "0"),
          "lists (an empty list goes away)");
    CHECK(eq(&in, "SADD s a b c", "3") && eq(&in, "SADD s a", "0") && eq(&in, "SCARD s", "3") && eq(&in, "SISMEMBER s b", "1") &&
          eq(&in, "SREM s b", "1") && eq(&in, "SADD s2 c d", "2") && eq(&in, "SINTER s s2", "[c]"), "sets");
    CHECK(eq(&in, "ZADD z 1 a 3 c 2 b", "3") && eq(&in, "ZRANGE z 0 -1", "[a,b,c]") && eq(&in, "ZRANGE z 0 -1 WITHSCORES", "[a,1,b,2,c,3]") &&
          eq(&in, "ZREVRANGE z 0 0", "[c]") && eq(&in, "ZRANGEBYSCORE z (1 +inf LIMIT 0 1", "[b]") && eq(&in, "ZSCORE z c", "3") &&
          eq(&in, "ZINCRBY z 10 a", "11") && eq(&in, "ZRANK z a", "2") && eq(&in, "ZREMRANGEBYSCORE z -inf 2", "1") && eq(&in, "ZCARD z", "2"),
          "sorted sets");
    // P3.19 (fuzz resp): un comando senza argomenti su un insieme che c'è perdeva la copia ordinata; LIMIT negativo
    // leggeva fuori dall'array
    CHECK(eq(&in, "ZRANGE z 0", "-ERR wrong number of arguments for 'ZRANGE' command") && eq(&in, "ZRANK z", "-ERR wrong number of arguments for 'ZRANK' command") &&
          eq(&in, "ZRANGEBYSCORE z -inf +inf LIMIT -1 5", "[]") && eq(&in, "ZRANGEBYSCORE z -inf +inf LIMIT 1 9223372036854775807", "[a]") &&
          eq(&in, "ZRANGEBYSCORE z -inf +inf LIMIT 9223372036854775807 1", "[]"), "sorted sets: missing arguments and odd LIMITs");
    // KEYS / SCAN / SELECT
    CHECK(eq(&in, "KEYS k*", "[k1,k2]") || eq(&in, "KEYS k*", "[k2,k1]"), "KEYS");
    q(&in, "SCAN 0 MATCH k* COUNT 1000", out, sizeof(out));
    CHECK(!strncmp(out, "[0,[", 4) && strstr(out, "k1") && strstr(out, "k2"), "SCAN: %s", out);
    CHECK(eq(&in, "SELECT 3", "OK") && eq(&in, "GET k1", "(nil)") && eq(&in, "SET k1 three", "OK") && eq(&in, "SELECT 0", "OK") &&
          eq(&in, "GET k1", "v1xx"), "databases are separate");
    {   // SCAN completo su 5 000 chiavi: ognuna esce una volta (P3.11: un secchio tagliato a metà ne perdeva)
        q(&in, "SELECT 5", out, sizeof(out));
        for (int i = 0; i < 5000; i++) {
            char k[16], v[8];
            snprintf(k, sizeof(k), "sk%d", i); snprintf(v, sizeof(v), "%d", i);
            const char* a3[3] = { "SET", k, v };
            cmdv(in.fd, 3, a3, NULL);
        }
        for (int i = 0; i < 5000; i++) reply(&in, out, sizeof(out));
        static unsigned char seen[5000];
        static char big[1 << 17];
        int uniq = 0, dup = 0, rounds = 0;
        char cur[24] = "0";
        do {
            const char* a6[6] = { "SCAN", cur, "MATCH", "sk*", "COUNT", "1000" };
            cmdv(in.fd, 6, a6, NULL);
            reply(&in, big, sizeof(big));
            char* p = big + 1;                                    // "[cursore,[a,b,...]]"
            char* comma = strchr(p, ',');
            if (!comma) break;
            snprintf(cur, sizeof(cur), "%.*s", (int)(comma - p), p);
            for (char* t = strstr(comma, "sk"); t; t = strstr(t + 2, "sk")) {
                int id = atoi(t + 2);
                if (id >= 0 && id < 5000) { if (seen[id]++) dup++; else uniq++; }
            }
        } while (strcmp(cur, "0") && ++rounds < 10000);
        CHECK(uniq == 5000 && !dup, "SCAN COUNT 1000 returns every key once: %d unique, %d repeated, %d rounds", uniq, dup, rounds);
        q(&in, "FLUSHDB", out, sizeof(out));
        q(&in, "SELECT 0", out, sizeof(out));
    }
    // pipeline: tre comandi in una scrittura, tre risposte in ordine
    const char* pipe3 = "*2\r\n$4\r\nINCR\r\n$1\r\np\r\n*2\r\n$4\r\nINCR\r\n$1\r\np\r\nPING\r\n";
    wr(in.fd, pipe3, strlen(pipe3));
    char r1[64], r2[64], r3[64];
    reply(&in, r1, sizeof(r1)); reply(&in, r2, sizeof(r2)); reply(&in, r3, sizeof(r3));
    CHECK(!strcmp(r1, "1") && !strcmp(r2, "2") && !strcmp(r3, "PONG"), "pipeline and inline commands: %s %s %s", r1, r2, r3);
    // MULTI / EXEC / WATCH
    CHECK(eq(&in, "MULTI", "OK") && eq(&in, "SET m 1", "QUEUED") && eq(&in, "INCR m", "QUEUED") && eq(&in, "EXEC", "[OK,2]"), "MULTI / EXEC");
    In other = { conn_to(g_port), {0}, 0, 0 };
    CHECK(eq(&in, "WATCH w", "OK") && eq(&other, "SET w changed", "OK") && eq(&in, "MULTI", "OK") && eq(&in, "SET w mine", "QUEUED") &&
          eq(&in, "EXEC", "(nil)") && eq(&in, "GET w", "changed"), "WATCH: EXEC fails when the key changed");
    CHECK(eq(&in, "WATCH w", "OK") && eq(&in, "MULTI", "OK") && eq(&in, "SET w mine", "QUEUED") && eq(&in, "EXEC", "[OK]") && eq(&in, "GET w", "mine"),
          "WATCH: EXEC runs when nothing changed");
    // BLPOP: aspetta l'elemento spinto da un'altra connessione
    pthread_t tp;
    pthread_create(&tp, NULL, pusher, NULL);
    double t0 = now_ms();
    q(&in, "BLPOP jobs 5", out, sizeof(out));
    double waited = now_ms() - t0;
    pthread_join(tp, NULL);
    CHECK(!strcmp(out, "[jobs,job-1]") && waited > 200 && waited < 2000, "BLPOP waits for a push (%.0f ms): %s", waited, out);
    t0 = now_ms();
    CHECK(eq(&in, "BLPOP none 0.3", "(nil)") && now_ms() - t0 >= 250, "BLPOP times out");
    // pub/sub
    In sub = { conn_to(g_port), {0}, 0, 0 };
    CHECK(eq(&sub, "SUBSCRIBE news", "[subscribe,news,1]"), "SUBSCRIBE");
    CHECK(eq(&in, "PUBLISH news hello", "1"), "PUBLISH reaches one subscriber");
    reply(&sub, out, sizeof(out));
    CHECK(!strcmp(out, "[message,news,hello]"), "the subscriber gets the message: %s", out);
    CHECK(eq(&sub, "GET x", "-ERR only (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT allowed in this context"), "subscribed connections only take pub/sub commands");
    // Lua: rifiutato con un messaggio che dice cosa fare
    q(&in, "EVAL return 0", out, sizeof(out));
    CHECK(out[0] == '-' && strstr(out, "QUEUE_CONNECTION=database"), "EVAL refused clearly: %s", out);
    CHECK(eq(&in, "HELLO 3", "-NOPROTO unsupported protocol version"), "HELLO 3: RESP2 only");
    // tetto di memoria (2 MB in questo test): oltre, OOM come Redis con noeviction; si libera e si riscrive
    char big[70000];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    int stored = 0;
    bool oom = false;
    for (int i = 0; i < 100 && !oom; i++) {
        char key[32];
        snprintf(key, sizeof(key), "big%d", i);
        cmdv(in.fd, 3, (const char*[]){ "SET", key, big }, NULL);
        reply(&in, out, sizeof(out));
        if (!strncmp(out, "-OOM", 4)) oom = true; else if (!strcmp(out, "OK")) stored++;
    }
    CHECK(oom && stored > 10 && stored < 40, "memory limit: OOM after %d values of 70 KB", stored);
    CHECK(eq(&in, "FLUSHALL", "OK") && eq(&in, "DBSIZE", "0") && eq(&in, "SET after flush", "OK"), "after FLUSHALL writes work again");
    // solo 127.0.0.1 anche con il server aperto alla rete
    char ip[64] = "";                                   // (dalle interfacce: nessuna connessione, anche sotto netguard)
    struct ifaddrs* ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        for (struct ifaddrs* f = ifs; f && !ip[0]; f = f->ifa_next)
            if (f->ifa_addr && f->ifa_addr->sa_family == AF_INET) {
                const struct sockaddr_in* sa = (const struct sockaddr_in*)f->ifa_addr;
                if ((ntohl(sa->sin_addr.s_addr) >> 24) != 127) inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
            }
        freeifaddrs(ifs);
    }
    if (getenv("SV_NETGUARD_LOG")) printf("(under the network guard: the 127.0.0.1-only check runs in make test)\n");
    else if (ip[0] && strncmp(ip, "127.", 4)) {
        int fd2 = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port) };
        inet_pton(AF_INET, ip, &a.sin_addr);
        CHECK(connect(fd2, (struct sockaddr*)&a, sizeof(a)) != 0, "Redis is not reachable on %s even with bind 0.0.0.0", ip);
        close(fd2);
    } else printf("(no network address: the 127.0.0.1-only check is skipped)\n");
    // comandi di servizio e casi meno battuti (T2: resp.c poco coperto)
    {
        struct { const char *c, *w; } v[] = {
            { "FLUSHALL", "OK" }, { "ECHO hi", "hi" }, { "HELLO 3", "-NOPROTO unsupported protocol version" },
            { "CLIENT GETNAME", "(nil)" }, { "CLIENT SETNAME app", "OK" }, { "CLIENT GETNAME", "(nil)" }, { "CLIENT LIST", "id=1 addr=127.0.0.1 db=0 name= cmd=client\n" },
            { "COMMAND COUNT", "0" }, { "CONFIG GET databases", "[databases,16]" }, { "CONFIG GET nope", "[]" },
            { "CONFIG SET x y", "OK" }, { "DBSIZE", "0" },
            { "MSET ab 1 ac 2 bd 3 a? 4", "OK" }, { "KEYS ?d", "[bd]" }, { "KEYS [a-b]d", "[bd]" }, { "KEYS a[^b?]", "[ac]" },
            { "KEYS a\\?", "[a?]" },
            { "RENAME nokey x", "-ERR no such key" }, { "RENAME ab ab", "OK" }, { "RENAME ab zz", "OK" }, { "GET zz", "1" },
            { "RENAMENX zz ac", "0" }, { "RENAMENX zz ab", "1" }, { "RENAME ab ac", "OK" }, { "GET ac", "1" },
            { "SET f 1.5", "OK" }, { "INCRBYFLOAT f 2.25", "3.75" }, { "SET s abc", "OK" }, { "INCRBYFLOAT s 1", "-ERR value is not a valid float" },
            { "SET k v XX NX", "-ERR syntax error" }, { "EXPIRE ac 100 GT", "0" }, { "EXPIRE ac 100 LT", "1" },
            { "HSET h a 1 b 2", "2" }, { "HMGET h a zz b", "[1,(nil),2]" }, { "HGETALL h", "[b,2,a,1]" }, { "HKEYS h", "[b,a]" },
            { "HVALS h", "[2,1]" }, { "HINCRBYFLOAT h a 0.5", "1.5" }, { "HSCAN nohash 0", "[0,[]]" }, { "HSCAN s 0", "-WRONGTYPE Operation against a key holding the wrong kind of value" },
            { "SADD st x", "1" }, { "SPOP st", "x" }, { "SPOP st", "(nil)" },
            { "ZADD z 1 a 1 b 2 c 3 d", "4" }, { "ZREM z d nope", "1" }, { "ZRANGE z 0 -1", "[a,b,c]" },
            { "ZPOPMIN z 2", "[a,1,b,1]" }, { "ZPOPMAX z 5", "[c,2]" },
            { "RPUSH l a b a c a", "5" }, { "LREM l -2 a", "2" }, { "LRANGE l 0 -1", "[a,b,c]" }, { "LSET l -1 z", "OK" },
            { "LSET l 9 z", "-ERR index out of range" }, { "LSET nol 0 z", "-ERR no such key" }, { "LTRIM l 1 -1", "OK" },
            { "LRANGE l 0 -1", "[b,z]" }, { "LMOVE l l2 LEFT RIGHT", "b" }, { "RPOPLPUSH l l2", "z" }, { "EXISTS l", "0" },
            { "LRANGE l2 0 -1", "[z,b]" }, { "RPOPLPUSH l2 l2", "b" }, { "LTRIM l2 5 9", "OK" }, { "EXISTS l2", "0" },
            { "UNSUBSCRIBE", "[unsubscribe,(nil),0]" }, { "PUNSUBSCRIBE", "[punsubscribe,(nil),0]" },
        };
        for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) CHECK(eq(&in, v[i].c, v[i].w), "%s", v[i].c);
    }
    close(in.fd);
    close(other.fd);
    close(sub.fd);
    sv_server_stop(s);
    pthread_join(th, NULL);
    sv_server_free(s);
    db_shutdown();
    char rm[400];
    snprintf(rm, sizeof(rm), "rm -rf %s", tmp);
    if (system(rm)) {}
    if (g_fail) { printf("redis tests: %d of %d checks FAILED\n", g_fail, g_tests); return 1; }
    printf("OK: %d/%d redis checks passed\n", g_tests, g_tests);
    return 0;
}
