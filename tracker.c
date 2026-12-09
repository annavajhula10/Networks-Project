/*
 * tracker.c - multithreaded tracker server for the CS 4390 P2P file sharing project.
 * One worker thread (pthread) is created per incoming connection; each worker serves
 * exactly one request (LIST, GET, createtracker or updatetracker) and then closes it.
 * Config file "sconfig": line1 = port, line2 = shared directory (tracker files),
 *                        line3 (optional) = seconds after which a silent peer is dead.
 * Tracker files are stored as <dir>/<filename>.track in the format of the project spec.
 * Adapted from the course skeleton (fork-per-client) and Beej's Guide (sections 4-5).
 */
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include "common.h"
#include "md5.h"

static char  g_dir[256] = "torrents";
static int   g_port = 3490;
static long  g_dead_after = 1800;           /* peer is dead if no update for this long */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER; /* serialises tracker-file access */

typedef struct { int fd; struct sockaddr_in addr; } conn_t;

static void trackpath(char *out, size_t n, const char *name) {
    size_t l = strlen(name);
    if (l > 6 && !strcmp(name + l - 6, ".track")) snprintf(out, n, "%s/%s", g_dir, name);
    else snprintf(out, n, "%s/%s.track", g_dir, name);
}

/* reject path traversal or empty filenames */
static int valid_fname(const char *name) {
    return name && name[0] && !strchr(name, '/') && !strchr(name, '\\') && !strstr(name, "..");
}

/* read a whole file into a malloc'd, NUL-terminated buffer */
static char *slurp(const char *path, long *len) {
    FILE *f = fopen(path, "rb"); char *b; long n;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0) { fclose(f); return NULL; }
    rewind(f);
    b = malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    b[n] = '\0'; fclose(f); if (len) *len = n;
    return b;
}

/* ---------------- LIST ---------------- */
static void handle_list(int fd) {
    DIR *d; struct dirent *e; char names[256][256]; int cnt = 0, i;
    char out[MAXLINE], p[768];
    pthread_mutex_lock(&g_lock);
    d = opendir(g_dir);
    while (d && (e = readdir(d)) && cnt < 256) {
        size_t l = strlen(e->d_name);
        if (l > 6 && l < sizeof(names[0]) && !strcmp(e->d_name + l - 6, ".track"))
            snprintf(names[cnt++], sizeof(names[0]), "%s", e->d_name);
    }
    if (d) closedir(d);
    snprintf(out, sizeof out, "<REP LIST %d>\n", cnt);
    sendall(fd, out, strlen(out));
    for (i = 0; i < cnt; i++) {
        char *c; char size[64] = "0", md5[64] = "", fname[256];
        snprintf(p, sizeof p, "%.255s/%.255s", g_dir, names[i]);
        c = slurp(p, NULL);
        snprintf(fname, sizeof fname, "%.*s", (int)strlen(names[i]) - 6, names[i]);
        if (c) {
            char *l = strtok(c, "\n");
            while (l) {
                if (!strncmp(l, "Filesize: ", 10)) snprintf(size, sizeof size, "%s", l + 10);
                else if (!strncmp(l, "MD5: ", 5))  snprintf(md5, sizeof md5, "%s", l + 5);
                l = strtok(NULL, "\n");
            }
            free(c);
        }
        snprintf(out, sizeof out, "<%d %s %s %s>\n", i + 1, fname, size, md5);
        sendall(fd, out, strlen(out));
    }
    pthread_mutex_unlock(&g_lock);
    sendall(fd, "<REP LIST END>\n", 15);
    printf("[tracker] LIST served (%d files)\n", cnt);
}

