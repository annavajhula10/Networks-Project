/*
 * peer.c - multithreaded peer for the CS 4390 P2P file sharing project (final version).
 *
 * Threads:  * server thread  : accepts other peers and serves <= 1024-byte file chunks
 *             (one detached thread per connected peer)
 *           * update thread  : resumes incomplete cached downloads on startup & periodically,
 *             and sends updatetracker for shared files every N seconds
 *           * downloader pool: one worker thread per peer listed in a tracker file, each
 *             taking mutually exclusive 128 KiB segments (sequentially chosen, peers ordered
 *             by newest timestamp), persisting progress in cache/ and resuming cleanly
 * Config:   clientThreadConfig.cfg  -> line1 tracker port, line2 tracker IP, last line = update interval (s)
 *           serverThreadConfig.cfg  -> line1 listen port, last line = shared folder
 * Usage:    ./peer                        interactive prompt (server + update threads running)
 *           ./peer serve                  run server + update threads only (no prompt)
 *           ./peer list | get F | createtracker F desc | updatetracker F start end | send "<raw msg>"
 * Environment: PEER_ID (label printed in front of every log line), PEER_THROTTLE_US (demo only:
 *           microseconds slept after each chunk so that multi-peer downloads are visible on loopback).
 * Adapted from the course skeleton peer.c and Beej's Guide to Network Programming.
 */
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include "common.h"
#include "md5.h"

#define SEG_SIZE 131072             /* segment = unit of work handed to a worker thread */
#define MAX_PEERS 32

static char g_id[64] = "peer";
static char g_tip[64] = "127.0.0.1"; static int g_tport = 3490; static int g_interval = 900;
static int  g_lport = 2097; static char g_dir[256] = "shared";
static int  g_throttle = 0;
static char g_myip[64] = "";
static pthread_mutex_t g_log = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_dl_lock = PTHREAD_MUTEX_INITIALIZER;

#define LOG(...) do { pthread_mutex_lock(&g_log); printf("[%s] ", g_id); printf(__VA_ARGS__); printf("\n"); fflush(stdout); pthread_mutex_unlock(&g_log); } while (0)

static int valid_fname(const char *name) {
    return name && name[0] && !strchr(name, '/') && !strchr(name, '\\') && !strstr(name, "..");
}

/* normalize "<base>" or "<base>.track" -> "<base>.track" */
static void normalize_track_name(const char *arg, char *out, size_t max) {
    size_t l;
    snprintf(out, max, "%s", arg);
    l = strlen(out);
    if (!(l > 6 && !strcmp(out + l - 6, ".track")))
        snprintf(out + l, max - l, ".track");
}

/* strip ".track" suffix -> "<base>" */
static void base_from_track(const char *tname, char *out, size_t max) {
    size_t l = strlen(tname);
    if (l > 6 && !strcmp(tname + l - 6, ".track"))
        snprintf(out, max, "%.*s", (int)(l - 6), tname);
    else
        snprintf(out, max, "%s", tname);
}

/* ---- tracker connection: returns socket or -1, and learns our own IP from the socket ---- */
static int tracker_connect(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a, me; socklen_t l = sizeof me;
    if (s < 0) return -1;
    set_sock_timeout(s, 10);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(g_tport);
    if (inet_pton(AF_INET, g_tip, &a.sin_addr) != 1) { close(s); return -1; }
    if (connect(s, (struct sockaddr *)&a, sizeof a) == -1) { close(s); return -1; }
    if (getsockname(s, (struct sockaddr *)&me, &l) == 0) inet_ntop(AF_INET, &me.sin_addr, g_myip, sizeof g_myip);
    return s;
}

/* send one message to tracker, read one line of reply into reply */
static int tracker_oneline(const char *msg, char *reply, int max) {
    int s = tracker_connect();
    if (s < 0) { LOG("cannot connect to tracker %s:%d", g_tip, g_tport); return -1; }
    if (sendall(s, msg, strlen(msg)) < 0 || recvline(s, reply, max) < 0) { LOG("tracker I/O failure"); close(s); return -1; }
    close(s);
    reply[strcspn(reply, "\r\n")] = '\0';
    return 0;
}

