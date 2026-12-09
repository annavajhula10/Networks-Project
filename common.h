/* common.h - helpers shared by tracker and peer: line I/O, config reading, string trimming */
#ifndef COMMON_H
#define COMMON_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <ctype.h>
#include <signal.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>

#define MAXLINE 4096
#define CHUNK_MAX 1024          /* strict upper limit on a peer-to-peer chunk */

/* send the whole buffer, handling partial send()s (Beej 6.3) */
static inline int sendall(int s, const void *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = send(s, (const char *)buf + total, len - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

/* read exactly len bytes */
static inline int recvall(int s, void *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = recv(s, (char *)buf + total, len - total, 0);
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

/* read one '\n'-terminated line (byte at a time; lines are short). Returns length or -1 */
static inline int recvline(int s, char *buf, int max) {
    int i = 0; char c;
    while (i < max - 1) {
        ssize_t n = recv(s, &c, 1, 0);
        if (n <= 0) return -1;
        buf[i++] = c;
        if (c == '\n') break;
    }
    buf[i] = '\0';
    return i;
}

/* set send/recv timeouts on a connected socket so dead peers cannot hang threads */
static inline void set_sock_timeout(int s, int secs) {
    struct timeval tv;
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

/* strip whitespace and one pair of <> around a protocol message (also trims inner spaces) */
static inline void strip_msg(char *s) {
    size_t n = strlen(s), lead = 0;
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
    while (s[lead] == ' ' || s[lead] == '\t') lead++;
    if (lead) { memmove(s, s + lead, n - lead + 1); n -= lead; }
    if (n >= 2 && s[0] == '<' && s[n-1] == '>') {
        s[--n] = '\0';
        memmove(s, s + 1, n);
        n--;
        while (n && (s[n-1] == ' ' || s[n-1] == '\t')) s[--n] = '\0';
        lead = 0;
        while (s[lead] == ' ' || s[lead] == '\t') lead++;
        if (lead) memmove(s, s + lead, n - lead + 1);
    }
}

/* read the Nth (0-based) line of a config file into out; returns 0 if present */
static inline int cfg_line(const char *path, int idx, char *out, size_t max) {
    FILE *f = fopen(path, "r"); char line[512]; int i = 0;
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (i++ == idx) { snprintf(out, max, "%.*s", (int)max - 1, line); fclose(f); return 0; }
    }
    fclose(f);
    return -1;
}
#endif
