// dm_modload.c — 用户 mod 覆盖层：启动时把 Documents/Mods 的散文件现算成 CASC 覆盖层。
// 转换核心与构建管线 dm/tools/casc_overlay.py 的 rewrite_tvfs（--thin 形态）等价，已在 Linux 上
// 与 Python 版逐字节对验；路径→CFT 只走 TVFS 路径树（设备上没有.psv 清单）。
//
// Mods 布局：Mods/data/** 是直接层（优先级最低）；Mods/<名>/data/** 各算一个 mod，
// 子 mod 按名字字典序排列、后者优先（同一逻辑路径以最后一个为准）。不在 data/ 下的文件忽略并记日志。
// 替换已有路径之外也支持新增文件（v3 起）：新路径插进 TVFS 路径树（父目录须已存在），
// 插完自检不过 → 本次转换失败、不用用户层（绝不挡启动）。
//
// 与 casc_overlay.py 的一处语义分歧（有意为之）：CFT 条目 +20 的字节是规格串在规格表里的
// （本游戏数据里取 0/2/4，恰是 "z"/"n"/"b:64K*=n" 在 13 字节规格表中的偏移），
// Python 版把它当索引：'z' 时偏移 0 = 序号 0 碰巧一致（管线只改过这类文件，输出与本版逐字节相同）；
// 'n' 时 Python 会静默误编成 BLTE、'b' 时直接越界崩溃。本版输出是给游戏读的，故按偏移取串：
// 'z' 裸 zlib、'n' 原样、'b…' BLTE —— 与游戏自身的读法一致。
//
// User mod overlay: at boot, loose files in Documents/Mods are converted on device into a CASC overlay layer.
// The conversion core matches rewrite_tvfs (thin form) of the build pipeline's dm/tools/casc_overlay.py and was
// verified byte-for-byte against it on Linux; path -> CFT resolution walks the TVFS path tree (no.psv on device).
// Layout: Mods/data/** is the direct layer (lowest priority); each Mods/<name>/data/** is one mod, sub-mods in
// lexicographic name order, later ones win per logical path. Files outside a data/ root are ignored (and logged).
// Since v3, files at new paths are also supported: the path is inserted into the TVFS path tree (its parent
// directory must already exist) and the result is self-checked; a failed check fails this build and the user
// layer is skipped (boot is never blocked).
// One deliberate divergence from casc_overlay.py: the byte at CFT entry +20 is the spec string's BYTE OFFSET
// within the spec table (values 0/2/4 in this game's data, the offsets of "z"/"n"/"b:64K*=n"), which the Python
// version treats as an INDEX: identical for 'z' (offset 0 == index 0; the only kind the pipeline ever shipped,
// so outputs agree byte for byte), but 'n' would be silently mis-encoded as BLTE and 'b' crashes it outright.
// This version's output is read by the game, so it takes the string by offset: 'z' raw zlib, 'n' as-is, 'b...' BLTE.

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "dm_modload.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

/* ------------------------------------------------------------------ */
/* 日志与失败出口：构建期任何错误都记日志并跳回 dm_mod_overlay_build， */
/* 绝不 exit/abort（启动不能被 mod 挡住）。fail 只在 armed 区间内调用。 */
/* Logging and the failure exit: any build-time error is logged and */
/* jumps back into dm_mod_overlay_build; never exit/abort (a mod must */
/* not block boot). fail is only called while the jump buffer is armed. */
/* ------------------------------------------------------------------ */

static void (*g_logfn)(const char *msg);
static jmp_buf g_fail_jb;
static int g_fail_armed;

static void logmsg(const char *fmt,...) {
if (!g_logfn) return;
char buf[1200];
va_list ap;
va_start(ap, fmt);
vsnprintf(buf, sizeof buf, fmt, ap);
va_end(ap);
g_logfn(buf);
}

#if defined(__GNUC__)
#define DM_NORETURN __attribute__((noreturn))
#else
#define DM_NORETURN
#endif

static void fail(const char *fmt,...) DM_NORETURN;
static void fail(const char *fmt,...) {
char buf[1200];
va_list ap;
va_start(ap, fmt);
vsnprintf(buf, sizeof buf, fmt, ap);
va_end(ap);
if (g_logfn) g_logfn(buf);
if (g_fail_armed) longjmp(g_fail_jb, 1);
abort(); /* 未 armed 时被调用 = 编程错误，宁可响亮失败也不静默继续 | Called while unarmed = programming error; fail loudly rather than stumble on */
}

static void *xmalloc(size_t n) {
void *p = malloc(n? n: 1);
if (!p) fail("modload: out of memory");
return p;
}

static void *xrealloc(void *p, size_t n) {
void *q = realloc(p, n? n: 1);
if (!q) fail("modload: out of memory");
return q;
}

static char *xstrdup(const char *s) {
size_t n = strlen(s) + 1;
char *p = xmalloc(n);
memcpy(p, s, n);
return p;
}

/* ------------------------------------------------------------------ */
/* Growable byte buffer */
/* ------------------------------------------------------------------ */

typedef struct {
uint8_t *data;
size_t len;
size_t cap;
} Buffer;

static void buf_init(Buffer *b) { b->data = NULL; b->len = 0; b->cap = 0;}

static void buf_reserve(Buffer *b, size_t extra) {
if (b->len + extra > b->cap) {
size_t cap = b->cap? b->cap: 256;
while (cap < b->len + extra) cap *= 2;
b->data = xrealloc(b->data, cap);
b->cap = cap;
}
}

static void buf_append(Buffer *b, const void *src, size_t n) {
if (!n) return;
buf_reserve(b, n);
memcpy(b->data + b->len, src, n);
b->len += n;
}

static void buf_putc(Buffer *b, uint8_t c) { buf_append(b, &c, 1);}

static void buf_free(Buffer *b) { free(b->data); buf_init(b);}

/* ------------------------------------------------------------------ */
/* MD5 (RFC 1321)，与 dm_casc.c 同一份实现（K 表按定义在启动时算， */
/* 不依赖 libm）。指纹与 EKey 都用它。 */
/* MD5 (RFC 1321), the same implementation as in dm_casc.c (the K table */
/* is computed from its definition at startup, no libm needed). Used */
/* for both the fingerprint and EKeys. */
/* ------------------------------------------------------------------ */

static double dm_sin(double x) {
const double PI = 3.14159265358979323846;
const double TWO_PI = 6.283185307179586476925286766559;
long long turns = (long long)(x / TWO_PI); /* x in [1,64]: 0..10 */
x -= (double)turns * TWO_PI;
if (x > PI) x -= TWO_PI; /* fold into [-pi, pi] */
double term = x, sum = x;
for (int n = 1; n < 40; n++) {
term *= -x * x / ((2.0 * n) * (2.0 * n + 1.0));
sum += term;
if (term < 1e-18 && term > -1e-18) break;
}
return sum;
}

static uint32_t md5_k[64];
static int md5_k_ready = 0;

static void md5_k_init(void) {
if (md5_k_ready) return;
for (int i = 0; i < 64; i++) {
double s = dm_sin((double)(i + 1));
if (s < 0) s = -s;
md5_k[i] = (uint32_t)(uint64_t)(s * 4294967296.0);
}
md5_k_ready = 1;
}

static const int md5_s[64] = {
7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
};

typedef struct {
uint32_t h[4];
uint64_t total;
uint8_t block[64];
size_t block_len;
} Md5;

static uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n));}

static void md5_block(Md5 *m, const uint8_t *p) {
uint32_t w[16];
for (int i = 0; i < 16; i++)
w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) |
((uint32_t)p[i * 4 + 2] << 16) | ((uint32_t)p[i * 4 + 3] << 24);
uint32_t a = m->h[0], b = m->h[1], c = m->h[2], d = m->h[3];
for (int i = 0; i < 64; i++) {
uint32_t f;
int g;
if (i < 16) { f = (b & c) | (~b & d); g = i;}
else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15;}
else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15;}
else { f = c ^ (b | ~d); g = (7 * i) & 15;}
uint32_t tmp = d;
d = c;
c = b;
b = b + rol32(a + f + md5_k[i] + w[g], md5_s[i]);
a = tmp;
}
m->h[0] += a; m->h[1] += b; m->h[2] += c; m->h[3] += d;
}

static void md5_init(Md5 *m) {
md5_k_init();
m->h[0] = 0x67452301u; m->h[1] = 0xefcdab89u;
m->h[2] = 0x98badcfeu; m->h[3] = 0x10325476u;
m->total = 0; m->block_len = 0;
}

static void md5_update(Md5 *m, const uint8_t *p, size_t n) {
m->total += n;
while (n) {
size_t take = 64 - m->block_len;
if (take > n) take = n;
memcpy(m->block + m->block_len, p, take);
m->block_len += take;
p += take;
n -= take;
if (m->block_len == 64) { md5_block(m, m->block); m->block_len = 0;}
}
}

static void md5_final(Md5 *m, uint8_t out[16]) {
uint64_t bits = m->total * 8;
uint8_t pad = 0x80;
md5_update(m, &pad, 1);
uint8_t zero = 0;
while (m->block_len!= 56) md5_update(m, &zero, 1);
uint8_t lenbuf[8];
for (int i = 0; i < 8; i++) lenbuf[i] = (uint8_t)(bits >> (8 * i));
/* feed the length through the block machinery without counting it */
memcpy(m->block + m->block_len, lenbuf, 8);
md5_block(m, m->block);
for (int i = 0; i < 4; i++) {
out[i * 4] = (uint8_t)(m->h[i]);
out[i * 4 + 1] = (uint8_t)(m->h[i] >> 8);
out[i * 4 + 2] = (uint8_t)(m->h[i] >> 16);
out[i * 4 + 3] = (uint8_t)(m->h[i] >> 24);
}
}

static void md5(const uint8_t *p, size_t n, uint8_t out[16]) {
Md5 m;
md5_init(&m);
md5_update(&m, p, n);
md5_final(&m, out);
}

static void hex_encode(const uint8_t *p, size_t n, char *out) {
static const char hexd[] = "0123456789abcdef";
for (size_t i = 0; i < n; i++) {
out[i * 2] = hexd[p[i] >> 4];
out[i * 2 + 1] = hexd[p[i] & 15];
}
out[n * 2] = 0;
}

static int hex_val(int c) {
if (c >= '0' && c <= '9') return c - '0';
if (c >= 'a' && c <= 'f') return c - 'a' + 10;
if (c >= 'A' && c <= 'F') return c - 'A' + 10;
return -1;
}