/* learn our own IP without generating tracker traffic: connect() on a UDP socket only picks a route */
static void learn_ip(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0); struct sockaddr_in a, me; socklen_t l = sizeof me;
    if (s < 0) return;
    memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(g_tport);
    inet_pton(AF_INET, g_tip, &a.sin_addr);
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&me, &l) == 0)
        inet_ntop(AF_INET, &me.sin_addr, g_myip, sizeof g_myip);
    close(s);
}

static long file_size(const char *path) { struct stat st; return stat(path, &st) ? -1 : (long)st.st_size; }

/* ---------------- commands ---------------- */
static void cmd_list(void) {
    char line[MAXLINE]; int s = tracker_connect();
    if (s < 0) { LOG("cannot connect to tracker %s:%d", g_tip, g_tport); return; }
    LOG("List");
    if (sendall(s, "<REQ LIST>\n", 11) < 0) { LOG("tracker I/O failure"); close(s); return; }
    while (recvline(s, line, sizeof line) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        printf("    %s\n", line);
        if (!strcmp(line, "<REP LIST END>")) break;
    }
    close(s);
}

static void cmd_create(const char *name, const char *desc) {
    char path[512], cpath[512], md5[33], msg[MAXLINE], reply[256]; long sz;
    if (!valid_fname(name)) { LOG("createtracker: invalid filename '%s'", name); return; }
    snprintf(cpath, sizeof cpath, "cache/%s.track", name);
    if (access(cpath, F_OK) == 0) { LOG("createtracker: %s is still incomplete in cache", name); return; }
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    if ((sz = file_size(path)) < 0 || md5_file(path, md5) < 0) { LOG("createtracker: cannot read %s", path); return; }
    learn_ip();
    snprintf(msg, sizeof msg, "<createtracker %s %ld %s %s %s %d>\n", name, sz, desc, md5, g_myip, g_lport);
    LOG("createtracker %s %ld %s %s %s %d", name, sz, desc, md5, g_myip, g_lport);
    if (tracker_oneline(msg, reply, sizeof reply) == 0) LOG("tracker replied %s", reply);
}

static int send_update(const char *name, long start, long end) {
    char msg[MAXLINE], reply[256];
    learn_ip();
    snprintf(msg, sizeof msg, "<updatetracker %s %ld %ld %s %d>\n", name, start, end, g_myip, g_lport);
    if (tracker_oneline(msg, reply, sizeof reply) < 0) return -1;
    LOG("updatetracker %s %ld %ld -> %s", name, start, end, reply);
    return 0;
}

/* ---------------- tracker file & download state persistence ---------------- */
typedef struct { char ip[64]; int port; long start, end, ts; } pent_t;
typedef struct { char name[256], md5[40]; long size; pent_t p[MAX_PEERS]; int np; } tfile_t;

static int parse_tracker(char *content, tfile_t *t) {
    char *save, *l; memset(t, 0, sizeof *t);
    for (l = strtok_r(content, "\r\n", &save); l; l = strtok_r(NULL, "\r\n", &save)) {
        if (l[0] == '#') continue;                       /* comments are ignored */
        if (!strncmp(l, "Filename: ", 10)) snprintf(t->name, sizeof t->name, "%s", l + 10);
        else if (!strncmp(l, "Filesize: ", 10)) t->size = atol(l + 10);
        else if (!strncmp(l, "MD5: ", 5)) snprintf(t->md5, sizeof t->md5, "%s", l + 5);
        else if (isdigit((unsigned char)l[0]) && t->np < MAX_PEERS) {
            pent_t *p = &t->p[t->np]; char ip[64];
            if (sscanf(l, "%63[^:]:%d:%ld:%ld:%ld", ip, &p->port, &p->start, &p->end, &p->ts) == 5) {
                snprintf(p->ip, sizeof p->ip, "%s", ip); t->np++;
            }
        }
    }
    return (t->name[0] && valid_fname(t->name) && t->size > 0) ? 0 : -1;
}

static int cmp_newest(const void *a, const void *b) {
    long ta = ((const pent_t *)a)->ts, tb = ((const pent_t *)b)->ts;
    return (tb > ta) - (tb < ta);
}

static void save_dl_state(const char *spath, long size, int nseg, const char *state) {
    FILE *f = fopen(spath, "w"); int i;
    if (!f) return;
    fprintf(f, "%ld %d %d\n", size, SEG_SIZE, nseg);
    for (i = 0; i < nseg; i++) fputc(state[i] == 2 ? '2' : '0', f);
    fputc('\n', f);
    fclose(f);
}

