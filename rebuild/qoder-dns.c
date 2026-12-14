// qoder-dns: tiny DNS forwarder for qodercli-on-Android.
//
// musl (inside qodercli) sends standard DNS queries to 127.0.0.1:5333 (see the
// patched loader + fd-3 resolv.conf in the wrapper). Answers come from:
//   1. a small in-process cache,
//   2. Android's own resolver (Bionic getaddrinfo -> netd; honours VPN and
//      Private DNS), run in a forked child guarded by a 2s timeout so a sick
//      netd can never wedge the daemon,
//   3. direct UDP queries to fallback servers (router gateway if readable,
//      then public resolvers) if netd stalls or fails.
//
// Single-threaded event loop; binds an unprivileged port so it needs no root.
// Lifecycle: spawned per `qoder` run; lingers ~30s after its parent dies;
// a second instance probes the first and exits if one is already serving.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <poll.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <stdarg.h>

#define DEF_PORT 5333
#define MAX_ANS 8
#define ANS_TTL 60
#define CACHE_N 64
#define NETD_GUARD_MS 800
#define UDP_TIMEOUT_MS 700

static FILE *logf = 0;
static void dlog(const char *fmt, ...) {
    if (!logf) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fputc('\n', logf);
    fflush(logf);
}

static volatile sig_atomic_t got_term = 0;
static void on_term(int s) { (void)s; got_term = 1; }

struct rr {
    int count;
    unsigned char fams[MAX_ANS];
    unsigned char addrs[MAX_ANS][16];
};

struct cent {
    char name[128];
    int qtype;
    long expiry;
    struct rr r;
};
static struct cent cache[CACHE_N];

static time_t now_s(void) { return time(0); }

static int cache_get(const char *name, int qtype, struct rr *out) {
    long t = now_s();
    for (int i = 0; i < CACHE_N; i++) {
        if (cache[i].expiry > t && cache[i].qtype == qtype &&
            !strcmp(cache[i].name, name)) {
            *out = cache[i].r;
            return 1;
        }
    }
    return 0;
}

static void cache_put(const char *name, int qtype, const struct rr *r) {
    if (strlen(name) >= sizeof(cache[0].name)) return;
    long t = now_s();
    int slot = 0;
    long oldest = 0;
    for (int i = 0; i < CACHE_N; i++) {
        if (cache[i].expiry <= t) { slot = i; oldest = -1; break; }
        if (oldest == 0 || cache[i].expiry < oldest) { oldest = cache[i].expiry; slot = i; }
    }
    snprintf(cache[slot].name, sizeof(cache[slot].name), "%s", name);
    cache[slot].qtype = qtype;
    cache[slot].expiry = t + ANS_TTL;
    cache[slot].r = *r;
}

static int make_query(unsigned char *q, const char *name, int qtype, unsigned short id) {
    int p = 0;
    memset(q, 0, 512);
    q[p++] = (unsigned char)(id >> 8); q[p++] = (unsigned char)id;
    q[p++] = 0x01; q[p++] = 0x00;          // RD
    q[p++] = 0x00; q[p++] = 0x01;          // qd=1
    q[p++] = 0x00; q[p++] = 0x00;
    q[p++] = 0x00; q[p++] = 0x00;
    q[p++] = 0x00; q[p++] = 0x00;
    while (*name) {
        const char *dot = name;
        int l = 0;
        while (*dot && *dot != '.') { dot++; l++; }
        if (l <= 0 || l > 63) return -1;
        q[p++] = (unsigned char)l;
        memcpy(q + p, name, l);
        p += l;
        if (*dot == '.') dot++;
        name = dot;
    }
    q[p++] = 0x00;
    q[p++] = (unsigned char)(qtype >> 8); q[p++] = (unsigned char)qtype;
    q[p++] = 0x00; q[p++] = 0x01;          // IN
    return p;
}

static int probe(int port, int timeout_ms) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    unsigned char q[512], r[1500];
    int qn = make_query(q, "localhost", 1, 0xBEEF);
    if (qn < 0) { close(s); return -1; }
    if (sendto(s, q, qn, 0, (struct sockaddr *)&a, sizeof a) != qn) {
        close(s);
        return -1;
    }
    struct pollfd pf = { s, POLLIN, 0 };
    int pr = poll(&pf, 1, timeout_ms);
    if (pr <= 0) { close(s); return -1; }
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    ssize_t rn = recvfrom(s, r, sizeof r, 0, (struct sockaddr *)&from, &fl);
    close(s);
    if (rn < 12) return -1;
    if (r[0] != q[0] || r[1] != q[1]) return -1;
    if (!(r[2] & 0x80)) return -1;
    return 0;
}