/* Decode exactly n bytes from a 2n-char hex string; fail on bad input. */
static void hex_decode(const char *s, uint8_t *out, size_t n, const char *what) {
if (strlen(s)!= 2 * n) fail("modload: bad hex length: %s", what);
for (size_t i = 0; i < n; i++) {
int hi = hex_val((uint8_t)s[i * 2]), lo = hex_val((uint8_t)s[i * 2 + 1]);
if (hi < 0 || lo < 0) fail("modload: bad hex: %s", what);
out[i] = (uint8_t)((hi << 4) | lo);
}
}

/* ------------------------------------------------------------------ */
/* File helpers                                                        */
/* ------------------------------------------------------------------ */

static Buffer read_entire_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) fail("modload: cannot open %s: %s", path, strerror(errno));
    Buffer b;
    buf_init(&b);
    uint8_t chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0) buf_append(&b, chunk, n);
    if (ferror(f)) {
        fclose(f);
        fail("modload: cannot read %s", path);
    }
    fclose(f);
    return b;
}

static void write_entire_file(const char *path, const uint8_t *data, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) fail("modload: cannot write %s: %s", path, strerror(errno));
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        fail("modload: cannot write %s", path);
    }
    if (fclose(f) != 0) fail("modload: cannot write %s", path);
}

static int is_file(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static char *path_join(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b);
    int slash = na > 0 && a[na - 1] != '/';
    char *out = xmalloc(na + slash + nb + 1);
    memcpy(out, a, na);
    if (slash) out[na++] = '/';
    memcpy(out + na, b, nb + 1);
    return out;
}

static void mkdir_p(const char *path) {
    char *tmp = xstrdup(path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
                free(tmp);
                fail("modload: cannot mkdir %s: %s", path, strerror(errno));
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST) {
        free(tmp);
        fail("modload: cannot mkdir %s: %s", path, strerror(errno));
    }
    free(tmp);
}

/* 递归删（尽力而为）：不存在不算错。返回值 0 = 删干净。
   Recursive remove (best effort): a missing path is not an error. Returns 0 when fully removed. */
static int rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) return -1;
        int rc = 0;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            char *child = path_join(path, ent->d_name);
            if (rm_rf(child) != 0) rc = -1;
            free(child);
        }
        closedir(d);
        if (rmdir(path) != 0) rc = -1;
        return rc;
    }
    return unlink(path);
}

/* ------------------------------------------------------------------ */
/* Big-endian helpers                                                  */
/* ------------------------------------------------------------------ */

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t be24(const uint8_t *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

static int offset_field_size(uint32_t size) {
    return size <= 0xFF ? 1 : size <= 0xFFFF ? 2 : size <= 0xFFFFFF ? 3 : 4;
}

/* ------------------------------------------------------------------ */
/* zlib wrappers (level 9, zlib format — same parameters as Python's   */
/* zlib.compress(data, 9) / zlib.decompress)                           */
/* ------------------------------------------------------------------ */

static Buffer zlib_compress9(const uint8_t *src, size_t len) {
    Buffer out;
    buf_init(&out);
    uLongf bound = compressBound((uLong)len);
    buf_reserve(&out, bound);
    out.len = bound;
    int rc = compress2(out.data, &out.len, src, (uLong)len, 9);
    if (rc != Z_OK) fail("modload: zlib compress failed");
    return out;
}

/* Inflate a complete zlib stream into dst (exactly dstlen bytes). */
static void zlib_inflate_exact(const uint8_t *src, size_t len, uint8_t *dst, size_t dstlen) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    zs.next_in = (Bytef *)(uintptr_t)src;
    zs.avail_in = (uInt)len;
    zs.next_out = dst;
    zs.avail_out = (uInt)dstlen;
    if (inflateInit(&zs) != Z_OK) fail("modload: zlib inflateInit failed");
    int rc = inflate(&zs, Z_FINISH);
    if (rc != Z_STREAM_END || zs.total_out != dstlen) {
        inflateEnd(&zs);
        fail("modload: BLTE decoded length mismatch");
    }
    inflateEnd(&zs);
}

/* ------------------------------------------------------------------ */
/* BLTE                                                                */
/* ------------------------------------------------------------------ */

static Buffer blte_encode(const uint8_t *content, size_t len) {
    const size_t block_size = 256 * 1024;
    size_t nblocks = len ? (len + block_size - 1) / block_size : 1;
    Buffer *encs = xmalloc(nblocks * sizeof(Buffer));
    size_t header_size = 12 + 24 * nblocks;
    Buffer out;
    buf_init(&out);
    buf_append(&out, "BLTE", 4);
    uint8_t tmp[4];
    put_be32(tmp, (uint32_t)header_size);
    buf_append(&out, tmp, 4);
    buf_putc(&out, 0x0f);
    uint8_t cnt[3] = { (uint8_t)(nblocks >> 16), (uint8_t)(nblocks >> 8), (uint8_t)nblocks };
    buf_append(&out, cnt, 3);
    for (size_t i = 0; i < nblocks; i++) {
        size_t start = i * block_size;
        size_t blen = 0;
        Buffer enc;
        buf_init(&enc);
        if (len == 0) {
            buf_putc(&enc, 'N'); /* empty content: single 'N' block */
        } else {
            blen = len - start;
            if (blen > block_size) blen = block_size;
            Buffer z = zlib_compress9(content + start, blen);
            buf_putc(&enc, 'Z');
            buf_append(&enc, z.data, z.len);
            buf_free(&z);
        }
        encs[i] = enc;
        uint8_t hdr[8];
        put_be32(hdr, (uint32_t)enc.len);
        put_be32(hdr + 4, (uint32_t)blen);
        buf_append(&out, hdr, 8);
        uint8_t digest[16];
        md5(enc.data, enc.len, digest);
        buf_append(&out, digest, 16);
    }
    for (size_t i = 0; i < nblocks; i++) {
        buf_append(&out, encs[i].data, encs[i].len);
        buf_free(&encs[i]);
    }
    free(encs);
    return out;
}

/* Read and BLTE-decode the object stored at ekey in <data_dir>. */
static Buffer read_data_file(const char *data_dir, const uint8_t ekey[16], uint32_t encoded_size) {
    char name[64];
    snprintf(name, sizeof name, "%02d-%08d.data", ekey[9], ekey[10]);
    char *path = path_join(data_dir, name);
    Buffer raw_file = read_entire_file(path);
    uint64_t offset = 0;
    for (int i = 11; i < 16; i++) offset = (offset << 8) | ekey[i];
    if (offset + encoded_size > raw_file.len)
        fail("modload: expected BLTE at %s:0x%llx", path, (unsigned long long)offset);
    const uint8_t *raw = raw_file.data + offset;
    if (encoded_size < 4 || memcmp(raw, "BLTE", 4) != 0)
        fail("modload: expected BLTE at %s:0x%llx", path, (unsigned long long)offset);
    if (encoded_size < 12) fail("modload: BLTE header truncated");
    uint32_t header_size = be32(raw + 4);
    uint32_t block_count = be24(raw + 9);
    if (12 + (size_t)block_count * 24 > encoded_size) fail("modload: BLTE block table truncated");
    Buffer out;
    buf_init(&out);
    size_t position = header_size;
    for (uint32_t i = 0; i < block_count; i++) {
        uint32_t enc = be32(raw + 12 + (size_t)i * 24);
        uint32_t dec = be32(raw + 16 + (size_t)i * 24);
        if (position + enc > encoded_size) fail("modload: BLTE block out of bounds");
        const uint8_t *block = raw + position;
        if (enc < 1) fail("modload: BLTE block too small");
        if (block[0] == 'N') {
            if (enc - 1 != dec) fail("modload: BLTE decoded length mismatch");
            buf_append(&out, block + 1, enc - 1);
        } else if (block[0] == 'Z') {
            buf_reserve(&out, dec);
            zlib_inflate_exact(block + 1, enc - 1, out.data + out.len, dec);
            out.len += dec;
        } else {
            fail("modload: unsupported BLTE block mode");
        }
        position += enc;
    }
    buf_free(&raw_file);
    free(path);
    return out;
}

/* ------------------------------------------------------------------ */
/* Encoding by entry spec + EKey                                       */
/* ------------------------------------------------------------------ */

/* 按串首字母分发：'z' 裸 zlib、'n' 原样、其余（'b:…'）BLTE 容器。
   与 casc_overlay.py 的分歧见文件头：那边把 +20 字节当序号，本版按偏移取到串后同样分发；
   对 'z' 条目（管线唯一出过货的种类）两边编码逐字节相同。
   Dispatch on the first character: 'z' raw zlib, 'n' as-is, anything else ('b:...') a BLTE container.
   See the file header for the divergence from casc_overlay.py (index vs offset); for 'z' entries —
   the only kind the pipeline ever shipped — the encodings are byte-identical. */
static Buffer encode_by_espec(const uint8_t *content, size_t len, const char *espec) {
    if (espec[0] == 'z') return zlib_compress9(content, len);
    if (espec[0] == 'n') {
        Buffer b;
        buf_init(&b);
        buf_append(&b, content, len);
        return b;
    }
    return blte_encode(content, len);
}

static void ekey_for(const uint8_t *encoded, size_t len, unsigned chunk, unsigned archive,
                     uint64_t offset, uint8_t out[16]) {
    size_t header = len;
    if (len >= 4 && memcmp(encoded, "BLTE", 4) == 0) {
        if (len < 8) fail("modload: encoded BLTE too short for header size");
        header = be32(encoded + 4);
        if (header > len) header = len; /* Python slice semantics */
    }
    uint8_t digest[16];
    md5(encoded, header, digest);
    memcpy(out, digest, 9);
    out[9] = (uint8_t)chunk;
    out[10] = (uint8_t)archive;
    for (int i = 0; i < 5; i++) out[11 + i] = (uint8_t)(offset >> (8 * (4 - i)));
}

/* ------------------------------------------------------------------ */
/* norm_path（与 Python / dm_casc 同语义）：逻辑路径规范化              */
/* norm_path (same semantics as Python / dm_casc): logical-path        */
/* normalization                                                       */
/* ------------------------------------------------------------------ */