static int load_dl_state(const char *spath, long size, int nseg, char *state) {
    FILE *f = fopen(spath, "r"); long fsz = 0; int ssz = 0, fn = 0, i;
    if (!f) return -1;
    if (fscanf(f, "%ld %d %d\n", &fsz, &ssz, &fn) != 3 || fsz != size || ssz != SEG_SIZE || fn != nseg) {
        fclose(f);
        return -1;
    }
    for (i = 0; i < nseg; i++) {
        int ch = fgetc(f);
        if (ch == EOF) { fclose(f); return -1; }
        state[i] = (ch == '2') ? 2 : 0;
    }
    fclose(f);
    return 0;
}

static long contig_bytes(const char *state, int nseg, long total) {
    int i; long end = 0;
    for (i = 0; i < nseg; i++) {
        if (state[i] != 2) break;
        end = (long)(i + 1) * SEG_SIZE;
        if (end > total) end = total;
    }
    return end;
}

/* ---------------- download (multi-threaded) ---------------- */
typedef struct {
    tfile_t *t; int fd; int nseg; char *state;          /* state: 0 free, 1 claimed, 2 done */
    char spath[512]; long last_reported;
    pthread_mutex_t lock;
} dl_t;
typedef struct { dl_t *d; pent_t p; } worker_arg_t;

static int connect_peer(const char *ip, int port) {
    int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in a;
    if (s < 0) return -1;
    set_sock_timeout(s, 10);
    memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) { close(s); return -1; }
    if (connect(s, (struct sockaddr *)&a, sizeof a) == -1) { close(s); return -1; }
    { int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); }
    return s;
}

static void *dl_worker(void *arg) {
    worker_arg_t *w = arg; dl_t *d = w->d; int s;
    s = connect_peer(w->p.ip, w->p.port);
    if (s < 0) { LOG("peer %s:%d unreachable (stale tracker entry), skipping", w->p.ip, w->p.port); return NULL; }
    for (;;) {
        int seg = -1, i; long off, segs, sege, contig = 0; int do_update = 0;
        pthread_mutex_lock(&d->lock);
        for (i = 0; i < d->nseg; i++) {                  /* sequential selection of the next free segment */
            long a = (long)i * SEG_SIZE, b = a + SEG_SIZE; if (b > d->t->size) b = d->t->size;
            if (d->state[i] == 0 && w->p.start <= a && w->p.end >= b) { d->state[i] = 1; seg = i; break; }
        }
        pthread_mutex_unlock(&d->lock);
        if (seg < 0) break;
        segs = (long)seg * SEG_SIZE; sege = segs + SEG_SIZE; if (sege > d->t->size) sege = d->t->size;
        LOG("downloading %ld to %ld bytes of %s from %s %d", segs, sege, d->t->name, w->p.ip, w->p.port);
        for (off = segs; off < sege; off += CHUNK_MAX) {
            char req[512], hdr[128], buf[CHUNK_MAX]; long want = sege - off, got;
            if (want > CHUNK_MAX) want = CHUNK_MAX;
            snprintf(req, sizeof req, "<GET %s %ld %ld>\n", d->t->name, off, want);
            if (sendall(s, req, strlen(req)) < 0 || recvline(s, hdr, sizeof hdr) < 0 ||
                sscanf(hdr, "<REP CHUNK %ld>", &got) != 1 || got != want || recvall(s, buf, got) < 0 ||
                pwrite(d->fd, buf, got, off) != got) {
                LOG("segment %d from %s:%d failed, releasing it", seg, w->p.ip, w->p.port);
                pthread_mutex_lock(&d->lock); d->state[seg] = 0; pthread_mutex_unlock(&d->lock);
                close(s); return NULL;
            }
            if (g_throttle) usleep(g_throttle);
        }
        pthread_mutex_lock(&d->lock);
        d->state[seg] = 2;
        save_dl_state(d->spath, d->t->size, d->nseg, d->state);
        contig = contig_bytes(d->state, d->nseg, d->t->size);
        if (contig > d->last_reported && contig < d->t->size) {
            d->last_reported = contig;
            do_update = 1;
        }
        pthread_mutex_unlock(&d->lock);
        if (do_update) {
            char umsg[MAXLINE], reply[256];
            snprintf(umsg, sizeof umsg, "<updatetracker %s 0 %ld %s %d>\n", d->t->name, contig, g_myip, g_lport);
            tracker_oneline(umsg, reply, sizeof reply);
        }
    }
    close(s);
    return NULL;
}