// netd lookup in a forked child, guarded by NETD_GUARD_MS.
static int resolve_netd(const char *name, int qtype, struct rr *out) {
    int pfd[2];
    if (pipe(pfd) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return 0; }
    if (pid == 0) {
        close(pfd[0]);
        struct addrinfo hints, *res = 0;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = (qtype == 1) ? AF_INET : AF_INET6;
        hints.ai_socktype = SOCK_STREAM;
        struct nmsg { int status; struct rr r; } m;
        m.status = -1;           // resolver error: not authoritative
        m.r.count = 0;
        if (getaddrinfo(name, 0, &hints, &res) == 0) {
            for (struct addrinfo *it = res; it && m.r.count < MAX_ANS; it = it->ai_next) {
                if (it->ai_family == AF_INET && qtype == 1) {
                    memcpy(m.r.addrs[m.r.count], &((struct sockaddr_in *)it->ai_addr)->sin_addr, 4);
                    m.r.fams[m.r.count++] = AF_INET;
                } else if (it->ai_family == AF_INET6 && qtype == 28) {
                    memcpy(m.r.addrs[m.r.count], &((struct sockaddr_in6 *)it->ai_addr)->sin6_addr, 16);
                    m.r.fams[m.r.count++] = AF_INET6;
                }
            }
            freeaddrinfo(res);
            m.status = m.r.count > 0 ? 1 : 0;   // 0: resolver succeeded, no records
        }
        write(pfd[1], &m, sizeof m);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    struct pollfd pf = { pfd[0], POLLIN, 0 };
    int ok = 0;
    if (poll(&pf, 1, NETD_GUARD_MS) > 0) {
        struct nmsg { int status; struct rr r; } m;
        if (read(pfd[0], &m, sizeof m) == (ssize_t)sizeof m) {
            if (m.status == 1) {
                *out = m.r;
                ok = 1;
            } else if (m.status == 0) {
                ok = -1;          // resolver completed with no records: definitive
            }
            // status -1: resolver errored -> 0 (unknown, try UDP fallback)
        }
    }
    close(pfd[0]);
    int st;
    if (waitpid(pid, &st, 1) == 0) {   // still running: guard expired
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
    }
    return ok;
}

static int parse_dns_reply(const unsigned char *buf, int len, unsigned short id,
                           int qtype, struct rr *out) {
    if (len < 12) return 0;
    if (((buf[0] << 8) | buf[1]) != id) return 0;
    if (!(buf[2] & 0x80)) return 0;      // QR
    int rcode = buf[3] & 0x0f;
    int qd = (buf[4] << 8) | buf[5];
    int an = (buf[6] << 8) | buf[7];
    int p = 12;
    for (int i = 0; i < qd; i++) {
        while (p < len) {
            int l = buf[p++];
            if (l == 0) break;
            if ((l & 0xC0) == 0xC0) { p++; break; }
            p += l;
        }
        p += 4;
    }
    int ns = (buf[8] << 8) | buf[9];
    int ar = (buf[10] << 8) | buf[11];
    int total = an + ns + ar;
    for (int i = 0; i < total && p + 10 <= len; i++) {
        while (p < len) {
            int l = buf[p++];
            if (l == 0) break;
            if ((l & 0xC0) == 0xC0) { p++; break; }
            p += l;
        }
        if (p + 10 > len) break;
        int type = (buf[p] << 8) | buf[p + 1];
        int rdlen = (buf[p + 8] << 8) | buf[p + 9];
        p += 10;
        if (p + rdlen > len) break;
        if (type == qtype && out->count < MAX_ANS) {
            if (type == 1 && rdlen == 4) {
                memcpy(out->addrs[out->count], buf + p, 4);
                out->fams[out->count++] = AF_INET;
            } else if (type == 28 && rdlen == 16) {
                memcpy(out->addrs[out->count], buf + p, 16);
                out->fams[out->count++] = AF_INET6;
            }
        }
        p += rdlen;
    }
    if (out->count > 0) return 1;
    if (rcode == 3) return -1;           // NXDOMAIN: definitive
    if (rcode == 0) return -1;           // NOERROR with no matching records: definitive
    return 0;
}

static int load_fallback_servers(unsigned int *servers, int max) {
    int n = 0;
    // router gateway, if the route table is readable (Android may deny it)
    FILE *f = fopen("/proc/net/route", "r");
    if (f) {
        char line[256];
        if (fgets(line, sizeof line, f)) {           // header
            while (n < max && fgets(line, sizeof line, f)) {
                char iface[32];
                unsigned dest, gw;
                if (sscanf(line, "%31s %x %x", iface, &dest, &gw) == 3 &&
                    dest == 0 && gw != 0) {
                    servers[n++] = gw;               // already network order
                }
            }
        }
        fclose(f);
    }
    const char *env = getenv("QODER_DNS_FALLBACK");
    if (env && *env) {
        char tmp[256];
        snprintf(tmp, sizeof tmp, "%s", env);
        char *save = 0;
        for (char *t = strtok_r(tmp, ",: ", &save); t && n < max; t = strtok_r(0, ",: ", &save)) {
            struct in_addr a;
            if (inet_aton(t, &a)) servers[n++] = a.s_addr;
        }
    }
    static const char *defs[] = {"1.1.1.1", "8.8.8.8", "9.9.9.9"};
    for (int i = 0; i < 3 && n < max; i++) {
        struct in_addr a;
        if (inet_aton(defs[i], &a)) {
            int dup = 0;
            for (int k = 0; k < n; k++) if (servers[k] == a.s_addr) dup = 1;
            if (!dup) servers[n++] = a.s_addr;
        }
    }
    return n;
}

static int resolve_udp(const char *name, int qtype, struct rr *out) {
    unsigned int servers[8];
    int ns = load_fallback_servers(servers, 3);
    out->count = 0;
    unsigned short id = (unsigned short)(getpid() * 31 + (int)now_s());
    unsigned char q[512];
    int qn = make_query(q, name, qtype, id);
    if (qn < 0) return 0;
    for (int i = 0; i < ns; i++) {
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) continue;
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(53);
        a.sin_addr.s_addr = servers[i];
        int ok = 0;
        if (sendto(s, q, qn, 0, (struct sockaddr *)&a, sizeof a) == qn) {
            struct pollfd pf = { s, POLLIN, 0 };
            if (poll(&pf, 1, UDP_TIMEOUT_MS) > 0) {
                unsigned char r[1500];
                ssize_t rn = recvfrom(s, r, sizeof r, 0, 0, 0);
                if (rn > 12) {
                    int pr = parse_dns_reply(r, (int)rn, id, qtype, out);
                    if (pr > 0) ok = 1;
                    else if (pr < 0) { close(s); return -1; } // definitive empty
                }
            }
        }
        close(s);
        if (ok) return 1;
    }
    return 0;
}

