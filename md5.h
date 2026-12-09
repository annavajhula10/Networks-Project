/* md5.h - small self-contained MD5 (RFC 1321), written for this project so no external library is needed */
#ifndef MD5_H
#define MD5_H
#include <stddef.h>
#include <stdint.h>
typedef struct { uint32_t a, b, c, d; uint64_t len; unsigned char buf[64]; size_t n; } md5_ctx;
void md5_init(md5_ctx *c);
void md5_update(md5_ctx *c, const void *data, size_t len);
void md5_hex(md5_ctx *c, char out[33]);           /* finalises and writes 32 hex chars */
void md5_buf(const void *data, size_t len, char out[33]);
int  md5_file(const char *path, char out[33]);    /* 0 on success, -1 on error */
#endif