static void cmd_get(const char *arg) {
    char name[256], base[256], msg[512], line[MAXLINE], md5calc[33], path[512], spath[512], cp[512];
    char *content = NULL, *tcopy; size_t clen = 0, cap = 4096;
    int s, done = 0, i; tfile_t t; int ok = 0;

    if (!valid_fname(arg)) { LOG("Get: invalid filename '%s'", arg); return; }
    normalize_track_name(arg, name, sizeof name);
    base_from_track(name, base, sizeof base);

    pthread_mutex_lock(&g_dl_lock);
    LOG("Get %s", base);
    if ((s = tracker_connect()) < 0) { LOG("cannot connect to tracker %s:%d", g_tip, g_tport); pthread_mutex_unlock(&g_dl_lock); return; }
    snprintf(msg, sizeof msg, "<GET %s>\n", name);
    if (sendall(s, msg, strlen(msg)) < 0 || recvline(s, line, sizeof line) < 0 || strcmp(line, "<REP GET BEGIN>\n")) {
        LOG("tracker has no tracker file %s", name); close(s); pthread_mutex_unlock(&g_dl_lock); return;
    }
    content = malloc(cap);
    if (!content) { close(s); pthread_mutex_unlock(&g_dl_lock); return; }
    while (!done && recvline(s, line, sizeof line) > 0) {           /* collect lines until END marker */
        if (!strncmp(line, "<REP GET END ", 13)) {
            md5_buf(content, clen, md5calc);
            line[strcspn(line, ">\r\n")] = '\0';
            ok = !strcmp(line + 13, md5calc); done = 1;
        } else {
            size_t n = strlen(line);
            if (clen + n + 1 > cap) { cap *= 2; content = realloc(content, cap); }
            memcpy(content + clen, line, n); clen += n;
        }
    }
    close(s);
    if (!ok) { LOG("tracker file MD5 mismatch / truncated, discarding"); free(content); pthread_mutex_unlock(&g_dl_lock); return; }
    content[clen] = '\0';
    mkdir("cache", 0755);                                              /* save tracker file in local cache */
    snprintf(cp, sizeof cp, "cache/%s", name);
    { FILE *f = fopen(cp, "w"); if (f) { fwrite(content, 1, clen, f); fclose(f); } }
    tcopy = strdup(content);
    if (parse_tracker(tcopy, &t) < 0) { LOG("malformed tracker file"); free(content); free(tcopy); pthread_mutex_unlock(&g_dl_lock); return; }
    free(content); free(tcopy);
    LOG("tracker file for %s received, MD5 verified (%d peers listed)", t.name, t.np);
    qsort(t.p, t.np, sizeof(pent_t), cmp_newest);                     /* newest timestamp first */

    snprintf(path, sizeof path, "%s/%s", g_dir, t.name);
    snprintf(spath, sizeof spath, "cache/%s.state", t.name);
    {   /* build/resume download state and spawn one thread per remote peer */
        dl_t d; pthread_t th[MAX_PEERS]; worker_arg_t wa[MAX_PEERS]; int nt = 0, remaining = 0, resumed = 0;
        memset(&d, 0, sizeof d);
        d.t = &t; d.nseg = (int)((t.size + SEG_SIZE - 1) / SEG_SIZE); d.state = calloc(d.nseg, 1);
        snprintf(d.spath, sizeof d.spath, "%s", spath);
        pthread_mutex_init(&d.lock, NULL);
        mkdir(g_dir, 0755);

        if (file_size(path) == t.size && load_dl_state(spath, t.size, d.nseg, d.state) == 0) {
            for (i = 0; i < d.nseg; i++) if (d.state[i] == 2) resumed++;
            d.last_reported = contig_bytes(d.state, d.nseg, t.size);
            if (resumed > 0) LOG("resuming %s (%d/%d segments already on disk)", t.name, resumed, d.nseg);
        }
        if ((d.fd = open(path, O_CREAT | O_RDWR, 0644)) < 0 || ftruncate(d.fd, t.size) < 0) {
            LOG("cannot create %s", path);
            if (d.fd >= 0) close(d.fd);
            free(d.state); pthread_mutex_unlock(&g_dl_lock); return;
        }
        save_dl_state(spath, t.size, d.nseg, d.state);

        for (i = 0; i < t.np; i++) {
            if (!strcmp(t.p[i].ip, g_myip) && t.p[i].port == g_lport) continue;   /* skip ourselves */
            wa[nt].d = &d; wa[nt].p = t.p[i];
            if (pthread_create(&th[nt], NULL, dl_worker, &wa[nt]) == 0) nt++;
        }
        LOG("started %d download thread(s)", nt);
        for (i = 0; i < nt; i++) pthread_join(th[i], NULL);
        for (i = 0; i < d.nseg; i++) if (d.state[i] != 2) remaining++;
        close(d.fd); free(d.state);
        if (remaining) {
            LOG("%d of %d segments still missing; will retry at next refresh", remaining, d.nseg);
            pthread_mutex_unlock(&g_dl_lock);
            return;
        }
    }
    if (md5_file(path, md5calc) == 0 && !strcmp(md5calc, t.md5)) {
        LOG("File %s download complete (%ld bytes, MD5 OK)", t.name, t.size);
        remove(cp); remove(spath);                                     /* complete: drop cached tracker & state */
        send_update(t.name, 0, t.size);                                /* become a seed */
    } else {
        LOG("File %s MD5 mismatch after download; resetting state for retry", t.name);
        remove(spath);
    }
    pthread_mutex_unlock(&g_dl_lock);
}