static int py_space(int c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

static char *norm_path(const char *value) {
    const char *start = value;
    while (*start && py_space((uint8_t)*start)) start++;
    const char *end = start + strlen(start);
    while (end > start && py_space((uint8_t)end[-1])) end--;
    size_t n = (size_t)(end - start);
    char *s = xmalloc(n + 1);
    memcpy(s, start, n);
    s[n] = 0;
    for (size_t i = 0; i < n; i++) if (s[i] == '\\') s[i] = '/';
    for (;;) {
        if (strlen(s) >= 5) {
            char head[6];
            for (int i = 0; i < 5; i++) head[i] = (char)tolower((uint8_t)s[i]);
            head[5] = 0;
            if (strcmp(head, "data:") == 0) {
                memmove(s, s + 5, strlen(s + 5) + 1);
                continue;
            }
        }
        break;
    }
    while (s[0] == '/') memmove(s, s + 1, strlen(s + 1) + 1);
    for (size_t i = 0; s[i]; i++) s[i] = (char)tolower((uint8_t)s[i]);
    return s;
}

/* ------------------------------------------------------------------ */
/*.build.config parsing */
/* ------------------------------------------------------------------ */

typedef struct {
Buffer raw; /* whole file */
size_t *line_off; /* per line: offset into raw */
size_t *line_len; /* per line: length including terminator */
size_t nlines;
/* key/value pairs, later lines overwrite earlier ones */
char **keys;
char **values;
size_t npairs;
size_t capairs;
} Config;

/* Split keeping line ends, mirroring Python str.splitlines(keepends=True)
* for the byte boundaries that can occur in this file. */
static void config_split_lines(Config *c) {
size_t cap = 16;
c->line_off = xmalloc(cap * sizeof(size_t));
c->line_len = xmalloc(cap * sizeof(size_t));
c->nlines = 0;
size_t i = 0, len = c->raw.len;
const uint8_t *d = c->raw.data;
while (i < len) {
size_t start = i;
while (i < len) {
uint8_t ch = d[i];
if (ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f' ||
ch == 0x1c || ch == 0x1d || ch == 0x1e) {
i++;
if (ch == '\r' && i < len && d[i] == '\n') i++;
break;
}
i++;
}
if (c->nlines == cap) {
cap *= 2;
c->line_off = xrealloc(c->line_off, cap * sizeof(size_t));
c->line_len = xrealloc(c->line_len, cap * sizeof(size_t));
}
c->line_off[c->nlines] = start;
c->line_len[c->nlines] = i - start;
c->nlines++;
}
}

static void config_set(Config *c, const char *key, const char *value) {
for (size_t i = 0; i < c->npairs; i++) {
if (strcmp(c->keys[i], key) == 0) {
free(c->values[i]);
c->values[i] = xstrdup(value);
return;
}
}
if (c->npairs == c->capairs) {
c->capairs = c->capairs? c->capairs * 2: 16;
c->keys = xrealloc(c->keys, c->capairs * sizeof(char *));
c->values = xrealloc(c->values, c->capairs * sizeof(char *));
}
c->keys[c->npairs] = xstrdup(key);
c->values[c->npairs] = xstrdup(value);
c->npairs++;
}

static const char *config_get(const Config *c, const char *key) {
for (size_t i = 0; i < c->npairs; i++)
if (strcmp(c->keys[i], key) == 0) return c->values[i];
return NULL;
}

static void config_parse_values(Config *c) {
for (size_t li = 0; li < c->nlines; li++) {
const char *line = (const char *)c->raw.data + c->line_off[li];
size_t llen = c->line_len[li];
if (llen == 0 || line[0] == '#') continue;
/* work on the line with trailing '\n's stripped (Python rstrip("\n")) */
size_t wlen = llen;
while (wlen > 0 && line[wlen - 1] == '\n') wlen--;
/* find first " = " */
size_t at = SIZE_MAX;
for (size_t i = 0; i + 3 <= wlen; i++) {
if (line[i] == ' ' && line[i + 1] == '=' && line[i + 2] == ' ') { at = i; break;}
}
if (at == SIZE_MAX) continue;
char *key = xmalloc(at + 1);
memcpy(key, line, at);
key[at] = 0;
size_t vlen = wlen - (at + 3);
char *value = xmalloc(vlen + 1);
memcpy(value, line + at + 3, vlen);
value[vlen] = 0;
config_set(c, key, value);
free(key);
free(value);
}
}

static void config_load(const char *path, Config *c) {
memset(c, 0, sizeof *c);
c->raw = read_entire_file(path);
config_split_lines(c);
config_parse_values(c);
}

static void config_free(Config *c) {
buf_free(&c->raw);
free(c->line_off);
free(c->line_len);
for (size_t i = 0; i < c->npairs; i++) {
free(c->keys[i]);
free(c->values[i]);
}
free(c->keys);
free(c->values);
memset(c, 0, sizeof *c);
}

/* Split a config value into whitespace-separated tokens (Python str.split()). */
static int split_tokens(const char *value, char ***out_tokens) {
int cap = 4, count = 0;
char **tokens = xmalloc(cap * sizeof(char *));
const char *p = value;
while (*p) {
while (*p && (py_space((uint8_t)*p) || *p == 0x1c || *p == 0x1d || *p == 0x1e || *p == 0x1f)) p++;
if (!*p) break;
const char *start = p;
while (*p &&!(py_space((uint8_t)*p) || *p == 0x1c || *p == 0x1d || *p == 0x1e || *p == 0x1f)) p++;
size_t n = (size_t)(p - start);
char *tok = xmalloc(n + 1);
memcpy(tok, start, n);
tok[n] = 0;
if (count == cap) { cap *= 2; tokens = xrealloc(tokens, cap * sizeof(char *));}
tokens[count++] = tok;
}
*out_tokens = tokens;
return count;
}

static void free_tokens(char **tokens, int count) {
for (int i = 0; i < count; i++) free(tokens[i]);
free(tokens);
}

/* "ckey ekey" value -> 16-byte ekey; sizes value -> two uint32. */
static void parse_key_value(const char *value, uint8_t ekey[16], const char *what) {
char **tokens = NULL;
int n = split_tokens(value, &tokens);
if (n!= 2) fail("modload: expected two tokens in config value: %s", what);
hex_decode(tokens[1], ekey, 16, what);
free_tokens(tokens, n);
}

static void parse_size_value(const char *value, uint32_t *decoded, uint32_t *encoded, const char *what) {
char **tokens = NULL;
int n = split_tokens(value, &tokens);
if (n!= 2) fail("modload: expected two tokens in config value: %s", what);
for (int i = 0; i < 2; i++) {
char *endp = NULL;
long v = strtol(tokens[i], &endp, 10);
if (!endp || *endp!= 0 || v < 0) fail("modload: bad size in config value: %s", what);
if (i == 0) *decoded = (uint32_t)v; else *encoded = (uint32_t)v;
}
free_tokens(tokens, n);
}

typedef struct {
char **lines; /* each line with its terminator, NUL-terminated copy */
size_t *lens;
size_t count;
} LineList;

static LineList config_to_lines(const Config *c) {
LineList ll;
ll.count = c->nlines;
ll.lines = xmalloc((ll.count? ll.count: 1) * sizeof(char *));
ll.lens = xmalloc((ll.count? ll.count: 1) * sizeof(size_t));
for (size_t i = 0; i < ll.count; i++) {
size_t n = c->line_len[i];
ll.lines[i] = xmalloc(n + 1);
memcpy(ll.lines[i], c->raw.data + c->line_off[i], n);
ll.lines[i][n] = 0;
ll.lens[i] = n;
}
return ll;
}

static void line_list_free(LineList *ll) {
for (size_t i = 0; i < ll->count; i++) free(ll->lines[i]);
free(ll->lines);
free(ll->lens);
ll->lines = NULL;
ll->lens = NULL;
ll->count = 0;
}

static void line_list_replace(LineList *ll, const char *key, const char *value) {
size_t klen = strlen(key);
size_t vlen = strlen(value);
for (size_t i = 0; i < ll->count; i++) {
if (ll->lens[i] >= klen + 3 && memcmp(ll->lines[i], key, klen) == 0 &&
ll->lines[i][klen] == ' ' && ll->lines[i][klen + 1] == '=' && ll->lines[i][klen + 2] == ' ') {
size_t n = klen + 3 + vlen + 1;
char *nl = xmalloc(n + 1);
memcpy(nl, key, klen);
memcpy(nl + klen, " = ", 3);
memcpy(nl + klen + 3, value, vlen);
nl[n - 1] = '\n';
nl[n] = 0;
free(ll->lines[i]);
ll->lines[i] = nl;
ll->lens[i] = n;
}
}
}

/* ------------------------------------------------------------------ */
/* TVFS path tree walk */
/* ------------------------------------------------------------------ */

typedef struct {
char *path; /* yielded path bytes (tree-native spelling) */
uint32_t leaf; /* file-table offset */
uint32_t seq; /* walk order (for keep-last dedupe) */
} TreeFile;

typedef struct {
TreeFile *items;
size_t count;
size_t cap;
} TreeFiles;

typedef struct {
const uint8_t *tvfs;
Buffer prefix;
TreeFiles *out;
uint32_t seq;
} WalkCtx;

static void walk_record(WalkCtx *ctx) {
TreeFiles *out = ctx->out;
if (out->count == out->cap) {
out->cap = out->cap? out->cap * 2: 1024;
out->items = xrealloc(out->items, out->cap * sizeof(TreeFile));
}
TreeFile *f = &out->items[out->count++];
f->path = xmalloc(ctx->prefix.len + 1);
memcpy(f->path, ctx->prefix.data, ctx->prefix.len);
f->path[ctx->prefix.len] = 0;
f->leaf = 0; /* set by caller */
f->seq = ctx->seq++;
}

/* Faithful port of Python path_entry + walk_paths. */
static void walk_paths(WalkCtx *ctx, uint32_t start, uint32_t end, uint32_t tvfs_len) {
uint32_t pos = start;
size_t base = ctx->prefix.len;
const uint8_t *tvfs = ctx->tvfs;
while (pos < end) {
uint32_t p = pos;
int pre = 0, post = 0, has_value = 0;
const uint8_t *name = NULL;
uint32_t name_len = 0, value = 0;
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0) { pre = 1; p++;}
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p]!= 0xFF) {
name_len = tvfs[p];
name = tvfs + p + 1;
if (p + 1 + name_len > tvfs_len) fail("modload: TVFS path tree out of bounds");
p += 1 + name_len;
}
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0) { post = 1; p++;}
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0xFF) {
if (p + 5 > tvfs_len) fail("modload: TVFS path tree out of bounds");
value = be32(tvfs + p + 1);
p += 5;
has_value = 1;
} else {
post = 2;
}
if (pre) buf_putc(&ctx->prefix, '/');
if (name_len) buf_append(&ctx->prefix, name, name_len);
if (post) buf_putc(&ctx->prefix, '/');
if (!has_value) { pos = p; continue;} /* prefix keeps accumulating */
if (value & 0x80000000u) {
uint32_t folder_end = p + (value & 0x7FFFFFFFu) - 4;
if (folder_end > end && folder_end > tvfs_len) fail("modload: TVFS folder out of bounds");
walk_paths(ctx, p, folder_end, tvfs_len);
pos = folder_end;
} else {
walk_record(ctx);
ctx->out->items[ctx->out->count - 1].leaf = value;
pos = p;
}
ctx->prefix.len = base;
}
}