/* ---------------- GET ---------------- */
static void handle_get(int fd, const char *name) {
    char path[768], md5[33], out[600]; char *c; long n;
    while (*name == ' ' || *name == '\t') name++;
    if (!valid_fname(name)) { sendall(fd, "<GET invalid>\n", 14); return; }
    trackpath(path, sizeof path, name);
    pthread_mutex_lock(&g_lock);
    c = slurp(path, &n);
    pthread_mutex_unlock(&g_lock);
    if (!c) { sendall(fd, "<GET invalid>\n", 14); printf("[tracker] GET %s: not found\n", name); return; }
    md5_buf(c, n, md5);
    sendall(fd, "<REP GET BEGIN>\n", 16);
    sendall(fd, c, n);
    if (n > 0 && c[n - 1] != '\n') sendall(fd, "\n", 1);
    snprintf(out, sizeof out, "<REP GET END %s>\n", md5);
    sendall(fd, out, strlen(out));
    free(c);
    printf("[tracker] GET %s served\n", name);
}

/* ---------------- createtracker ---------------- */
static void handle_create(int fd, char *msg) {
    /* createtracker filename filesize description md5 ip port */
    char *tok[8]; int n = 0; char path[768], reply[128]; FILE *f;
    char *s = strtok(msg, " ");
    while (s && n < 8) { tok[n++] = s; s = strtok(NULL, " "); }
    if (n != 7 || !valid_fname(tok[1])) { sendall(fd, "<createtracker fail>\n", 21); return; }
    trackpath(path, sizeof path, tok[1]);
    pthread_mutex_lock(&g_lock);
    if (access(path, F_OK) == 0) {
        pthread_mutex_unlock(&g_lock);
        sendall(fd, "<createtracker ferr>\n", 21);
        printf("[tracker] createtracker %s: already exists\n", tok[1]);
        return;
    }
    f = fopen(path, "w");
    if (!f) { pthread_mutex_unlock(&g_lock); sendall(fd, "<createtracker fail>\n", 21); return; }
    fprintf(f, "Filename: %s\nFilesize: %s\nDescription: %s\nMD5: %s\n#list of peers follows next\n"
               "%s:%s:0:%s:%ld\n", tok[1], tok[2], tok[3], tok[4], tok[5], tok[6], tok[2], (long)time(NULL));
    fclose(f);
    pthread_mutex_unlock(&g_lock);
    snprintf(reply, sizeof reply, "<createtracker succ>\n");
    sendall(fd, reply, strlen(reply));
    printf("[tracker] createtracker %s from %s:%s -> created\n", tok[1], tok[5], tok[6]);
}