/* resume all incomplete files currently recorded in cache/ */
static void resume_cached(void) {
    DIR *d = opendir("cache"); struct dirent *e;
    char list[64][256]; int cnt = 0, i;
    if (!d) return;
    while ((e = readdir(d)) && cnt < 64) {
        size_t l = strlen(e->d_name);
        if (l > 6 && l < sizeof(list[0]) && !strcmp(e->d_name + l - 6, ".track"))
            snprintf(list[cnt++], sizeof(list[0]), "%s", e->d_name);
    }
    closedir(d);
    for (i = 0; i < cnt; i++) {
        char base[256], spath[512], msg[MAXLINE], reply[256];
        long fsz = 0, contig = 0; int ssz = 0, nseg = 0;
        base_from_track(list[i], base, sizeof base);
        snprintf(spath, sizeof spath, "cache/%s.state", base);
        {
            FILE *f = fopen(spath, "r");
            if (f && fscanf(f, "%ld %d %d\n", &fsz, &ssz, &nseg) == 3 && nseg > 0 && nseg < 65536) {
                char *st = calloc((size_t)nseg, 1); int j;
                if (st) {
                    for (j = 0; j < nseg; j++) { int c = fgetc(f); st[j] = (c == '2') ? 2 : 0; }
                    contig = contig_bytes(st, nseg, fsz);
                    free(st);
                }
            }
            if (f) fclose(f);
        }
        if (contig > 0) {
            learn_ip();
            snprintf(msg, sizeof msg, "<updatetracker %s 0 %ld %s %d>\n", base, contig, g_myip, g_lport);
            tracker_oneline(msg, reply, sizeof reply);
        }
        cmd_get(list[i]);
    }
}

/* ---------------- server thread: serve chunks to other peers ---------------- */
static void *serve_conn(void *arg) {
    int fd = (int)(long)arg; char line[MAXLINE];
    set_sock_timeout(fd, 15);
    while (recvline(fd, line, sizeof line) > 0) {                      /* several requests per connection */
        char name[256], path[512], buf[CHUNK_MAX]; long start, len; FILE *f; size_t n;
        strip_msg(line);
        if (sscanf(line, "GET %255s %ld %ld", name, &start, &len) != 3 || !valid_fname(name)) {
            sendall(fd, "<GET invalid>\n", 14); continue;
        }
        if (len > CHUNK_MAX || len <= 0 || start < 0) {
            sendall(fd, "<GET invalid>\n", 14);
            LOG("rejected chunk request of %ld bytes (limit %d)", len, CHUNK_MAX);
            continue;
        }
        snprintf(path, sizeof path, "%s/%s", g_dir, name);
        if (!(f = fopen(path, "rb"))) { sendall(fd, "<GET ferr>\n", 11); continue; }
        if (fseek(f, start, SEEK_SET) != 0) { fclose(f); sendall(fd, "<GET ferr>\n", 11); continue; }
        n = fread(buf, 1, (size_t)len, f); fclose(f);
        {   /* header and data go out in ONE send() so Nagle/delayed-ACK does not stall every chunk */
            char out[CHUNK_MAX + 64]; int h = snprintf(out, 64, "<REP CHUNK %zu>\n", n);
            memcpy(out + h, buf, n); sendall(fd, out, (size_t)(h + n));
        }
        if (start % SEG_SIZE == 0) LOG("serving %s bytes %ld.. to a peer", name, start);
    }
    close(fd);
    return NULL;
}