static int tree_file_cmp(const void *a, const void *b) {
const TreeFile *fa = a, *fb = b;
int c = strcmp(fa->path, fb->path);
if (c) return c;
return fa->seq < fb->seq? -1: fa->seq > fb->seq? 1: 0;
}

/* Sort by path and dedupe keeping the last walk occurrence (Python dict
* assignment semantics), so binary search can be used for lookups. */
static void tree_index_build(TreeFiles *files) {
if (files->count == 0) return;
qsort(files->items, files->count, sizeof(TreeFile), tree_file_cmp);
size_t w = 0;
for (size_t r = 0; r < files->count; r++) {
if (w > 0 && strcmp(files->items[w - 1].path, files->items[r].path) == 0) {
free(files->items[w - 1].path);
files->items[w - 1] = files->items[r];
} else {
files->items[w++] = files->items[r];
}
}
files->count = w;
}

static const TreeFile *tree_lookup(const TreeFiles *files, const char *path) {
size_t lo = 0, hi = files->count;
while (lo < hi) {
size_t mid = lo + (hi - lo) / 2;
int c = strcmp(path, files->items[mid].path);
if (c == 0) return &files->items[mid];
if (c < 0) hi = mid; else lo = mid + 1;
}
return NULL;
}

static void tree_free(TreeFiles *files) {
for (size_t i = 0; i < files->count; i++) free(files->items[i].path);
free(files->items);
files->items = NULL;
files->count = files->cap = 0;
}

/* ------------------------------------------------------------------ */
/* TVFS container file table */
/* ------------------------------------------------------------------ */

typedef struct {
Buffer vfs; /* mutable copy of the TVFS (vfs-1 or vfs-root) */
uint32_t path_off, path_size;
uint32_t vfs_off, vfs_size; /* file table */
uint32_t cft_off, cft_size; /* container file table */
uint32_t est_off, est_size; /* encoding spec table */
} Tvfs;

static void tvfs_parse(Tvfs *t) {
if (t->vfs.len < 46 || memcmp(t->vfs.data, "TVFS", 4)!= 0)
fail("modload: not a valid TVFS manifest");
t->path_off = be32(t->vfs.data + 12);
t->path_size = be32(t->vfs.data + 16);
t->vfs_off = be32(t->vfs.data + 20);
t->vfs_size = be32(t->vfs.data + 24);
t->cft_off = be32(t->vfs.data + 28);
t->cft_size = be32(t->vfs.data + 32);
t->est_off = be32(t->vfs.data + 38);
t->est_size = be32(t->vfs.data + 42);
if ((uint64_t)t->cft_off + t->cft_size > t->vfs.len)
fail("modload: unsupported TVFS CFT bounds");
if ((uint64_t)t->est_off + t->est_size > t->vfs.len)
fail("modload: unsupported TVFS encoding-spec bounds");
if ((uint64_t)t->path_off + t->path_size > t->vfs.len)
fail("modload: unsupported TVFS path-tree bounds");
if ((uint64_t)t->vfs_off + t->vfs_size > t->vfs.len)
fail("modload: unsupported TVFS file-table bounds");
}

/* CFT 条目 +20 的字节 = 规格串在规格表里的；规格串从该偏移起到下一个 NUL。
（与 casc_overlay.py 的序号语义分歧见文件头：那边 especs[序号]，本版按偏移取串，
对 'z' 条目两边取到的都是 "z"，编码逐字节相同。）
The byte at CFT entry +20 is the spec string's BYTE OFFSET within the spec table; the
string runs from that offset to the next NUL. (Divergence from casc_overlay.py's index
semantics — see the file header; for 'z' entries both yield "z" and identical encodings.)
Returns the string in buf (also NUL-terminated in place inside the table). */
static const char *tvfs_espec_at(const Tvfs *t, uint32_t cft_pos, char *buf, size_t bufsz) {
if (cft_pos + 21 > t->vfs.len) fail("modload: CFT entry out of bounds");
uint32_t off = t->vfs.data[cft_pos + 20];
if (off >= t->est_size) fail("modload: encoding spec offset out of range");
const uint8_t *est = t->vfs.data + t->est_off;
size_t n = 0;
while (off + n < t->est_size && est[off + n]!= 0) {
if (n + 1 >= bufsz) fail("modload: encoding spec string too long");
buf[n] = (char)est[off + n];
n++;
}
buf[n] = 0;
return buf;
}

/* Port of Python set_cft_sizes: the spec-field width comes from this
* TVFS's own spec-table size; the spec byte itself is left untouched. */
static void set_cft_sizes(Tvfs *t, uint32_t pos, uint32_t encoded_size, uint32_t content_size) {
int idx = offset_field_size(t->est_size);
if ((uint64_t)pos + 24 + idx > t->vfs.len) fail("modload: CFT entry out of bounds");
put_be32(t->vfs.data + pos + 16, encoded_size);
put_be32(t->vfs.data + pos + 20 + idx, content_size);
}

/* leaf (file-table offset) -> absolute CFT entry position. */
static uint32_t tvfs_cft_position(const Tvfs *t, uint32_t leaf) {
int field = offset_field_size(t->cft_size);
uint64_t epos = (uint64_t)t->vfs_off + leaf;
if (epos + 9 + field > t->vfs.len) fail("modload: file-table entry out of bounds");
uint32_t rel = 0;
for (int i = 0; i < field; i++) rel = (rel << 8) | t->vfs.data[epos + 9 + i];
uint64_t pos = (uint64_t)t->cft_off + rel;
if (pos + 25 > t->vfs.len) fail("modload: CFT entry out of bounds");
return (uint32_t)pos;
}

/* ------------------------------------------------------------------ */
/* available_location */
/* ------------------------------------------------------------------ */

typedef struct { unsigned chunk; unsigned long archive;} LocPair;

static int loc_pair_cmp(const void *a, const void *b) {
const LocPair *pa = a, *pb = b;
if (pa->chunk!= pb->chunk) return pa->chunk < pb->chunk? -1: 1;
return pa->archive < pb->archive? -1: pa->archive > pb->archive? 1: 0;
}

/* Parse one glob field the way Python int() would on a filename slice:
* optional surrounding whitespace/sign, digits, whole field consumed. */
static int parse_loc_field(const char *s, size_t n, long *out) {
char tmp[32];
if (n == 0 || n >= sizeof tmp) return 0;
memcpy(tmp, s, n);
tmp[n] = 0;
char *endp = NULL;
long v = strtol(tmp, &endp, 10);
if (endp == tmp ||!endp || *endp!= 0) return 0;
*out = v;
return 1;
}

/* 挑一个没人用的 (chunk, archive)：两个目录都要避——基底覆盖层的 data/ 和玩家资源夹的 data/。
   新档名若与资源夹里某个原版档重名，游戏按 (chunk, archive, offset) 取内容时会先撞上用户层这份，
   原版住在那个档里的文件全读成乱码（5.11 真机实测：tact zlib 解码失败连发、启动崩）。
   Pick an unused (chunk, archive) avoiding BOTH data dirs — the base overlay's and the player's
   RomFS folder's. If the new archive's name collides with a stock archive in the RomFS folder, the
   guest resolves (chunk, archive, offset) against the user layer first and every stock file living
   in that archive decodes as garbage (seen on device with 5.11: repeated tact zlib failures, crash). */
static void scan_used_locations(const char *data_dir, int hard, LocPair **used_io, size_t *n_io, size_t *cap_io) {
DIR *dir = opendir(data_dir);
if (!dir) {
if (hard) fail("modload: cannot list %s: %s", data_dir, strerror(errno));
return;
}
struct dirent *ent;
while ((ent = readdir(dir))!= NULL) {
const char *name = ent->d_name;
size_t n = strlen(name);
if (n!= 16 || name[2]!= '-' || strcmp(name + 11, ".data")!= 0) continue;
long chunk, archive;
if (!parse_loc_field(name, 2, &chunk)) continue;
if (!parse_loc_field(name + 3, 8, &archive)) continue;
if (*n_io == *cap_io) {
*cap_io = *cap_io? *cap_io * 2: 32;
*used_io = xrealloc(*used_io, *cap_io * sizeof(LocPair));
}
(*used_io)[*n_io].chunk = (unsigned)chunk;
(*used_io)[*n_io].archive = (unsigned long)archive;
(*n_io)++;
}
closedir(dir);
}

static void available_location(const char *data_dir, const char *avoid_data_dir, unsigned *out_chunk, unsigned *out_archive) {
LocPair *used = NULL;
size_t nused = 0, cap = 0;
scan_used_locations(data_dir, 1, &used, &nused, &cap);
if (avoid_data_dir) scan_used_locations(avoid_data_dir, 0, &used, &nused, &cap);
if (nused) qsort(used, nused, sizeof(LocPair), loc_pair_cmp);
for (unsigned chunk = 0; chunk < 256; chunk++) {
unsigned long expect = 1;
for (;;) {
int taken = 0;
for (size_t i = 0; i < nused; i++)
if (used[i].chunk == chunk && used[i].archive == expect) { taken = 1; break; }
if (!taken) {
*out_chunk = chunk;
*out_archive = (unsigned)expect;
free(used);
return;
}
expect++;
/* 档号是文件名里的 8 位十六进制，越界就停，绝不回绕撞回已用档号。
   Archive numbers live in the file name as 8 hex digits; stop at the limit
   instead of ever wrapping back into a used number. */
if (expect > 0xFFFFFFFFUL) break;
}
}
free(used);
fail("modload: no unused data-file location");
}

/* ------------------------------------------------------------------ */
/* Mod 文件清单（扫描 Mods 的产物）                                     */
/* Mod file list (product of scanning Mods)                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *logical;      /* normalized logical path (e.g. data/hd/...) */
    char *full;         /* filesystem path to read the content from */
    uint64_t size;
    int64_t mt_sec, mt_nsec;
    uint32_t seq;       /* collection order (layer order, then walk order) */
} ModFile;

typedef struct {
    ModFile *items;
    size_t count;
    size_t cap;
} ModList;

static void modlist_add(ModList *l, char *logical, char *full, const struct stat *st) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->items = xrealloc(l->items, l->cap * sizeof(ModFile));
    }
    ModFile *f = &l->items[l->count];
    f->logical = logical;
    f->full = full;
    f->size = (uint64_t)st->st_size;
#if defined(__APPLE__)
    f->mt_sec = (int64_t)st->st_mtimespec.tv_sec;
    f->mt_nsec = (int64_t)st->st_mtimespec.tv_nsec;
#else
    f->mt_sec = (int64_t)st->st_mtim.tv_sec;
    f->mt_nsec = (int64_t)st->st_mtim.tv_nsec;