/* ---------------- updatetracker ---------------- */
static void handle_update(int fd, char *msg) {
    /* updatetracker filename start end ip port */
    char *tok[8]; int n = 0; char path[768], reply[300], *c, *line, *save;
    char *s = strtok(msg, " ");
    while (s && n < 8) { tok[n++] = s; s = strtok(NULL, " "); }
    if (n != 6 || !valid_fname(tok[1])) { snprintf(reply, sizeof reply, "<updatetracker %s fail>\n", n > 1 ? tok[1] : "?"); sendall(fd, reply, strlen(reply)); return; }
    trackpath(path, sizeof path, tok[1]);
    pthread_mutex_lock(&g_lock);
    c = slurp(path, NULL);
    if (!c) {
        pthread_mutex_unlock(&g_lock);
        snprintf(reply, sizeof reply, "<updatetracker %s ferr>\n", tok[1]);
        sendall(fd, reply, strlen(reply));
        printf("[tracker] updatetracker %s: no such tracker\n", tok[1]);
        return;
    }
    {
        FILE *f = fopen(path, "w"); long now = time(NULL); int found = 0;
        char key[128]; snprintf(key, sizeof key, "%s:%s:", tok[4], tok[5]);
        if (!f) { pthread_mutex_unlock(&g_lock); free(c); snprintf(reply, sizeof reply, "<updatetracker %s fail>\n", tok[1]); sendall(fd, reply, strlen(reply)); return; }
        for (line = strtok_r(c, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (line[0] == '#' || !isdigit((unsigned char)line[0])) { fprintf(f, "%s\n", line); continue; }
            if (!strncmp(line, key, strlen(key))) {       /* same peer: refresh range+timestamp */
                fprintf(f, "%s:%s:%s:%s:%ld\n", tok[4], tok[5], tok[2], tok[3], now); found = 1; continue;
            }
            { /* drop dead peers: timestamp is last field */
                char *ts = strrchr(line, ':');
                if (ts && now - atol(ts + 1) > g_dead_after) { printf("[tracker] removed dead peer entry %s\n", line); continue; }
            }
            fprintf(f, "%s\n", line);
        }
        if (!found) fprintf(f, "%s:%s:%s:%s:%ld\n", tok[4], tok[5], tok[2], tok[3], now);
        fclose(f);
    }
    pthread_mutex_unlock(&g_lock);
    free(c);
    snprintf(reply, sizeof reply, "<updatetracker %s succ>\n", tok[1]);
    sendall(fd, reply, strlen(reply));
    printf("[tracker] updatetracker %s from %s:%s [%s-%s] -> ok\n", tok[1], tok[4], tok[5], tok[2], tok[3]);
}

/* ---------------- worker thread ---------------- */
static void *worker(void *arg) {
    conn_t *cn = arg; char msg[MAXLINE];
    set_sock_timeout(cn->fd, 15);
    printf("[tracker] connection from %s:%d (thread %lu)\n", inet_ntoa(cn->addr.sin_addr),
           ntohs(cn->addr.sin_port), (unsigned long)pthread_self() % 100000);
    if (recvline(cn->fd, msg, sizeof msg) > 0) {
        strip_msg(msg);
        if (!strcasecmp(msg, "REQ LIST")) handle_list(cn->fd);
        else if (!strncasecmp(msg, "GET ", 4)) handle_get(cn->fd, msg + 4);
        else if (!strncasecmp(msg, "createtracker ", 14)) handle_create(cn->fd, msg);
        else if (!strncasecmp(msg, "updatetracker ", 14)) handle_update(cn->fd, msg);
        else { sendall(cn->fd, "<error unknown command>\n", 24); printf("[tracker] bad command: %s\n", msg); }
    }
    close(cn->fd);              /* tracker closes as soon as the reply has been sent */
    free(cn);
    return NULL;
}

int main(void) {
    int sockid, yes = 1; struct sockaddr_in me; char v[256];
    signal(SIGPIPE, SIG_IGN);
    if (cfg_line("sconfig", 0, v, sizeof v) == 0) g_port = atoi(v);
    if (cfg_line("sconfig", 1, v, sizeof v) == 0) snprintf(g_dir, sizeof g_dir, "%s", v);
    if (cfg_line("sconfig", 2, v, sizeof v) == 0) g_dead_after = atol(v);
    mkdir(g_dir, 0755);
    setvbuf(stdout, NULL, _IOLBF, 0);               /* line-buffer so events show up immediately */

    if ((sockid = socket(AF_INET, SOCK_STREAM, 0)) < 0) { perror("socket"); exit(1); }
    setsockopt(sockid, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_port = htons(g_port);
    me.sin_addr.s_addr = htonl(INADDR_ANY);          /* note: htonl, not htons as in the skeleton */
    if (bind(sockid, (struct sockaddr *)&me, sizeof me) == -1) { perror("bind"); exit(1); }
    if (listen(sockid, 20) < 0) { perror("listen"); exit(1); }  /* skeleton omitted backlog arg */
    printf("[tracker] listening on port %d, tracker dir '%s'\n", g_port, g_dir);

    for (;;) {
        conn_t *cn = malloc(sizeof *cn); socklen_t l = sizeof cn->addr; pthread_t t;
        if ((cn->fd = accept(sockid, (struct sockaddr *)&cn->addr, &l)) == -1) { perror("accept"); free(cn); continue; }
        if (pthread_create(&t, NULL, worker, cn) != 0) { perror("pthread_create"); close(cn->fd); free(cn); continue; }
        pthread_detach(t);
    }
}