static void *server_thread(void *arg) {
    int ls = socket(AF_INET, SOCK_STREAM, 0), yes = 1; struct sockaddr_in me; (void)arg;
    if (ls < 0) { perror("peer server socket"); exit(1); }
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    memset(&me, 0, sizeof me); me.sin_family = AF_INET; me.sin_port = htons(g_lport); me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&me, sizeof me) == -1 || listen(ls, 20) == -1) { perror("peer server bind/listen"); exit(1); }
    LOG("server thread listening on %s:%d, sharing folder '%s'", g_myip[0] ? g_myip : "0.0.0.0", g_lport, g_dir);
    for (;;) {
        int c = accept(ls, NULL, NULL), one = 1; pthread_t t;
        if (c < 0) continue;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        if (pthread_create(&t, NULL, serve_conn, (void *)(long)c) == 0) pthread_detach(t); else close(c);
    }
    return NULL;
}

/* ---------------- periodic updatetracker + incomplete-file resume thread ---------------- */
static void *update_thread(void *arg) {
    (void)arg;
    resume_cached();                                                   /* resume any incomplete cached downloads at startup */
    for (;;) {
        DIR *d; struct dirent *e;
        sleep((unsigned int)(g_interval > 0 ? g_interval : 900));
        resume_cached();                                               /* fetch latest trackers & retry incomplete files */
        d = opendir(g_dir);
        while (d && (e = readdir(d))) {
            long sz; char p[512], cpath[512];
            if (e->d_name[0] == '.') continue;
            snprintf(cpath, sizeof cpath, "cache/%s.track", e->d_name);
            if (access(cpath, F_OK) == 0) continue;                    /* still incomplete: handled by resume_cached */
            snprintf(p, sizeof p, "%s/%s", g_dir, e->d_name);
            if ((sz = file_size(p)) > 0) send_update(e->d_name, 0, sz);
        }
        if (d) closedir(d);
    }
    return NULL;
}

/* ---------------- raw protocol helper & status ---------------- */
static void cmd_send_raw(const char *raw) {
    char m[MAXLINE], line[MAXLINE], norm[MAXLINE]; int s, mode = 0;
    snprintf(norm, sizeof norm, "%s", raw);
    strip_msg(norm);
    if (!strcasecmp(norm, "REQ LIST")) mode = 1;
    else if (!strncasecmp(norm, "GET ", 4)) mode = 2;

    snprintf(m, sizeof m, "%s\n", raw);
    s = tracker_connect();
    if (s < 0) { LOG("cannot connect to tracker %s:%d", g_tip, g_tport); return; }
    if (sendall(s, m, strlen(m)) < 0) { LOG("tracker I/O failure"); close(s); return; }
    while (recvline(s, line, sizeof line) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        printf("    %s\n", line);
        if (mode == 1) {
            if (!strcmp(line, "<REP LIST END>")) break;
        } else if (mode == 2) {
            if (!strncmp(line, "<REP GET END ", 13) || !strcmp(line, "<GET invalid>")) break;
        } else {
            break;
        }
    }
    close(s);
}

static void cmd_status(void) {
    DIR *d; struct dirent *e;
    learn_ip();
    printf("[%s] IP=%s listen_port=%d tracker=%s:%d interval=%ds shared='%s'\n",
           g_id, g_myip, g_lport, g_tip, g_tport, g_interval, g_dir);
    printf("  Shared files:\n");
    d = opendir(g_dir);
    while (d && (e = readdir(d))) {
        char p[512], cpath[512];
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof p, "%s/%s", g_dir, e->d_name);
        snprintf(cpath, sizeof cpath, "cache/%s.track", e->d_name);
        printf("    %s (%ld bytes%s)\n", e->d_name, file_size(p), access(cpath, F_OK) == 0 ? ", INCOMPLETE" : "");
    }
    if (d) closedir(d);
}