#endif
    f->seq = (uint32_t)l->count;
    l->count++;
}

static void modlist_free(ModList *l) {
    for (size_t i = 0; i < l->count; i++) {
        free(l->items[i].logical);
        free(l->items[i].full);
    }
    free(l->items);
    l->items = NULL;
    l->count = l->cap = 0;
}

static int mod_file_cmp(const void *a, const void *b) {
    const ModFile *fa = a, *fb = b;
    int c = strcmp(fa->logical, fb->logical);
    if (c) return c;
    return fa->seq < fb->seq ? -1 : fa->seq > fb->seq ? 1 : 0;
}

/* 按逻辑路径排序、同路径保留最后一个（层优先级 = 收集顺序，后者赢）。
   Sort by logical path, keeping the last occurrence per path (layer priority
   is collection order; later wins). */
static void modlist_finalize(ModList *l) {
    if (l->count == 0) return;
    qsort(l->items, l->count, sizeof(ModFile), mod_file_cmp);
    size_t w = 0;
    for (size_t r = 0; r < l->count; r++) {
        if (w > 0 && strcmp(l->items[w - 1].logical, l->items[r].logical) == 0) {
            free(l->items[w - 1].logical);
            free(l->items[w - 1].full);
            l->items[w - 1] = l->items[r];
        } else {
            l->items[w++] = l->items[r];
        }
    }
    l->count = w;
}

static int strp_cmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* 目录项名字（不含 . 与 ..），按字节序排好；打不开返回 NULL。调用方 free 每个名字与数组。
   Directory entry names (without . and ..), sorted bytewise; NULL when the directory
   cannot be opened. The caller frees each name and the array. */
static char **list_names(const char *dir, size_t *out_count) {
    DIR *d = opendir(dir);
    if (!d) return NULL;
    char **names = NULL;
    size_t count = 0, cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 32;
            names = xrealloc(names, cap * sizeof(char *));
        }
        names[count++] = xstrdup(ent->d_name);
    }
    closedir(d);
    if (count) qsort(names, count, sizeof(char *), strp_cmp);
    *out_count = count;
    return names;
}

static void free_names(char **names, size_t count) {
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* 递归走一层 data/ 根：普通文件按「data/<相对路径>」记逻辑路径。
   Recursively walk one data/ root: regular files are recorded with logical
   path "data/<relative path>". */
static void scan_walk(ModList *l, const char *fs_dir, const char *rel, int depth) {
    if (depth > 32) {
        logmsg("modload: 目录太深，跳过 %s", fs_dir);
        return;
    }
    size_t nnames = 0;
    char **names = list_names(fs_dir, &nnames);
    if (!names) return;
    for (size_t i = 0; i < nnames; i++) {
        char *fs_child = path_join(fs_dir, names[i]);
        char *child_rel = rel[0] ? path_join(rel, names[i]) : xstrdup(names[i]);
        struct stat st;
        if (stat(fs_child, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                scan_walk(l, fs_child, child_rel, depth + 1);
            } else if (S_ISREG(st.st_mode)) {
                char *raw = path_join("data", child_rel);
                char *logical = norm_path(raw);
                free(raw);
                modlist_add(l, logical, xstrdup(fs_child), &st);
            }
        }
        free(fs_child);
        free(child_rel);
    }
    free_names(names, nnames);
}

/* 扫 mods_dir：直接层（mods_dir/data）最低，其后是含 data/ 的子目录（名字字典序、后者优先）。
   返回 0 = 扫完（清单可能为空），-1 = mods_dir 不存在/不是目录。
   Scan mods_dir: the direct layer (mods_dir/data) first (lowest priority), then each
   subdirectory that contains a data/ (name order, later wins).
   Returns 0 when scanned (the list may be empty), -1 when mods_dir is missing. */
static int scan_mods(const char *mods_dir, ModList *out) {
    if (!is_dir(mods_dir)) return -1;
    char *direct = path_join(mods_dir, "data");
    if (is_dir(direct)) scan_walk(out, direct, "", 0);
    free(direct);
    size_t nnames = 0;
    char **names = list_names(mods_dir, &nnames);
    if (!names) return 0;
    for (size_t i = 0; i < nnames; i++) {
        char *full = path_join(mods_dir, names[i]);
        if (strcmp(names[i], "data") == 0 && is_dir(full)) {
            free(full);
            continue; /* 直接层，已扫 | direct layer, already scanned */
        }
        if (is_file(full)) {
            logmsg("modload: 忽略不在 data/ 下的文件 %s", full);
        } else if (is_dir(full)) {
            char *sub_data = path_join(full, "data");
            if (is_dir(sub_data)) {
                /* 子 mod 根目录里 data/ 之外的散文件同样忽略（记日志） | stray files next to a sub-mod's data/ are ignored too (logged) */
                size_t nsub = 0;
                char **subnames = list_names(full, &nsub);
                if (subnames) {
                    for (size_t j = 0; j < nsub; j++) {
                        if (strcmp(subnames[j], "data") == 0) continue;
                        char *sp = path_join(full, subnames[j]);
                        if (is_file(sp)) logmsg("modload: 忽略不在 data/ 下的文件 %s", sp);
                        else if (is_dir(sp)) logmsg("modload: 忽略目录 %s（mod 内容要放在 data/ 下）", sp);
                        free(sp);
                    }
                    free_names(subnames, nsub);
                }
                scan_walk(out, sub_data, "", 0);
            } else {
                logmsg("modload: 忽略 %s（里面没有 data/ 目录）", full);
            }
            free(sub_data);
        }
        free(full);
    }
    free_names(names, nnames);
    modlist_finalize(out);
    return 0;
}

/* 指纹 = 最终有序清单（逻辑路径 \t 大小 \t mtime 秒.纳秒 \n 逐行）的 MD5。
   Fingerprint = MD5 of the final ordered list, one line per file:
   logical path, TAB, size, TAB, mtime seconds '.' nanoseconds, LF. */
#define DM_MODLOAD_FP_VERSION "dm_modload-v3\n"

static void mods_fingerprint(const ModList *l, char hex[33]) {
    Buffer b;
    buf_init(&b);
    /* 版本行：转换规则变了（如 5.12 的档名避让）必须让旧缓存失效，不能只看 mod 文件本身。
       改转换规则时必须同步递增 DM_MODLOAD_FP_VERSION，否则旧坏层会被当成缓存命中。
       Version line: when the conversion rules change (e.g. 5.12's archive-name avoidance), layers
       cached by older builds must miss even though the mod files themselves are unchanged.
       Bump DM_MODLOAD_FP_VERSION whenever the conversion rules change, or a stale bad layer
       will be served from cache. */
    buf_append(&b, DM_MODLOAD_FP_VERSION, strlen(DM_MODLOAD_FP_VERSION));
    for (size_t i = 0; i < l->count; i++) {
        char num[128];
        buf_append(&b, l->items[i].logical, strlen(l->items[i].logical));
        snprintf(num, sizeof num, "\t%llu\t%lld.%09lld\n",
                 (unsigned long long)l->items[i].size,
                 (long long)l->items[i].mt_sec, (long long)l->items[i].mt_nsec);
        buf_append(&b, num, strlen(num));
    }
    uint8_t digest[16];
    md5(b.data, b.len, digest);
    hex_encode(digest, 16, hex);
    buf_free(&b);
}

/* ------------------------------------------------------------------ */
/* TVFS 路径树插入（新增文件）：通用版 add_paths —— 可往已有目录里加文件，  */
/* 不限「已有目录/新子目录/文件」。算法先在 Python 原型上对真实 TVFS 验证   */
/* （旧路径集合与叶子逐一不变、新路径叶子正确），此处为其 C 移植。           */
/* TVFS path-tree insertion (added files): a generalized add_paths that  */
/* can add files into existing directories, not only into a new          */
/* subdirectory of an existing one. The algorithm was validated in a     */
/* Python prototype against the real TVFS (every old path and leaf       */
/* unchanged, added leaves exact); this is its C port.                   */
/* ------------------------------------------------------------------ */

typedef struct {
uint32_t start, end; /* item span; end includes folder content */
Buffer name;         /* assembled branch name */
uint32_t value;
int is_folder;
uint32_t inner_start, inner_end;
} Branch;

static void branches_free(Branch *arr, size_t n) {
for (size_t i = 0; i < n; i++) buf_free(&arr[i].name);
free(arr);
}

/* 把一个目录内容区间解析成分支（分支 = 若干续片段 + 第一个带值项），     */
/* 名字拼装规则与 walk_paths 逐字一致。                                  */
/* Parse one directory content range into branches (a branch is a run of */
/* continuation fragments plus the first valued item); name assembly     */
/* matches walk_paths exactly.                                           */
static void parse_branches(const uint8_t *tvfs, uint32_t start, uint32_t end, uint32_t tvfs_len,
                           Branch **out, size_t *outn) {
Branch *arr = NULL;
size_t n = 0, cap = 0;
uint32_t pos = start;
int in_branch = 0;
uint32_t bstart = 0;
Buffer name;
buf_init(&name);
while (pos < end) {
uint32_t p = pos;
int pre = 0, post = 0, has_value = 0;
const uint8_t *seg = NULL;
uint32_t seg_len = 0, value = 0;
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0) { pre = 1; p++; }
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] != 0xFF) {
seg_len = tvfs[p];
seg = tvfs + p + 1;
if (p + 1 + seg_len > tvfs_len) fail("modload: TVFS path tree out of bounds");
p += 1 + seg_len;
}
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0) { post = 1; p++; }
if (p >= tvfs_len) fail("modload: TVFS path tree out of bounds");
if (tvfs[p] == 0xFF) {
if (p + 5 > tvfs_len) fail("modload: TVFS path tree out of bounds");
value = be32(tvfs + p + 1);
p += 5;
has_value = 1;
} else {
post = 2;
}
if (!in_branch) { in_branch = 1; bstart = pos; name.len = 0; }
if (pre) buf_putc(&name, '/');
if (seg_len) buf_append(&name, seg, seg_len);
if (post) buf_putc(&name, '/');
if (!has_value) { pos = p; continue; }
if (n == cap) {
cap = cap ? cap * 2 : 16;
arr = xrealloc(arr, cap * sizeof(Branch));
}
Branch *b = &arr[n++];
memset(b, 0, sizeof *b);
b->start = bstart;
b->name = name;
buf_init(&name);
b->value = value;
if (value & 0x80000000u) {
uint32_t folder_end = p + (value & 0x7FFFFFFFu) - 4;
if (folder_end > tvfs_len) fail("modload: TVFS folder out of bounds");
b->is_folder = 1;
b->inner_start = p;
b->inner_end = folder_end;
b->end = folder_end;
pos = folder_end;
} else {
b->end = p;
pos = p;
}
in_branch = 0;
}
if (in_branch) fail("modload: TVFS path tree dangling fragment");
buf_free(&name);
*out = arr;
*outn = n;
}