// Build a DNS response for the query in q[0..qlen). -1: ignore packet.
static int build_response(const unsigned char *q, int qlen, unsigned char *r, int rcap) {
    if (qlen < 12 || (q[2] & 0x80)) return -1;
    int qd = (q[4] << 8) | q[5];
    if (qd < 1) return -1;
    int p = 12;
    char name[300];
    int nl = 0;
    for (;;) {
        if (p >= qlen) return -1;
        int l = q[p++];
        if (l == 0) break;
        if ((l & 0xC0) || p + l > qlen || nl + l + 2 >= (int)sizeof(name)) return -1;
        if (nl) name[nl++] = '.';
        memcpy(name + nl, q + p, l);
        nl += l;
        p += l;
    }
    name[nl] = 0;
    if (p + 4 > qlen) return -1;
    int qtype = (q[p] << 8) | q[p + 1];
    int qclass = (q[p + 2] << 8) | q[p + 3];
    int qend = p + 4;

    struct rr rr;
    rr.count = 0;
    int rcode = 0;
    if (qclass != 1) {
        rcode = 4;
    } else if (qtype == 1 || qtype == 28) {
        if (!cache_get(name, qtype, &rr)) {
            int found = resolve_netd(name, qtype, &rr);
            dlog(" netd %s type=%d -> %d", name, qtype, found);
            if (found == 0) found = resolve_udp(name, qtype, &rr);
            dlog(" udp %s type=%d -> %d", name, qtype, found);
            if (found > 0) {
                cache_put(name, qtype, &rr);
            } else if (found < 0) {
                rr.count = 0;
                cache_put(name, qtype, &rr);   // negative cache (expiry handles TTL)
            } else {
                rcode = 2;
            }
        }
    }
    int nrec = rr.count;
    dlog("q name=%s type=%d cached=%d ans=%d", name, qtype, rr.count, nrec);
    while (nrec > 0 && qend + nrec * (2 + 10 + 16) > 512) nrec--;
    if (qend + nrec * (2 + 10 + 16) > rcap) return -1;

    memcpy(r, q, qend);
    r[2] = (unsigned char)((q[2] & 0x01) | 0x80);
    r[3] = (unsigned char)(0x80 | (q[3] & 0x10) | rcode);
    r[4] = 0; r[5] = 1;
    r[6] = (unsigned char)(nrec >> 8); r[7] = (unsigned char)(nrec & 0xff);
    r[8] = r[9] = r[10] = r[11] = 0;
    int po = qend;
    for (int i = 0; i < nrec; i++) {
        r[po++] = 0xC0; r[po++] = 0x0C;
        int t = (rr.fams[i] == AF_INET) ? 1 : 28;
        int rl = (rr.fams[i] == AF_INET) ? 4 : 16;
        r[po++] = 0; r[po++] = (unsigned char)t;
        r[po++] = 0; r[po++] = 1;
        r[po++] = 0; r[po++] = 0; r[po++] = 0; r[po++] = ANS_TTL;
        r[po++] = 0; r[po++] = (unsigned char)rl;
        memcpy(r + po, rr.addrs[i], rl);
        po += rl;
    }
    return po;
}