/* ---------------- command dispatch ---------------- */
static void print_help(void) {
    printf("commands: list | get F | createtracker F desc | updatetracker F start end | send <msg> | status | help | quit\n");
}

static void run_cmd(char *line) {
    char *a[16]; int n = 0; char *s;
    line[strcspn(line, "\r\n")] = '\0';
    if (!strncasecmp(line, "send ", 5)) {                              /* raw manual protocol message */
        cmd_send_raw(line + 5);
        return;
    }
    for (s = strtok(line, " \t"); s && n < 16; s = strtok(NULL, " \t")) a[n++] = s;
    if (n == 0) return;
    if (!strcasecmp(a[0], "list")) cmd_list();
    else if (!strcasecmp(a[0], "get") && n >= 2) cmd_get(a[1]);
    else if ((!strcasecmp(a[0], "createtracker") || !strcasecmp(a[0], "create")) && n >= 2) {
        char desc[512] = "none"; int i;
        if (n >= 3) {
            desc[0] = '\0';
            for (i = 2; i < n; i++) {
                if (i > 2) strncat(desc, "_", sizeof desc - strlen(desc) - 1);
                strncat(desc, a[i], sizeof desc - strlen(desc) - 1);
            }
        }
        cmd_create(a[1], desc);
    }
    else if ((!strcasecmp(a[0], "updatetracker") || !strcasecmp(a[0], "update")) && n >= 4)
        send_update(a[1], atol(a[2]), atol(a[3]));
    else if (!strcasecmp(a[0], "status")) cmd_status();
    else if (!strcasecmp(a[0], "help")) print_help();
    else print_help();
}

int main(int argc, char *argv[]) {
    char v[256]; pthread_t st, ut; int i;
    signal(SIGPIPE, SIG_IGN);
    if (getenv("PEER_ID")) snprintf(g_id, sizeof g_id, "%s", getenv("PEER_ID"));
    if (getenv("PEER_THROTTLE_US")) g_throttle = atoi(getenv("PEER_THROTTLE_US"));
    if (cfg_line("clientThreadConfig.cfg", 0, v, sizeof v) == 0) g_tport = atoi(v); else { fprintf(stderr, "missing clientThreadConfig.cfg\n"); return 1; }
    if (cfg_line("clientThreadConfig.cfg", 1, v, sizeof v) == 0) snprintf(g_tip, sizeof g_tip, "%.63s", v);
    if (cfg_line("clientThreadConfig.cfg", 2, v, sizeof v) == 0) g_interval = atoi(v);
    if (cfg_line("serverThreadConfig.cfg", 0, v, sizeof v) == 0) g_lport = atoi(v); else { fprintf(stderr, "missing serverThreadConfig.cfg\n"); return 1; }
    if (cfg_line("serverThreadConfig.cfg", 1, v, sizeof v) == 0) snprintf(g_dir, sizeof g_dir, "%s", v);
    mkdir(g_dir, 0755);
    mkdir("cache", 0755);
    learn_ip();

    if (argc > 1 && strcmp(argv[1], "serve") && strcmp(argv[1], "send")) {       /* one-shot command, no server threads */
        char line[MAXLINE] = "";
        for (i = 1; i < argc; i++) { strncat(line, argv[i], sizeof line - strlen(line) - 2); strcat(line, " "); }
        run_cmd(line); return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "send")) { cmd_send_raw(argv[2]); return 0; }

    pthread_create(&st, NULL, server_thread, NULL);
    usleep(200000);
    pthread_create(&ut, NULL, update_thread, NULL);
    if (argc > 1) { pthread_join(st, NULL); return 0; }                          /* "serve": run forever */
    { char line[MAXLINE];                                                        /* interactive prompt */
      print_help();
      while (printf("%s> ", g_id), fflush(stdout), fgets(line, sizeof line, stdin)) {
          if (!strncasecmp(line, "quit", 4) || !strncasecmp(line, "exit", 4)) break;
          run_cmd(line);
      }
      if (feof(stdin)) pthread_join(st, NULL);                                   /* stdin closed: keep serving */
    }
    LOG("terminated");
    return 0;
}