/* 把分支头（名字 + 值）按 '/' 分段编码：段间用显式分隔字节，值挂在最后一段。 */
/* Encode a branch head (name + value), fragmenting at '/' boundaries   */
/* with explicit separator bytes; the value rides on the last fragment.  */
static void encode_branch_head(Buffer *out, const uint8_t *name, size_t nlen, uint32_t value) {
int pre = nlen > 0 && name[0] == '/';
if (pre) { name++; nlen--; }
int trailing = nlen > 0 && name[nlen - 1] == '/';
if (trailing) nlen--;
size_t i = 0;
for (;;) {
size_t j = i;
while (j < nlen && name[j] != '/') j++;
if (j - i > 0xFE) fail("modload: 新增路径的名字片段过长");
if (pre) { buf_putc(out, 0); pre = 0; }
buf_putc(out, (uint8_t)(j - i));
buf_append(out, name + i, j - i);
int last = j >= nlen;
if (!last || trailing) buf_putc(out, 0);
if (last) {
uint8_t vb[5];
vb[0] = 0xFF;
put_be32(vb + 1, value);
buf_append(out, vb, 5);
return;
}
i = j + 1;
}
}

typedef struct { const uint8_t *name; size_t len; uint32_t off; } NameOff;

static int nameoff_cmp(const void *a, const void *b) {
const NameOff *pa = a, *pb = b;
size_t n = pa->len < pb->len ? pa->len : pb->len;
int c = n ? memcmp(pa->name, pb->name, n) : 0;
if (c) return c;
return pa->len < pb->len ? -1 : pa->len > pb->len ? 1 : 0;
}

/* casc_overlay.trie_bytes 的移植：{名字: 文件表偏移} → 压缩前缀树编码。  */
/* Port of casc_overlay.trie_bytes: {name: file-table offset} ->         */
/* compressed prefix-tree encoding. Items arrive sorted by name.         */
static void trie_encode(NameOff *items, size_t n, Buffer *out) {
size_t i = 0;
while (i < n) {
size_t j = i + 1;
while (j < n && items[j].name[0] == items[i].name[0]) j++;
if (j - i == 1) {
if (items[i].len > 0xFE) fail("modload: 新增路径的名字片段过长");
buf_putc(out, (uint8_t)items[i].len);
buf_append(out, items[i].name, items[i].len);
uint8_t vb[5];
vb[0] = 0xFF;
put_be32(vb + 1, items[i].off);
buf_append(out, vb, 5);
} else {
size_t common = items[i].len;
for (size_t k = i + 1; k < j; k++) {
size_t m = 0;
size_t lim = common < items[k].len ? common : items[k].len;
while (m < lim && items[i].name[m] == items[k].name[m]) m++;
common = m;
}
for (size_t k = i; k < j; k++)
if (items[k].len == common) fail("modload: 新增路径：一个文件名是另一个的前缀");
NameOff *sub = xmalloc((j - i) * sizeof(NameOff));
for (size_t k = i; k < j; k++) {
sub[k - i].name = items[k].name + common;
sub[k - i].len = items[k].len - common;
sub[k - i].off = items[k].off;
}
Buffer subbuf;
buf_init(&subbuf);
trie_encode(sub, j - i, &subbuf);
free(sub);
if (common > 0xFE) fail("modload: 新增路径的名字片段过长");
buf_putc(out, (uint8_t)common);
buf_append(out, items[i].name, common);
uint8_t vb[5];
vb[0] = 0xFF;
put_be32(vb + 1, 0x80000000u | (uint32_t)(subbuf.len + 4));
buf_append(out, vb, 5);
buf_append(out, subbuf.data, subbuf.len);
buf_free(&subbuf);
}
i = j;
}
}

/* 两名字的最长公共前缀，带回退：任一后缀以 '/' 开头时逐字回退，        */
/* 保证分组后的后缀不以分隔符打头。                                      */
/* Longest common prefix with back-off: while either suffix would start  */
/* with '/', step back one byte, so grouped suffixes never lead with a   */
/* separator.                                                            */
static size_t common_prefix(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
size_t n = alen < blen ? alen : blen;
size_t i = 0;
while (i < n && a[i] == b[i]) i++;
while (i > 0 && ((i < alen && a[i] == '/') || (i < blen && b[i] == '/'))) i--;
return i;
}

/* 把一个文件叶子（name → vfs_off）插入内容区间 [start, end)，返回新区间字节。 */
/* 区间内的目录尺寸字段（包括下钻到的目录）在此修正；区间之外的祖先由调用方  */
/* 的递归层逐层修正（下钻分支会把 delta 传播到自己的头）。                 */
/* Insert one file leaf (name -> vfs_off) into content range             */
/* [start, end) and return the new range bytes. Folder size fields       */
/* inside the range are fixed here; ancestors outside the range are      */
/* fixed by the recursion level that descended into them.                */
static void insert_leaf(const uint8_t *tvfs, uint32_t start, uint32_t end, uint32_t tvfs_len,
                        const uint8_t *name, size_t nlen, uint32_t vfs_off, Buffer *out, int depth) {
if (depth > 40) fail("modload: 新增路径嵌套过深");
Branch *branches = NULL;
size_t nb = 0;
parse_branches(tvfs, start, end, tvfs_len, &branches, &nb);
for (size_t bi = 0; bi < nb; bi++) {
Branch *b = &branches[bi];
if (b->name.len == 0 || b->name.data[0] != name[0]) continue;
if (!b->is_folder) {
size_t common = common_prefix(b->name.data, b->name.len, name, nlen);
if (common == 0 || common == b->name.len || common == nlen)
fail("modload: 新增路径与已有文件名互为前缀: %.*s", (int)nlen, name);
NameOff pair[2];
pair[0].name = b->name.data + common; pair[0].len = b->name.len - common; pair[0].off = b->value;
pair[1].name = name + common; pair[1].len = nlen - common; pair[1].off = vfs_off;
qsort(pair, 2, sizeof(NameOff), nameoff_cmp);
Buffer sub;
buf_init(&sub);
trie_encode(pair, 2, &sub);
buf_append(out, tvfs + start, b->start - start);
encode_branch_head(out, name, common, 0x80000000u | (uint32_t)(sub.len + 4));
buf_append(out, sub.data, sub.len);
buf_free(&sub);
buf_append(out, tvfs + b->end, end - b->end);
branches_free(branches, nb);
return;
}
if (nlen > b->name.len && memcmp(name, b->name.data, b->name.len) == 0) {
Buffer new_inner;
buf_init(&new_inner);
insert_leaf(tvfs, b->inner_start, b->inner_end, tvfs_len,
            name + b->name.len, nlen - b->name.len, vfs_off, &new_inner, depth + 1);
size_t delta = new_inner.len - (b->inner_end - b->inner_start);
Buffer head;
buf_init(&head);
buf_append(&head, tvfs + b->start, b->inner_start - b->start);
put_be32(head.data + head.len - 4, 0x80000000u | (uint32_t)((b->value & 0x7FFFFFFFu) + delta));
buf_append(out, tvfs + start, b->start - start);
buf_append(out, head.data, head.len);
buf_free(&head);
buf_append(out, new_inner.data, new_inner.len);
buf_free(&new_inner);
buf_append(out, tvfs + b->end, end - b->end);
branches_free(branches, nb);
return;
}
size_t common = common_prefix(b->name.data, b->name.len, name, nlen);
if (common == 0 || common == b->name.len || common == nlen)
fail("modload: 新增路径与已有目录名互为前缀: %.*s", (int)nlen, name);
Buffer old_block;
buf_init(&old_block);
encode_branch_head(&old_block, b->name.data + common, b->name.len - common, b->value);
buf_append(&old_block, tvfs + b->inner_start, b->inner_end - b->inner_start);
Buffer leaf_block;
buf_init(&leaf_block);
encode_branch_head(&leaf_block, name + common, nlen - common, vfs_off);
Buffer inner;
buf_init(&inner);
if (name[common] < b->name.data[common]) {
buf_append(&inner, leaf_block.data, leaf_block.len);
buf_append(&inner, old_block.data, old_block.len);
} else {
buf_append(&inner, old_block.data, old_block.len);
buf_append(&inner, leaf_block.data, leaf_block.len);
}
buf_free(&old_block);
buf_free(&leaf_block);
buf_append(out, tvfs + start, b->start - start);
encode_branch_head(out, name, common, 0x80000000u | (uint32_t)(inner.len + 4));
buf_append(out, inner.data, inner.len);
buf_free(&inner);
buf_append(out, tvfs + b->end, end - b->end);
branches_free(branches, nb);
return;
}
uint32_t at = end;
for (size_t bi = 0; bi < nb; bi++) {
if (branches[bi].name.len > 0 && branches[bi].name.data[0] > name[0]) { at = branches[bi].start; break; }
}
buf_append(out, tvfs + start, at - start);
encode_branch_head(out, name, nlen, vfs_off);
buf_append(out, tvfs + at, end - at);
branches_free(branches, nb);
}

typedef struct {
const char *logical; /* 逻辑路径（借用 mods 清单的字符串，不持有） */
uint8_t ekey[16];
uint32_t encoded, content;
uint32_t leaf; /* 由 tvfs_add_paths 按排序序分配 */
} AddFile;

static int addfile_cmp(const void *a, const void *b) {
return strcmp(((const AddFile *)a)->logical, ((const AddFile *)b)->logical);
}

/* 把 adds 里的新文件加进 TVFS：内容已追加到新数据档（EKey/长已定），这里补
   容器文件表/文件表条目并把路径插进路径树，最后整体重组 TVFS 并自检
   （旧路径叶子逐一不变、新路径叶子正确），任一不符即失败。
   Add the new files in `adds` to the TVFS: their content is already in
   the new data archive (EKey/sizes known); append their CFT/VFS entries,
   insert their paths into the path tree, reassemble the TVFS and
   self-check (every old leaf unchanged, every added leaf exact). */