int main(int argc, char **argv) {
    int port = DEF_PORT;
    const char *pidfile = 0;
    const char *logpath = getenv("QODER_DNS_LOG");
    if (logpath && *logpath) logf = fopen(logpath, "a");
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pidfile") && i + 1 < argc) pidfile = argv[++i];
        else if (!strcmp(argv[i], "--probe")) return probe(port, 400) == 0 ? 0 : 1;
        else if (!strcmp(argv[i], "--test-client") && i + 1 < argc) {
            int s = socket(AF_INET, SOCK_DGRAM, 0);
            struct sockaddr_in a;
            memset(&a, 0, sizeof a);
            a.sin_family = AF_INET;
            a.sin_port = htons(port);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            unsigned char q[512], r[1500];
            int qn = make_query(q, argv[i + 1], 1, 0x1234);
            struct timeval tv0, tv1;
            gettimeofday(&tv0, 0);
            sendto(s, q, qn, 0, (struct sockaddr *)&a, sizeof a);
            struct pollfd pf = { s, POLLIN, 0 };
            int pr = poll(&pf, 1, 9000);
            gettimeofday(&tv1, 0);
            long ms = (tv1.tv_sec - tv0.tv_sec) * 1000 + (tv1.tv_usec - tv0.tv_usec) / 1000;
            if (pr <= 0) { printf("client %s: TIMEOUT (%ldms)\n", argv[i + 1], ms); return 1; }
            ssize_t rn = recvfrom(s, r, sizeof r, 0, 0, 0);
            close(s);
            if (rn < 12) { printf("client %s: short reply\n", argv[i + 1]); return 1; }
            int rcode = r[3] & 0xf;
            int an = (r[6] << 8) | r[7];
            printf("client %s: rcode=%d answers=%d (%ldms)\n", argv[i + 1], rcode, an, ms);
            return rcode == 0 ? 0 : 1;
        }
        else if (!strcmp(argv[i], "--test-udp") && i + 1 < argc) {
            struct rr rr;
            rr.count = 0;
            time_t t0 = now_s();
            int ok = resolve_udp(argv[i + 1], 1, &rr);
            char buf[64];
            for (int k = 0; k < rr.count; k++)
                if (rr.fams[k] == AF_INET) {
                    inet_ntop(AF_INET, rr.addrs[k], buf, sizeof buf);
                    printf("UDP %s -> %s (%lds)\n", argv[i + 1], buf, (long)(now_s() - t0));
                }
            if (!ok || rr.count == 0) { printf("UDP %s -> FAIL\n", argv[i + 1]); return 1; }
            return 0;
        }
        else if (!strcmp(argv[i], "--test-resolve") && i + 1 < argc) {
            struct rr rr;
            rr.count = 0;
            time_t t0 = now_s();
            int ok = resolve_netd(argv[i + 1], 1, &rr);
            if (ok <= 0) ok = resolve_udp(argv[i + 1], 1, &rr);
            char buf[64];
            for (int k = 0; k < rr.count; k++)
                if (rr.fams[k] == AF_INET) {
                    inet_ntop(AF_INET, rr.addrs[k], buf, sizeof buf);
                    printf("%s -> %s (%lds)\n", argv[i + 1], buf, (long)(now_s() - t0));
                }
            if (rr.count == 0) { printf("%s -> FAIL\n", argv[i + 1]); return 1; }
            return 0;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, 0);
    sigaction(SIGINT, &sa, 0);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);         // children are fire-and-forget
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        return probe(port, 1000) == 0 ? 0 : 1;
    }
    if (pidfile) {
        FILE *f = fopen(pidfile, "w");
        if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
    }
    time_t last = now_s();
    for (;;) {
        struct pollfd pf = { s, POLLIN, 0 };
        int pr = poll(&pf, 1, 1000);
        if (pr < 0 && errno != EINTR) break;
        if (pr > 0) {
            unsigned char q[1500], r[1500];
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            ssize_t qn = recvfrom(s, q, sizeof q, 0, (struct sockaddr *)&from, &fl);
            if (qn > 0) {
                last = now_s();
                int rn = build_response(q, (int)qn, r, sizeof r);
                dlog("recv %d bytes -> reply %d", (int)qn, rn);
                if (rn > 0) sendto(s, r, rn, 0, (struct sockaddr *)&from, fl);
            }
        }
        if (got_term && now_s() - last > 30) break;
    }
    close(s);
    return 0;
}