static void tvfs_add_paths(Tvfs *t, const TreeFiles *old_tree, AddFile *adds, size_t nadds, uint8_t espec_byte) {
if (!(t->path_off + t->path_size == t->est_off && t->est_off + t->est_size == t->cft_off &&
      t->cft_off + t->cft_size == t->vfs_off && t->vfs_off + t->vfs_size == t->vfs.len))
fail("modload: TVFS 各表不是首尾相接，不认识这种布局");
int cft_field = offset_field_size(t->cft_size);
if (offset_field_size(t->cft_size + 25 * (uint32_t)nadds) != cft_field)
fail("modload: 新增文件过多，容器文件表偏移字段会变宽（未实现）");
uint32_t vfs_entry = 1 + 4 + 4 + (uint32_t)cft_field;
qsort(adds, nadds, sizeof(AddFile), addfile_cmp);
Buffer path;
buf_init(&path);
buf_append(&path, t->vfs.data + t->path_off, t->path_size);
Buffer new_cft, new_vfs;
buf_init(&new_cft);
buf_init(&new_vfs);
for (size_t k = 0; k < nadds; k++) {
AddFile *a = &adds[k];
a->leaf = t->vfs_size + (uint32_t)k * vfs_entry;
buf_append(&new_cft, a->ekey, 16);
uint8_t num[4];
put_be32(num, a->encoded);
buf_append(&new_cft, num, 4);
buf_putc(&new_cft, espec_byte);
put_be32(num, a->content);
buf_append(&new_cft, num, 4);
buf_putc(&new_vfs, 1);
put_be32(num, 0);
buf_append(&new_vfs, num, 4);
put_be32(num, a->content);
buf_append(&new_vfs, num, 4);
uint32_t rel = t->cft_size + (uint32_t)k * 25;
for (int i = cft_field - 1; i >= 0; i--) num[i] = (uint8_t)(rel >> (8 * (cft_field - 1 - i)));
buf_append(&new_vfs, num, cft_field);
Buffer grown;
buf_init(&grown);
insert_leaf(path.data, 0, (uint32_t)path.len, (uint32_t)path.len,
            (const uint8_t *)a->logical, strlen(a->logical), a->leaf, &grown, 0);
buf_free(&path);
path = grown;
}
Buffer out;
buf_init(&out);
buf_append(&out, t->vfs.data, t->path_off);
uint32_t n_path_off = t->path_off;
uint32_t n_est_off = n_path_off + (uint32_t)path.len;
uint32_t n_cft_off = n_est_off + t->est_size;
uint32_t n_vfs_off = n_cft_off + t->cft_size + (uint32_t)new_cft.len;
buf_append(&out, path.data, path.len);
buf_append(&out, t->vfs.data + t->est_off, t->est_size);
buf_append(&out, t->vfs.data + t->cft_off, t->cft_size);
buf_append(&out, new_cft.data, new_cft.len);
buf_append(&out, t->vfs.data + t->vfs_off, t->vfs_size);
buf_append(&out, new_vfs.data, new_vfs.len);
put_be32(out.data + 12, n_path_off);
put_be32(out.data + 16, (uint32_t)path.len);
put_be32(out.data + 20, n_vfs_off);
put_be32(out.data + 24, t->vfs_size + (uint32_t)new_vfs.len);
put_be32(out.data + 28, n_cft_off);
put_be32(out.data + 32, t->cft_size + (uint32_t)new_cft.len);
put_be32(out.data + 38, n_est_off);
buf_free(&path);
buf_free(&new_cft);
buf_free(&new_vfs);
buf_free(&t->vfs);
t->vfs = out;
tvfs_parse(t);
/* 自检：重走新树，旧路径叶子必须逐一不变、新路径叶子必须精确命中。 */
TreeFiles check;
memset(&check, 0, sizeof check);
{
WalkCtx ctx;
memset(&ctx, 0, sizeof ctx);
ctx.tvfs = t->vfs.data;
buf_init(&ctx.prefix);
ctx.out = &check;
walk_paths(&ctx, t->path_off, t->path_off + t->path_size, (uint32_t)t->vfs.len);
buf_free(&ctx.prefix);
}
tree_index_build(&check);
for (size_t i = 0; i < old_tree->count; i++) {
const TreeFile *f = tree_lookup(&check, old_tree->items[i].path);
if (!f || f->leaf != old_tree->items[i].leaf)
fail("modload: 新增路径自检：原有路径或其文件表位置变了: %s", old_tree->items[i].path);
}
for (size_t k = 0; k < nadds; k++) {
const TreeFile *f = tree_lookup(&check, adds[k].logical);
if (!f || f->leaf != adds[k].leaf)
fail("modload: 新增路径自检：新路径叶子不对: %s", adds[k].logical);
}
tree_free(&check);
}

/* 在规格表里找某个规格串（如 "z"）的字节偏移（CFT 条目里存的是偏移）。 */
/* Find a spec string's byte offset in the encoding spec table (CFT      */
/* entries store the offset, not an index).                              */
static uint32_t tvfs_espec_offset(const Tvfs *t, const char *want) {
uint32_t off = 0;
while (off < t->est_size) {
const char *s = (const char *)(t->vfs.data + t->est_off + off);
size_t room = t->est_size - off;
size_t len = 0;
while (len < room && s[len]) len++;
if (len == strlen(want) && memcmp(s, want, len) == 0) return off;
off += (uint32_t)len + 1;
}
fail("modload: 规格表里找不到规格串: %s", want);
return 0;
}

/* ------------------------------------------------------------------ */
/* 构建核心：rewrite_tvfs 的设备版（骨架同 dm_casc 的 run_overlay_impl） */
/* Build core: the device form of rewrite_tvfs (skeleton follows         */
/* dm_casc's run_overlay_impl)                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    Buffer *new_data;
    unsigned chunk;
    unsigned archive;
} Appender;

static void appender_append(Appender *a, const uint8_t *content, size_t len, const char *espec,
                            uint8_t ekey_out[16], uint32_t *decoded_out, uint32_t *encoded_out) {
    Buffer enc = encode_by_espec(content, len, espec);
    uint64_t offset = a->new_data->len;
    buf_append(a->new_data, enc.data, enc.len);
    ekey_for(enc.data, enc.len, a->chunk, a->archive, offset, ekey_out);
    *decoded_out = (uint32_t)len;
    *encoded_out = (uint32_t)enc.len;
    buf_free(&enc);
}

typedef struct {
    Config cfg;
    Tvfs tvfs;
    Tvfs root;
    TreeFiles tree;
    Buffer new_data;
    Buffer *contents;     /* per mod file */
    size_t ncontents;     /* == mods->count once allocated */
    uint32_t *positions;  /* per mod file (replacements only) */
    AddFile *adds;        /* mod files whose path is new to the game */
    size_t nadds;
    char *data_dir;
    char *saved_root;
    char *saved_vfs2;
    LineList ll;
} BuildCtx;

static void build_ctx_free(BuildCtx *c) {
    config_free(&c->cfg);
    buf_free(&c->tvfs.vfs);
    buf_free(&c->root.vfs);
    tree_free(&c->tree);
    buf_free(&c->new_data);
    if (c->contents) {
        for (size_t i = 0; i < c->ncontents; i++) buf_free(&c->contents[i]);
        free(c->contents);
    }
    free(c->positions);
free(c->adds);
    free(c->data_dir);
    free(c->saved_root);
    free(c->saved_vfs2);
    line_list_free(&c->ll);
    free(c);
}

/* 把 mods 清单写成 tmp_out 下的覆盖层（tmp_out/data/.build.config + 一个新数据档）。
   成功 0、失败 -1（原因已记日志）；RomFS 原文件只读，绝不改。
   Writes the mods list as an overlay layer under tmp_out. Returns 0 on success,
   -1 on failure (reason already logged); the RomFS is only read, never modified. */
static int build_layer(const char *base_dir, const char *romfs_dir, const ModList *mods, const char *tmp_out) {
    BuildCtx *c = calloc(1, sizeof(BuildCtx));
    if (!c) {
        logmsg("modload: out of memory");
        return -1;
    }
    if (setjmp(g_fail_jb) != 0) {
        g_fail_armed = 0;
        build_ctx_free(c);
        return -1;
    }
    g_fail_armed = 1;

    c->data_dir = path_join(base_dir, "data");
    char *config_path = path_join(c->data_dir, ".build.config");
    config_load(config_path, &c->cfg);
    const char *vfs1_value = config_get(&c->cfg, "vfs-1");
    const char *vfs1_size = config_get(&c->cfg, "vfs-1-size");
    if (!vfs1_value || !vfs1_size) fail("modload: missing vfs-1 in %s", config_path);
    free(config_path);
    const char *root_value0 = config_get(&c->cfg, "vfs-root");
    c->saved_root = root_value0 ? xstrdup(root_value0) : NULL;
    const char *vfs2_value0 = config_get(&c->cfg, "vfs-2");
    c->saved_vfs2 = vfs2_value0 ? xstrdup(vfs2_value0) : NULL;

    uint8_t vfs_ekey[16];
    uint32_t vfs_decoded_size, vfs_encoded_size;
    parse_key_value(vfs1_value, vfs_ekey, "vfs-1");
    parse_size_value(vfs1_size, &vfs_decoded_size, &vfs_encoded_size, "vfs-1-size");

    c->tvfs.vfs = read_data_file(c->data_dir, vfs_ekey, vfs_encoded_size);
    if (c->tvfs.vfs.len != vfs_decoded_size || c->tvfs.vfs.len < 4 ||
        memcmp(c->tvfs.vfs.data, "TVFS", 4) != 0)
        fail("modload: vfs-1 is not a valid TVFS manifest");
    tvfs_parse(&c->tvfs);

    {
        WalkCtx ctx;
        memset(&ctx, 0, sizeof ctx);
        ctx.tvfs = c->tvfs.vfs.data;
        buf_init(&ctx.prefix);
        ctx.out = &c->tree;
        walk_paths(&ctx, c->tvfs.path_off, c->tvfs.path_off + c->tvfs.path_size,
                   (uint32_t)c->tvfs.vfs.len);
        buf_free(&ctx.prefix);
    }
    tree_index_build(&c->tree);

    size_t nmods = mods->count;
    c->positions = xmalloc(nmods * sizeof(uint32_t));
    c->contents = calloc(nmods, sizeof(Buffer));
    if (!c->contents) fail("modload: out of memory");
    c->ncontents = nmods;
    c->adds = calloc(nmods, sizeof(AddFile));
    if (!c->adds) fail("modload: out of memory");
    for (size_t i = 0; i < nmods; i++) {
        const TreeFile *f = tree_lookup(&c->tree, mods->items[i].logical);
        if (f) {
            c->positions[i] = tvfs_cft_position(&c->tvfs, f->leaf);
        } else {
            /* 游戏里没有的路径 = 新增文件，走路径树插入（父目录须已存在）。 */
            /* A path the game does not have is an added file: it goes     */
            /* through path-tree insertion (its parent must exist).        */
            c->positions[i] = UINT32_MAX;
            c->adds[c->nadds].logical = mods->items[i].logical;
            c->adds[c->nadds].leaf = (uint32_t)i; /* 临时存 mods 下标，追加内容时用 */
            c->nadds++;
        }
        c->contents[i] = read_entire_file(mods->items[i].full);
    }

    unsigned new_chunk, new_archive;
    char *avoid_dir = romfs_dir? path_join(romfs_dir, "data"): NULL;
    available_location(c->data_dir, avoid_dir, &new_chunk, &new_archive);
    free(avoid_dir);

    buf_init(&c->new_data);
    Appender app = { &c->new_data, new_chunk, new_archive };

    for (size_t i = 0; i < nmods; i++) {
        uint32_t pos = c->positions[i];
        if (pos == UINT32_MAX) continue; /* 新增文件，下面单独处理 */
        char espec[64];
        tvfs_espec_at(&c->tvfs, pos, espec, sizeof espec);
        uint8_t ekey[16];
        uint32_t dec, enc;
        appender_append(&app, c->contents[i].data, c->contents[i].len, espec, ekey, &dec, &enc);
        memcpy(c->tvfs.vfs.data + pos, ekey, 16);
        set_cft_sizes(&c->tvfs, pos, enc, dec);
    }

    if (c->nadds) {
        /* 新增文件统一用 "z" 规格（裸 zlib，与原版小文件同），内容先追加到新
           数据档，再把路径插进路径树并整体重组 TVFS（含自检）。
           Added files all use the "z" spec (raw zlib, like the game's own
           small files): append their content to the new data archive first,
           then insert their paths and reassemble the TVFS (self-checked). */
        uint32_t zoff = tvfs_espec_offset(&c->tvfs, "z");
        const char *zespec = (const char *)(c->tvfs.vfs.data + c->tvfs.est_off + zoff);
        for (size_t k = 0; k < c->nadds; k++) {
            AddFile *a = &c->adds[k];
            size_t i = a->leaf; /* 分类时暂存的 mods 下标 */
            appender_append(&app, c->contents[i].data, c->contents[i].len, zespec,
                            a->ekey, &a->content, &a->encoded);
        }
        tvfs_add_paths(&c->tvfs, &c->tree, c->adds, c->nadds, (uint8_t)zoff);
    }

    uint8_t new_vfs_ekey[16];
    uint32_t new_vfs_decoded, new_vfs_encoded;
    appender_append(&app, c->tvfs.vfs.data, c->tvfs.vfs.len, "b:256K*=z",
                    new_vfs_ekey, &new_vfs_decoded, &new_vfs_encoded);

    const char *root_value = config_get(&c->cfg, "vfs-root");
    const char *root_size = config_get(&c->cfg, "vfs-root-size");
    if (!root_value || !root_size) fail("modload: missing vfs-root in .build.config");
    uint8_t root_ekey[16];
    uint32_t root_decoded_size, root_encoded_size;
    parse_key_value(root_value, root_ekey, "vfs-root");
    parse_size_value(root_size, &root_decoded_size, &root_encoded_size, "vfs-root-size");
    c->root.vfs = read_data_file(c->data_dir, root_ekey, root_encoded_size);
    if (c->root.vfs.len != root_decoded_size || c->root.vfs.len < 4 ||
        memcmp(c->root.vfs.data, "TVFS", 4) != 0)
        fail("modload: vfs-root is not a valid TVFS manifest");
    tvfs_parse(&c->root);
    long hit = -1;
    int hits = 0;
    if (c->root.vfs.len >= 16) {
        for (size_t i = 0; i + 16 <= c->root.vfs.len; i++) {
            if (memcmp(c->root.vfs.data + i, vfs_ekey, 16) == 0) { hits++; hit = (long)i; }
        }
    }
    if (hits != 1) fail("modload: vfs-root 里 vfs-1 键命中 %d 次（期望 1）", hits);
    memcpy(c->root.vfs.data + hit, new_vfs_ekey, 16);
    set_cft_sizes(&c->root, (uint32_t)hit, new_vfs_encoded, new_vfs_decoded);
    uint8_t new_root_ekey[16];
    uint32_t new_root_decoded, new_root_encoded;
    appender_append(&app, c->root.vfs.data, c->root.vfs.len, "b:256K*=z",
                    new_root_ekey, &new_root_decoded, &new_root_encoded);

    char *out_data_dir = path_join(tmp_out, "data");
    mkdir_p(out_data_dir);
    char data_name[64];
    snprintf(data_name, sizeof data_name, "%02u-%08u.data", new_chunk, new_archive);
    char *data_path = path_join(out_data_dir, data_name);
    write_entire_file(data_path, c->new_data.data, c->new_data.len);
    free(data_path);

    uint8_t digest[16];
    char vfs_hex[33], root_hex[33], vfs_ekey_hex[33], root_ekey_hex[33];
    md5(c->tvfs.vfs.data, c->tvfs.vfs.len, digest);
    hex_encode(digest, 16, vfs_hex);
    hex_encode(new_vfs_ekey, 16, vfs_ekey_hex);
    md5(c->root.vfs.data, c->root.vfs.len, digest);
    hex_encode(digest, 16, root_hex);
    hex_encode(new_root_ekey, 16, root_ekey_hex);

    c->ll = config_to_lines(&c->cfg);
    char value[128];
    snprintf(value, sizeof value, "%s %s", vfs_hex, vfs_ekey_hex);
    line_list_replace(&c->ll, "vfs-1", value);
    snprintf(value, sizeof value, "%u %u", new_vfs_decoded, new_vfs_encoded);
    line_list_replace(&c->ll, "vfs-1-size", value);
    char root_value_new[128];
    snprintf(root_value_new, sizeof root_value_new, "%s %s", root_hex, root_ekey_hex);
    char root_size_new[64];
    snprintf(root_size_new, sizeof root_size_new, "%u %u", new_root_decoded, new_root_encoded);
    /* Python: for key in ("vfs-root", "vfs-2"): if values.get(key) ==
     * values["vfs-root"] (the ORIGINAL value strings), replace that key
     * and its -size. vfs-root presence was already enforced above. */
    if (c->saved_root) {
        line_list_replace(&c->ll, "vfs-root", root_value_new);
        line_list_replace(&c->ll, "vfs-root-size", root_size_new);
        if (c->saved_vfs2 && strcmp(c->saved_vfs2, c->saved_root) == 0) {
            line_list_replace(&c->ll, "vfs-2", root_value_new);
            line_list_replace(&c->ll, "vfs-2-size", root_size_new);
        }
    }
    Buffer outcfg;
    buf_init(&outcfg);
    for (size_t i = 0; i < c->ll.count; i++) buf_append(&outcfg, c->ll.lines[i], c->ll.lens[i]);
    char *out_config_path = path_join(out_data_dir, ".build.config");
    write_entire_file(out_config_path, outcfg.data, outcfg.len);
    free(out_config_path);
    free(out_data_dir);
    buf_free(&outcfg);

    g_fail_armed = 0;
    logmsg("modload: 覆盖层已生成：%zu 个替换、%zu 个新增，新数据档 %s", nmods - c->nadds, c->nadds, data_name);
    build_ctx_free(c);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                            */
/* Public entry point                                                  */
/* ------------------------------------------------------------------ */

/* 不走 fail() 的小文件读写（指纹读写发生在 armed 区间之外）。
   Small file I/O that does not go through fail() (fingerprint I/O happens
   outside the armed region). */
static char *read_text_quiet(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 256, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n;
    while ((n = fread(buf + len, 1, cap - len - 1, f)) > 0) {
        len += n;
        if (cap - len - 1 == 0) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                fclose(f);
                return NULL;
            }
            buf = nb;
        }
    }
    fclose(f);
    buf[len] = 0;
    return buf;
}

static int write_text_quiet(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t len = strlen(text);
    int ok = fwrite(text, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

char *dm_mod_overlay_build(const char *base_dir, const char *romfs_dir, const char *mods_dir,
                           const char *out_dir, void (*logfn)(const char *msg)) {
    if (!base_dir || !mods_dir || !out_dir) return NULL;
    g_logfn = logfn;
    char *result = NULL;
    ModList mods;
    memset(&mods, 0, sizeof mods);

    if (scan_mods(mods_dir, &mods) != 0) {
        logmsg("modload: 没有 Mods 目录（%s），跳过用户 mod 层", mods_dir);
        goto done;
    }
    if (mods.count == 0) {
        logmsg("modload: Mods 里没有可用的 mod 文件，跳过用户 mod 层");
        goto done;
    }

    char fp[33];
    mods_fingerprint(&mods, fp);

    /* 缓存命中：指纹一致且层完整 → 不重算。
       Cache hit: fingerprint matches and the layer is complete -> no rebuild. */
    {
        char *out_data = path_join(out_dir, "data");
        char *cfg_path = path_join(out_data, ".build.config");
        char *fp_path = path_join(out_dir, "fingerprint.txt");
        char *old = is_file(cfg_path) ? read_text_quiet(fp_path) : NULL;
        if (old && strncmp(old, fp, 32) == 0 &&
            (old[32] == 0 || old[32] == '\n' || old[32] == '\r')) {
            logmsg("modload: mod 没变，用缓存覆盖层（%zu 个文件）", mods.count);
            result = xstrdup(out_dir);
        }
        free(old);
        free(out_data);
        free(cfg_path);
        free(fp_path);
        if (result) goto done;
    }

    /* 构建到临时目录，成功后换入 out_dir（中途失败不破坏旧层）。
       Build into a temporary directory and swap it into out_dir on success
       (a failed build never damages the previous layer). */
    {
        size_t tlen = strlen(out_dir) + 32;
        char *tmp_out = xmalloc(tlen);
        snprintf(tmp_out, tlen, "%s.tmp-%ld", out_dir, (long)getpid());
        rm_rf(tmp_out);
        if (build_layer(base_dir, romfs_dir, &mods, tmp_out) != 0) {
            rm_rf(tmp_out);
            logmsg("modload: mod 转换失败，这次不用用户层");
            free(tmp_out);
            goto done;
        }
        char *tfp = path_join(tmp_out, "fingerprint.txt");
        char fp_text[40];
        snprintf(fp_text, sizeof fp_text, "%s\n", fp);
        if (write_text_quiet(tfp, fp_text) != 0) {
            logmsg("modload: 写指纹失败，这次不用用户层");
            rm_rf(tmp_out);
            free(tfp);
            free(tmp_out);
            goto done;
        }
        free(tfp);
        rm_rf(out_dir);
        if (rename(tmp_out, out_dir) != 0) {
            logmsg("modload: 换入覆盖层目录失败：%s", strerror(errno));
            rm_rf(tmp_out);
            free(tmp_out);
            goto done;
        }
        free(tmp_out);
    }

    logmsg("modload: 用户 mod 层就绪：%s（%zu 个文件）", out_dir, mods.count);
    result = xstrdup(out_dir);

done:
    modlist_free(&mods);
    g_logfn = NULL;
    return result;
}
