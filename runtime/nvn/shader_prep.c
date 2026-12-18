// Shader variant records, the recorder and first-visit counts (see shader_prep.h).
#include "../game_addresses.h"
#include <ctype.h>
#include <dirent.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "nvn.h"
#include "shader_prep.h"

uint64_t shader_code_hash(const uint8_t *code, size_t n) {  // FNV-1a, 64-bit
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= code[i]; h *= 0x100000001B3ull; }
    return h;
}

uint64_t shader_stage_hash(const struct NvnShaderStage *s) {
    if (!s->code_addr || !s->const_offset) return 0;
    return shader_code_hash((const uint8_t *)(uintptr_t)s->code_addr, (size_t)s->const_offset + s->const_size);
}

// ------------------------------------------------------------------ stale-program detector (shader_prep.h)
static uint32_t fp_len(const struct NvnShaderStage *s) { return s->const_offset ? s->const_offset + s->const_size : 0; }

static void fp_sample(const struct NvnShaderStage *s, uint32_t len, uint32_t w[4]) {
    const uint32_t *code = (const uint32_t *)(uintptr_t)s->code_addr;
    uint32_t n = len / 4;  // (len >= 4: checked by the caller)
    w[0] = code[n > 0x20 ? 0x20 : 0];  // the first instruction word (after the NVN header and the program header)
    w[1] = code[n / 3];
    w[2] = code[2 * (n / 3)];
    w[3] = code[n - 1];                // the last word of the constants
}

void shader_fp_check(ShaderFp *fp, const struct NvnShaderStage *s, const char *stage) {
    if (fp->state == 2) return;
    uint32_t len = fp_len(s), w[4];
    if (fp->state == 0) {
        if (!s->code_addr || len < 4) { fp->state = 2; return; }
        fp->hash = shader_stage_hash(s);
        fp->len = len;
        fp_sample(s, len, fp->w);
        fp->state = 1;
        return;
    }
    if (len == fp->len && s->code_addr) {
        fp_sample(s, len, w);
        if (!memcmp(w, fp->w, sizeof w)) return;
    }
    fp->state = 2;  // (reported once per fingerprint: no per-draw rehash after this)
    static _Atomic int logged;
    if (atomic_fetch_add(&logged, 1) < 16)
        LOG("[shader] stale program: code %" PRIx64 " was %016" PRIx64 " now %016" PRIx64 " (stage %s, %#x -> %#x bytes)\n",
            s->code_addr, fp->hash, s->code_addr && len ? shader_stage_hash(s) : 0, stage, fp->len, len);
}

uint8_t shader_topo_class(uint32_t mode) { return mode == 0 ? 0 : mode == 1 || mode == 3 ? 1 : 2; }

// ------------------------------------------------------------------ text form
// G vs=<hash> fs=<hash> f=<flags> a=<attrib,...> s=<stride/divisor,...> c=<format[:view],...> d=<depth> n=<samples>
//   m=<channel mask> b=<blend enables> B=<blend state of each target, 16 hex digits,...> k=<a2c> t=<topology> p=<fill>
// C cs=<hash> l=<x,y,z>
void shader_rec_format(const ShaderRec *r, char *out, size_t n) {
    size_t o = 0;
#define PUT(...) do { if (o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } while (0)
    if (r->kind == 'C') {
        PUT("C cs=%016" PRIx64 " l=%u,%u,%u", r->vs, r->local[0], r->local[1], r->local[2]);
        return;
    }
    PUT("G vs=%016" PRIx64 " fs=%016" PRIx64 " f=%x a=", r->vs, r->fs, r->flags);
    for (int i = 0; i < r->nattrib; i++) PUT("%s%x", i ? "," : "", r->attrib[i]);
    PUT(" s=");
    for (int i = 0; i < r->nstream; i++) PUT("%s%x/%x", i ? "," : "", r->stream[i][0], r->stream[i][1]);
    PUT(" c=");
    for (int i = 0; i < r->ncolor; i++) {
        PUT("%s%x", i ? "," : "", r->color[i]);
        if (r->cview[i]) PUT(":%x", r->cview[i]);
    }
    PUT(" d=%x n=%u m=%x b=%x B=", r->depth, r->samples, r->channel_mask, r->blend_on);
    bool first = true;
    for (int i = 0; i < 8; i++) {
        if (!((r->blend_on >> i) & 1)) continue;
        PUT("%s", first ? "" : ",");
        first = false;
        for (int k = 0; k < 8; k++) PUT("%02x", r->blend[i][k]);
    }
    PUT(" k=%u t=%u p=%u", r->a2c, r->topo, r->poly_fill);
#undef PUT
}

static const char *field(const char *line, const char *name) {  // value after " name=" (or at the start)
    size_t l = strlen(name);
    for (const char *p = line; (p = strstr(p, name)); p++)
        if ((p == line || p[-1] == ' ') && p[l] == '=') return p + l + 1;
    return NULL;
}

static int hex_list(const char *p, uint32_t *out, int max) {  // "a,b,c" (hex) up to a space / the end
    int n = 0;
    while (p && *p && *p != ' ' && *p != '\n' && *p != '\r' && n < max) {
        char *e;
        out[n++] = (uint32_t)strtoul(p, &e, 16);
        if (e == p) return -1;
        p = *e == ',' ? e + 1 : e;
    }
    return n;
}

bool shader_rec_parse(const char *line, ShaderRec *r) {
    memset(r, 0, sizeof *r);
    while (*line == ' ' || *line == '\t') line++;
    if (line[0] != 'G' && line[0] != 'C') return false;
    r->kind = line[0];
    const char *v;
    if (r->kind == 'C') {
        if (!(v = field(line, "cs"))) return false;
        r->vs = strtoull(v, NULL, 16);
        if (!(v = field(line, "l"))) return false;
        for (int i = 0; i < 3; i++) {  // (decimal)
            char *e;
            r->local[i] = (uint32_t)strtoul(v, &e, 10);
            if (e == v) return false;
            v = *e == ',' ? e + 1 : e;
        }
        return r->vs != 0;
    }
    if (!(v = field(line, "vs"))) return false;
    r->vs = strtoull(v, NULL, 16);
    if (!(v = field(line, "fs"))) return false;
    r->fs = strtoull(v, NULL, 16);
    if ((v = field(line, "f"))) r->flags = (uint8_t)strtoul(v, NULL, 16);
    int n = (v = field(line, "a")) ? hex_list(v, r->attrib, 16) : 0;
    if (n < 0) return false;
    r->nattrib = (uint8_t)n;
    if ((v = field(line, "s"))) {
        while (*v && *v != ' ' && r->nstream < 16) {
            char *e;
            r->stream[r->nstream][0] = (uint32_t)strtoul(v, &e, 16);
            if (*e != '/') return false;
            r->stream[r->nstream][1] = (uint32_t)strtoul(e + 1, &e, 16);
            r->nstream++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "c"))) {
        while (*v && *v != ' ' && r->ncolor < 8) {
            char *e;
            r->color[r->ncolor] = (uint32_t)strtoul(v, &e, 16);
            if (*e == ':') r->cview[r->ncolor] = (uint32_t)strtoul(e + 1, &e, 16);
            r->ncolor++;
            v = *e == ',' ? e + 1 : e;
        }
    }
    if ((v = field(line, "d"))) r->depth = (uint32_t)strtoul(v, NULL, 16);
    r->samples = (v = field(line, "n")) ? (uint32_t)strtoul(v, NULL, 16) : 1;
    if (!r->samples) r->samples = 1;
    if ((v = field(line, "m"))) r->channel_mask = (uint32_t)strtoul(v, NULL, 16);
    if ((v = field(line, "b"))) r->blend_on = (uint8_t)strtoul(v, NULL, 16);
    if ((v = field(line, "B"))) {
        for (int i = 0; i < 8; i++) {
            if (!((r->blend_on >> i) & 1)) continue;
            for (int k = 0; k < 8; k++) {
                unsigned b;
                if (sscanf(v, "%2x", &b) != 1) return false;
                r->blend[i][k] = (uint8_t)b;
                v += 2;
            }
            if (*v == ',') v++;
        }
    }
    if ((v = field(line, "k"))) r->a2c = (uint8_t)strtoul(v, NULL, 16);
    r->topo = (v = field(line, "t")) ? (uint8_t)strtoul(v, NULL, 16) : 2;
    r->poly_fill = (v = field(line, "p")) ? (uint8_t)strtoul(v, NULL, 16) : 1;
    return r->vs && r->fs;
}

// ------------------------------------------------------------------ recorder (LARECOMP_RECORD_KEYS)
static pthread_mutex_t rec_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *rec_seen;  // line hashes (open addressing, 0 = empty)
static size_t rec_cap, rec_n;

static bool seen_add(uint64_t h) {  // false: already there
    if (!h) h = 1;
    if (rec_n * 2 >= rec_cap) {
        size_t cap = rec_cap ? rec_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < rec_cap; i++)
            if (rec_seen[i]) {
                size_t j = rec_seen[i] & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = rec_seen[i];
            }
        free(rec_seen);
        rec_seen = t, rec_cap = cap;
    }
    size_t j = h & (rec_cap - 1);
    while (rec_seen[j]) {
        if (rec_seen[j] == h) return false;
        j = (j + 1) & (rec_cap - 1);
    }
    rec_seen[j] = h;
    rec_n++;
    return true;
}

static const char *rec_path(void) {
    static const char *p;
    static int done;
    if (!done) { p = getenv("LARECOMP_RECORD_KEYS"); if (p && !*p) p = NULL; done = 1; }
    return p;
}

bool shader_rec_recording(void) { return rec_path() != NULL || shader_seen_on(); }

void shader_rec_note(const ShaderRec *r) {
    shader_seen_note(r);  // (the player's own list: queued, written off this thread)
    const char *path = rec_path();
    if (!path) return;
    char line[2048];
    shader_rec_format(r, line, sizeof line);
    pthread_mutex_lock(&rec_lock);
    static bool loaded;
    if (!loaded) {  // (an earlier run's records: appended to, never repeated)
        loaded = true;
        FILE *f = fopen(path, "r");
        char l[2048];
        while (f && fgets(l, sizeof l, f)) {
            l[strcspn(l, "\r\n")] = 0;
            if (l[0] == 'G' || l[0] == 'C') seen_add(shader_code_hash((const uint8_t *)l, strlen(l)));
        }
        if (f) fclose(f);
    }
    if (seen_add(shader_code_hash((const uint8_t *)line, strlen(line)))) {
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "%s\n", line); fclose(f); }
    }
    pthread_mutex_unlock(&rec_lock);
}

// ------------------------------------------------------------------ first visits
// (once per program / pipeline / compute shader for the process: a reboot into another seed builds them again, from
// the system's shader caches)
void shader_first_visit(const char *what, uint64_t a, uint64_t b, uint64_t id) {
    static _Atomic int n;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t *seen;
    static size_t cap, cnt;
    uint64_t h = id ^ (uint64_t)(uint8_t)what[1] << 56;
    if (!h) h = 1;
    pthread_mutex_lock(&lock);
    if (cnt * 2 >= cap) {
        size_t nc = cap ? cap * 2 : 1024;
        uint64_t *t = calloc(nc, sizeof *t);
        for (size_t i = 0; i < cap; i++)
            if (seen[i]) {
                size_t j = seen[i] & (nc - 1);
                while (t[j]) j = (j + 1) & (nc - 1);
                t[j] = seen[i];
            }
        free(seen);
        seen = t, cap = nc;
    }
    size_t j = h & (cap - 1);
    while (seen[j] && seen[j] != h) j = (j + 1) & (cap - 1);
    bool fresh = !seen[j];
    if (fresh) seen[j] = h, cnt++;
    pthread_mutex_unlock(&lock);
    if (!fresh) return;
    int k = ++n;
    if (b) LOG("[shader] first visit %d: %s %016" PRIx64 " %016" PRIx64 "\n", k, what, a, b);
    else LOG("[shader] first visit %d: %s %016" PRIx64 "\n", k, what, a);
}

// ------------------------------------------------------------------ index of the game files' shaders
// Every shader in the player's game files, by code hash: the BNSH containers (nn::gfx shader files) in the shader
// archives (*.bfsha), the effects (*.ptcl) and the UI archives (*.arc). Only locations are kept (file, offset).
typedef struct { uint64_t hash; uint32_t file, off, size, const_offset, const_size; } IdxEnt;
static IdxEnt *idx_tab;
static size_t idx_cap, idx_n;
typedef struct { char *path; uint8_t *mem; } IdxSrc;  // a game file, or (the main module's read-only data) memory
static IdxSrc *idx_files;
static int idx_nfiles;

static void idx_add(uint64_t h, uint32_t file, uint32_t off, uint32_t size, uint32_t coff, uint32_t csize) {
    if (!h) return;
    if (idx_n * 2 >= idx_cap) {
        size_t cap = idx_cap ? idx_cap * 2 : 16384;
        IdxEnt *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < idx_cap; i++)
            if (idx_tab[i].hash) {
                size_t j = idx_tab[i].hash & (cap - 1);
                while (t[j].hash) j = (j + 1) & (cap - 1);
                t[j] = idx_tab[i];
            }
        free(idx_tab);
        idx_tab = t, idx_cap = cap;
    }
    size_t j = h & (idx_cap - 1);
    while (idx_tab[j].hash) {
        if (idx_tab[j].hash == h) return;
        j = (j + 1) & (idx_cap - 1);
    }
    idx_tab[j] = (IdxEnt){h, file, off, size, coff, csize};
    idx_n++;
}

static const IdxEnt *idx_find(uint64_t h) {
    if (!idx_cap || !h) return NULL;
    for (size_t j = h & (idx_cap - 1); idx_tab[j].hash; j = (j + 1) & (idx_cap - 1))
        if (idx_tab[j].hash == h) return &idx_tab[j];
    return NULL;
}

static uint32_t rd32(const uint8_t *d, size_t o) { uint32_t v; memcpy(&v, d + o, 4); return v; }
static uint64_t rd64(const uint8_t *d, size_t o) { uint64_t v; memcpy(&v, d + o, 8); return v; }

// Code offsets seen in the current file
static uint64_t *off_tab;
static size_t off_cap, off_n;
static void off_reset(void) { if (off_tab) memset(off_tab, 0, off_cap * sizeof *off_tab); off_n = 0; }
static bool off_add(uint64_t o) {  // false: seen
    o++;  // (0 = empty)
    if (off_n * 2 >= off_cap) {
        size_t cap = off_cap ? off_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < off_cap; i++)
            if (off_tab[i]) {
                size_t j = (off_tab[i] * 0x9E3779B97F4A7C15ull >> 20) & (cap - 1);
                while (t[j]) j = (j + 1) & (cap - 1);
                t[j] = off_tab[i];
            }
        free(off_tab);
        off_tab = t, off_cap = cap;
    }
    size_t j = (o * 0x9E3779B97F4A7C15ull >> 20) & (off_cap - 1);
    while (off_tab[j]) {
        if (off_tab[j] == o) return false;
        j = (j + 1) & (off_cap - 1);
    }
    off_tab[j] = o;
    off_n++;
    return true;
}

// One BNSH container at d[b..]: its shader programs' stage codes. Every offset is checked against the container.
static void idx_bnsh(const uint8_t *d, size_t n, size_t b, uint32_t file) {
    if (b + 0x20 > n || memcmp(d + b + 0xC, "\xff\xfe", 2)) return;
    size_t fsz = rd32(d, b + 0x1C), first;
    if (fsz < 0x40 || b + fsz > n) return;
    first = (size_t)d[b + 0x16] | (size_t)d[b + 0x17] << 8;
    if (first + 0x28 > fsz || memcmp(d + b + first, "grsc", 4)) return;
    size_t c = first + 0x10;                      // container data: variation count +0xC, variations +0x10
    uint32_t nvar = rd32(d, b + c + 0xC);
    uint64_t pvar = rd64(d, b + c + 0x10);
    if (pvar >= fsz || nvar > (fsz - pvar) / 0x40) return;
    for (uint32_t v = 0; v < nvar; v++) {
        uint64_t pbin = rd64(d, b + pvar + (uint64_t)v * 0x40 + 0x10);  // variation: binary program
        if (!pbin || pbin + 0x38 > fsz) continue;
        for (int s = 0; s < 6; s++) {                                     // program: stage codes +8 (VS..CS)
            uint64_t pc = rd64(d, b + pbin + 8 + 8 * (uint64_t)s);
            if (!pc || pc + 0x20 > fsz) continue;
            uint64_t pctl = rd64(d, b + pc + 8), pcode = rd64(d, b + pc + 0x10);
            uint32_t csz = rd32(d, b + pc + 0x18);
            if (pctl + 0x750 > fsz || pcode >= fsz || csz > fsz - pcode) continue;
            uint32_t coff = rd32(d, b + pctl + 0x700), cs = rd32(d, b + pctl + 0x6FC);
            if (!coff || coff > csz || cs > csz - coff) continue;
            uint32_t len = coff + cs;
            if (!off_add(b + pcode)) continue;  // (variations share code: hash each once)
            idx_add(shader_code_hash(d + b + pcode, len), file, (uint32_t)(b + pcode), len, coff, cs);
        }
    }
}

static void idx_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = n > 0 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) == (size_t)n) {
        uint32_t file = (uint32_t)idx_nfiles;
        bool any = false;
        off_reset();
        for (size_t i = 0; i + 8 <= (size_t)n; i += 8)  // (containers are aligned)
            if (!memcmp(d + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(d, (size_t)n, i, file); }
        if (any) {
            idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
            idx_files[idx_nfiles++] = (IdxSrc){strdup(path), NULL};
        }
    }
    free(d);
    fclose(f);
}

// The main module (exefs/main, an NSO) holds a few shaders of its own in its data (LZ4-compressed in the file): its
// read-only and read-write data segments are kept decompressed for the run when they have any
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);
static void idx_nso(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *raw = n > 0x100 && n < 0x7FFFFFFF ? malloc((size_t)n) : NULL;
    if (raw && fread(raw, 1, (size_t)n, f) == (size_t)n && !memcmp(raw, "NSO0", 4)) {
        uint32_t flags = rd32(raw, 0xC);
        for (int sg = 1; sg < 3; sg++) {  // header: segment {file offset, memory offset, size} at 0x10 + 16 * i,
            uint32_t foff = rd32(raw, 0x10 + 16 * sg), size = rd32(raw, 0x18 + 16 * sg), csize = rd32(raw, 0x60 + 4 * sg);
            uint8_t *seg = size && size < (256u << 20) ? malloc(size) : NULL;  // file sizes at 0x60 + 4 * i
            bool ok = seg && (uint64_t)foff + csize <= (uint64_t)n;
            if (ok && (flags & (1u << sg))) ok = rt_lz4_decompress(raw + foff, csize, seg, size) == size;
            else if (ok) ok = csize >= size, memcpy(seg, raw + foff, ok ? size : 0);
            bool any = false;
            uint32_t file = (uint32_t)idx_nfiles;
            off_reset();
            for (size_t i = 0; ok && i + 8 <= size; i += 8)
                if (!memcmp(seg + i, "BNSH\0\0\0\0", 8)) { any = true; idx_bnsh(seg, size, i, file); }
            if (any) {
                idx_files = realloc(idx_files, sizeof *idx_files * (size_t)(idx_nfiles + 1));
                idx_files[idx_nfiles++] = (IdxSrc){NULL, seg};
            } else free(seg);
        }
    }
    free(raw);
    fclose(f);
}

static void idx_dir(const char *dir, int depth) {
    DIR *dd = depth < 8 ? opendir(dir) : NULL;
    if (!dd) return;
    struct dirent *e;
    while ((e = readdir(dd))) {
        if (e->d_name[0] == '.') continue;
        char p[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        size_t l = strlen(e->d_name);
        const char *ext = l > 5 ? e->d_name + l - 5 : "";
        if (!strcmp(ext, "bfsha") || !strcmp(ext, ".ptcl") || (l > 4 && !strcmp(e->d_name + l - 4, ".arc"))) idx_file(p);
        else {
            struct stat sb;
            if (stat(p, &sb) == 0 && S_ISDIR(sb.st_mode)) idx_dir(p, depth + 1);
        }
    }
    closedir(dd);
}

// The shader's code (+ its constants), read from the game files; NULL: not there
static uint8_t *blob_read(const IdxEnt *e, ShaderBlob *b, FILE **files) {
    uint8_t *d = calloc(1, (size_t)e->size + 0x100);  // (zero padding past the constants)
    if (idx_files[e->file].mem) memcpy(d, idx_files[e->file].mem + e->off, e->size);
    else {
        FILE **f = &files[e->file];
        if (!*f && !(*f = fopen(idx_files[e->file].path, "rb"))) { free(d); return NULL; }
        if (fseek(*f, (long)e->off, SEEK_SET) || fread(d, 1, e->size, *f) != e->size) { free(d); return NULL; }
    }
    *b = (ShaderBlob){d, e->size, NULL, e->const_offset, e->const_size};
    return d;
}

// ------------------------------------------------------------------ cache tags
#ifndef SHADER_TRANSLATOR_ID
#define SHADER_TRANSLATOR_ID "dev"
#endif
const char *larecomp_version(void);  // runtime/ui/launcher.mm

void shader_cache_tag(char *out, size_t n, const char *gpu) {
    snprintf(out, n, "%s translator %s cache %d | %s", larecomp_version(), SHADER_TRANSLATOR_ID, SHADER_CACHE_VERSION, gpu);
}

bool shader_cache_tag_ok(const char *tag_path, const char *tag) {
    FILE *f = fopen(tag_path, "rb");
    if (!f) return false;
    char have[1024];
    size_t got = fread(have, 1, sizeof have - 1, f);
    fclose(f);
    have[got] = 0;
    return !strcmp(have, tag);
}

bool shader_cache_write(const char *path, const void *data, size_t n) {
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    mkdir("cache", 0755);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (ok) {
#ifdef _WIN32
        remove(path);  // (rename doesn't replace on Windows; a crash here loses the cache, never corrupts it)
#endif
        ok = rename(tmp, path) == 0;
    }
    if (!ok) remove(tmp);
    return ok;
}

void shader_cache_tag_write(const char *tag_path, const char *tag) { shader_cache_write(tag_path, tag, strlen(tag)); }

// ------------------------------------------------------------------ the preparation seal
// cache/shader_prep.done: written by a complete tour, proof that every variant of the list was translated and built
// for these exact inputs. A later start stats the SPIR-V files listed in it and skips the tour entirely. Header:
//   recomp shader prep seal 1
//   game <main build id, main size, game>          (another game file set: invalid)
//   tag <build, translator, cache version, list>   (another build / translator / list: invalid)
//   list <hash of the exact list text>
//   pkg <package cache version>                    (another package: invalid)
//   pcache <cache/vk_pipelines.bin.tag's text>     (another build / GPU / driver: invalid)
// then one "spv <name>" per SPIR-V file the tour produced. Written only after renderer_prepare_end (the pipeline cache
// saved), only by a run that ended on its own, and by the copy of a package's own cache. LARECOMP_SHADER_PREP_FULL=1
// or LARECOMP_RECORD_KEYS force the tour (A/B measurement, recording).
#define SEAL_FILE "cache/shader_prep.done"
#define SEAL_MAGIC "recomp shader prep seal 1"
#define SEAL_SPV_DIR "cache/spirv"
#ifdef __APPLE__
#define SEAL_PCACHE "cache/shaders.metalarchive"  // (the Metal binary archive: the Vulkan file isn't there)
#define SEAL_PCACHE_TAG SEAL_PCACHE ".tag"
#else
#define SEAL_PCACHE "cache/vk_pipelines.bin"
#define SEAL_PCACHE_TAG "cache/vk_pipelines.bin.tag"
#endif
#define SEAL_SEEN "cache/shader_seen.txt"
#define SEAL_MAX (8u << 20)

// The cache the package itself carries (PS4: files staged into /app0, see ps4/build.sh), and its version file. The
// copy is used once per package version, in place of the first tour (pkg_cache_bootstrap).
#define PKG_CACHE "/app0/assets/shadercache"
#define PKG_VERSION PKG_CACHE "/version.txt"

typedef struct {
    char *game, *tag, *pcache;
    uint64_t list;
    uint64_t pkg;  // the package's cache version (0: no package, or none yet)
    uint64_t seen_len, seen_hash;  // the player's list as the tour covered it (appended records are new work)
    bool has_seen, has_pkg;
    char **spv;
    size_t nspv;
} Seal;

static void seal_free(Seal *s) {
    free(s->game), free(s->tag), free(s->pcache);
    for (size_t i = 0; i < s->nspv; i++) free(s->spv[i]);
    free(s->spv);
    memset(s, 0, sizeof *s);
}

static char *seal_read_all(void) {
    FILE *f = fopen(SEAL_FILE, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *d = n > 0 && n < (long)SEAL_MAX ? malloc((size_t)n + 1) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    if (d) d[n] = 0;
    fclose(f);
    return d;
}

// The next line of a seal buffer, NUL-terminated and stripped of \r (NULL: the end)
static char *seal_line(char **p) {
    if (!*p) return NULL;
    char *s = *p;
    char *e = strchr(s, '\n');
    if (e) *e = 0, *p = e + 1;
    else *p = NULL;
    size_t l = strlen(s);
    if (l && s[l - 1] == '\r') s[--l] = 0;
    return s;
}

static bool spv_name_ok(const char *n) {
    if (strlen(n) != 20 || strcmp(n + 16, ".spv")) return false;
    for (int i = 0; i < 16; i++)
        if (!isxdigit((unsigned char)n[i])) return false;
    return true;
}

// The game files as one id: the main module's NSO header build ID and size (another game version has another; the
// header is 8 bytes at 0x40, the same bytes the launcher's version check reads)
static void seal_game_key(const char *romfs, char *out, size_t n) {
    char p[1100];
    snprintf(p, sizeof p, "%s/../exefs/main", romfs);
    unsigned char id[8] = {0};
    long sz = 0;
    FILE *f = fopen(p, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        sz = ftell(f);
        fseek(f, 0x40, SEEK_SET);
        if (fread(id, 1, sizeof id, f) != sizeof id) memset(id, 0, sizeof id);
        fclose(f);
    }
    char hex[17] = "";
    for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", id[i]);
    snprintf(out, n, "%s %ld %s", game_other() ? "other" : "main", sz, hex);
}

static void seal_tag(char *out, size_t n, const char *src) {
    snprintf(out, n, "%s translator %s cache %d list %s", larecomp_version(), SHADER_TRANSLATOR_ID, SHADER_CACHE_VERSION, src);
}

static bool read_small(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t got = fread(out, 1, n - 1, f);
    fclose(f);
    while (got && (out[got - 1] == '\n' || out[got - 1] == '\r')) got--;
    out[got] = 0;
    return got > 0;
}

static char *read_text(const char *path, size_t *n);
static double ms_now(void);

// The package's cache version, hashed ("0": no packaged cache). A new package gets a new version file: another seal.
static uint64_t seal_pkg_id(void) {
#ifdef __ORBIS__
    size_t n = 0;
    char *t = read_text(PKG_VERSION, &n);
    if (t) {
        uint64_t h = n ? shader_code_hash((const uint8_t *)t, n) : 0;
        free(t);
        return h ? h : 1;
    }
#endif
    return 0;
}

// NULL: the seal is for these inputs and the pipeline cache. Else: why not (static text for the log). *missing: the
// sealed SPIR-V files gone now (a valid seal is still fast: those translate at first use, as any unlisted shader).
static const char *seal_check(const char *romfs, const char *src, uint64_t list_hash, Seal *s, size_t *missing) {
    *missing = 0;
    memset(s, 0, sizeof *s);
    char *d = seal_read_all();
    if (!d) return "no seal";
    const char *why = NULL;
    char *p = d, *line;
    if (!(line = seal_line(&p)) || strcmp(line, SEAL_MAGIC)) { why = "seal version"; goto out; }
    while ((line = seal_line(&p))) {
        if (!*line) continue;
        if (!strncmp(line, "spv ", 4)) {
            if (!spv_name_ok(line + 4)) continue;
            s->spv = realloc(s->spv, (s->nspv + 1) * sizeof *s->spv);
            s->spv[s->nspv++] = strdup(line + 4);
        } else if (!strncmp(line, "game ", 5)) s->game = strdup(line + 5);
        else if (!strncmp(line, "tag ", 4)) s->tag = strdup(line + 4);
        else if (!strncmp(line, "list ", 5)) s->list = strtoull(line + 5, NULL, 16);
        else if (!strncmp(line, "pkg ", 4)) {
            unsigned long long p;
            if (sscanf(line + 4, "%llx", &p) == 1) s->pkg = p, s->has_pkg = true;
        } else if (!strncmp(line, "seen ", 5)) {
            unsigned long long sl, sh;
            if (sscanf(line + 5, "%llu %llx", &sl, &sh) == 2) s->seen_len = sl, s->seen_hash = sh, s->has_seen = true;
        } else if (!strncmp(line, "pcache ", 7)) s->pcache = strdup(line + 7);
    }
    if (!s->game || !s->tag || !s->pcache || !s->list || !s->has_seen || !s->has_pkg) { why = "seal truncated"; goto out; }
    char key[256], tag[256];
    seal_game_key(romfs, key, sizeof key);
    seal_tag(tag, sizeof tag, src);
    if (strcmp(s->game, key)) { why = "game files changed"; goto out; }
    if (strcmp(s->tag, tag)) { why = "build or translator changed"; goto out; }
    if (s->list != list_hash) { why = "shader list changed"; goto out; }
    if (s->pkg != seal_pkg_id()) { why = "package changed"; goto out; }
    struct stat sb;
    if (stat(SEAL_PCACHE, &sb) || sb.st_size <= 0) { why = "no pipeline cache"; goto out; }
    char pt[1024];
    if (!read_small(SEAL_PCACHE_TAG, pt, sizeof pt)) { why = "no pipeline cache tag"; goto out; }
    if (strcmp(pt, s->pcache)) { why = "pipeline cache from another build or GPU"; goto out; }
    if (!s->nspv) { why = "seal lists no SPIR-V"; goto out; }
    char path[64];
    for (size_t i = 0; i < s->nspv; i++) {
        snprintf(path, sizeof path, SEAL_SPV_DIR "/%s", s->spv[i]);
        if (stat(path, &sb) || sb.st_size < 20) (*missing)++;  // (the SPIR-V header, at least)
    }
    // A few gone: leave them to first use. A cleared / mostly gone cache: tour again (the sets are a function of the
    // list, so the tour refills them and seals once, instead of every first use translating for good)
    if (*missing && *missing * 4 > s->nspv) why = "SPIR-V cache mostly gone";
out:
    free(d);
    return why;
}

static int str_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static char *read_text(const char *path, size_t *n) {
    *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *d = sz >= 0 && sz < (long)SEAL_MAX ? malloc((size_t)sz + 1) : NULL;
    if (d && sz > 0 && fread(d, 1, (size_t)sz, f) != (size_t)sz) { free(d); d = NULL; }
    fclose(f);
    if (d) d[sz] = 0, *n = (size_t)sz;
    return d;
}

// The SPIR-V cache's files, sorted (NULL: none)
static char **spv_dir(size_t *n) {
    *n = 0;
    DIR *d = opendir(SEAL_SPV_DIR);
    if (!d) return NULL;
    char **v = NULL;
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!spv_name_ok(e->d_name)) continue;
        if (*n == cap) v = realloc(v, (cap = cap ? cap * 2 : 512) * sizeof *v);
        v[(*n)++] = strdup(e->d_name);
    }
    closedir(d);
    if (*n) qsort(v, *n, sizeof *v, str_cmp);
    return v;
}

// After a complete tour: the seal for the next start (false: not written, the log says why - never fatal). The seen
// list is covered up to cover bytes (rewritten: the file was pruned and all of it was prepared); anything appended
// since is left for the next start.
static bool seal_write(const char *romfs, const char *src, uint64_t list_hash, size_t cover, bool rewritten) {
    char key[256], tag[256], pt[1024];
    seal_game_key(romfs, key, sizeof key);
    seal_tag(tag, sizeof tag, src);
    bool have = read_small(SEAL_PCACHE_TAG, pt, sizeof pt);
#ifdef __APPLE__  // (the archive is saved off the preparation thread: give it a moment)
    for (int i = 0; i < 60 && !have; i++) {
        struct timespec ts = {0, 50000000};
        nanosleep(&ts, NULL);
        have = read_small(SEAL_PCACHE_TAG, pt, sizeof pt);
    }
#endif
    if (!have) {
        LOG("[shader] seal: not written (no pipeline cache tag)\n");
        return false;
    }
    size_t sn = 0;
    char *st = shader_seen_on() ? read_text(SEAL_SEEN, &sn) : NULL;  // (the player's list the tour covered)
    if (st && !rewritten && sn > cover) sn = cover;                   // (appended while the tour ran: not covered)
    uint64_t shash = sn ? shader_code_hash((const uint8_t *)st, sn) : 0;
    free(st);
    size_t np;
    char **spv = spv_dir(&np);
    if (!np) {
        LOG("[shader] seal: not written (no SPIR-V in %s)\n", SEAL_SPV_DIR);
        free(spv);
        return false;
    }
    size_t cap = 1024 + np * 32, o;
    char *b = malloc(cap);
    o = (size_t)snprintf(b, cap, SEAL_MAGIC "\ngame %s\ntag %s\nlist %016llx\npkg %016llx\nseen %llu %016llx\npcache %s\n",
                         key, tag, (unsigned long long)list_hash, (unsigned long long)seal_pkg_id(),
                         (unsigned long long)sn, (unsigned long long)shash, pt);
    for (size_t i = 0; i < np && o + 32 < cap; i++) o += (size_t)snprintf(b + o, cap - o, "spv %s\n", spv[i]);
    bool ok = shader_cache_write(SEAL_FILE, b, o);
    free(b);
    for (size_t i = 0; i < np; i++) free(spv[i]);
    free(spv);
    if (ok) LOG("[shader] seal: written (%zu SPIR-V, seen %zu); the next start skips the tour\n", np, sn);
    else LOG("[shader] seal: not written (write failed)\n");
    return ok;
}

// The seal for the cache as it is on disk now (after a package copy, or when the device has the package's cache but
// lost the seal); the seen file is covered whole.
#ifdef __ORBIS__
static void seal_current(const char *romfs, const char *src, uint64_t list_hash) {
    size_t sn = 0;
    char *st = shader_seen_on() ? read_text(SEAL_SEEN, &sn) : NULL;
    seal_write(romfs, src, list_hash, sn, false);
    free(st);
}
#endif

// PS4: the package carries the cache of a real run (/app0/assets/shadercache: spirv/, vk_pipelines.bin, shader_seen.txt
// and the version). Copies it into cache/ when the device has no cache of this package version - the first tour then
// only covers what the package lacks (a new seen record), or nothing at all. The version file is copied last: an
// interrupted copy is redone, never used.
#ifdef __ORBIS__
static bool copy_file(const char *from, const char *to) {
    FILE *a = fopen(from, "rb");
    if (!a) return false;
    FILE *b = fopen(to, "wb");
    if (!b) { fclose(a); return false; }
    char buf[1 << 16];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0)
        if (fwrite(buf, 1, n, b) != n) { ok = false; break; }
    fclose(a);
    ok &= fclose(b) == 0;
    return ok;
}

static bool pkg_cache_bootstrap(void (*progress)(int done, int total)) {
    size_t an = 0, bn = 0;
    char *a = read_text(PKG_VERSION, &an);
    if (!a) return false;  // (no packaged cache: a dev build)
    char *b = read_text("cache/version.txt", &bn);
    bool same = b && an == bn && !memcmp(a, b, an);
    free(a);
    free(b);
    if (same) return false;  // (already from this package)
    double t0 = ms_now();
    mkdir("cache", 0755);
    mkdir("cache/spirv", 0755);
    remove(SEAL_FILE);  // (another package's seal: never checked against these files)
    DIR *d = opendir(PKG_CACHE "/spirv");
    int nspv = 0, copied = 0, failed = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) nspv += spv_name_ok(e->d_name);
    int total = nspv + 3;
    if (d) rewinddir(d);
    while (d && (e = readdir(d))) {
        if (!spv_name_ok(e->d_name)) continue;
        char from[1100], to[1100];
        snprintf(from, sizeof from, PKG_CACHE "/spirv/%s", e->d_name);
        snprintf(to, sizeof to, SEAL_SPV_DIR "/%s", e->d_name);
        if (copy_file(from, to)) copied++;
        else failed++;
        if (progress && (copied + failed) % 32 == 0) progress(copied + failed, total);
    }
    if (d) closedir(d);
    if (copy_file(PKG_CACHE "/vk_pipelines.bin", SEAL_PCACHE) &&
        copy_file(PKG_CACHE "/vk_pipelines.bin.tag", SEAL_PCACHE_TAG))
        copied += 2;
    else failed++;
    size_t sn = 0;
    char *st = read_text(PKG_CACHE "/shader_seen.txt", &sn);
    if (st) {
        shader_seen_merge(st);  // (keeps what the device learned, adds what the package has)
        free(st);
    }
    if (copied) copied++;
    bool ok = !failed && nspv;
    if (ok && copy_file(PKG_VERSION, "cache/version.txt")) {
        if (progress) progress(total, total);
        LOG("[shader] package cache: copied %d SPIR-V + the pipeline cache in %.0f ms\n", copied - 1, ms_now() - t0);
        return true;
    }
    LOG("[shader] package cache: copy failed (%d files); the tour covers it\n", failed + 1);
    return false;
}
#endif

// ------------------------------------------------------------------ the run
static const char shipped_list[] =
#include "shader_variants.inc"
    ;

// (another game - the EoW experiment: its own list, when the build had one; else none)
static const char other_list[] =
#include "shader_variants_other.inc"
    ;

const char *shader_prep_shipped_list(void) { return game_other() ? other_list : shipped_list; }

// The game files' shaders as one id (order-independent): another game version has another
static uint64_t idx_game_id(void) {
    uint64_t g = idx_n;
    for (size_t i = 0; i < idx_cap; i++)
        if (idx_tab[i].hash) g += (idx_tab[i].hash ^ (idx_tab[i].hash >> 31)) * 0x9E3779B97F4A7C15ull;
    return g ? g : 1;
}

static double ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel);
bool shader_prep_run(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;  // (one run at a time: the index, the translator)
    pthread_mutex_lock(&one);
    bool ok = prep_run_locked(romfs, progress, cancel);
    pthread_mutex_unlock(&one);
    return ok;
}

static bool prep_run_locked(const char *romfs, void (*progress)(int done, int total), const volatile int *cancel) {
    double t0 = ms_now();
    extern bool maxwell_skip_unsupported_stores;  // (as nvnDeviceInitialize: the start screen's preparation runs before
    maxwell_skip_unsupported_stores = game_other() != NULL;  // it, and EoW's SUST.B compute shaders failed there)
    extern uint32_t maxwell_shadow_texel_off;
    maxwell_shadow_texel_off = game_other() ? 0x280 : 0x240;  // (maxwell/shader.h)
    char *list = NULL;
    if (getenv("LARECOMP_SHADER_LIST")) {
        FILE *f = fopen(getenv("LARECOMP_SHADER_LIST"), "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long n = ftell(f);
            fseek(f, 0, SEEK_SET);
            list = calloc(1, (size_t)(n > 0 ? n : 0) + 1);
            if (n > 0 && fread(list, 1, (size_t)n, f) != (size_t)n) list[0] = 0;
            fclose(f);
        }
    } else list = strdup(shader_prep_shipped_list());  // (another game: its own list - LA's is LA's - and its seen list)
    if (!list || (!*list && !game_other())) { free(list); LOG("[shader] preparation: no variant list\n"); return false; }
    // Fast path: a complete tour's seal for these exact inputs (and its pipeline cache) means no tour at all. The
    // seal's SPIR-V is stat'ed only; none of the game files are indexed.
    const char *src = getenv("LARECOMP_SHADER_LIST") ? "dev" : game_other() ? "other" : "shipped";
    uint64_t list_hash = shader_code_hash((const uint8_t *)list, strlen(list));
#ifdef __ORBIS__
    // (the package's own cache, once per package version: the seal below then covers it, as after a tour. Same when the
    // cache is that package's but the seal file was lost - a broken cache still tours, see seal_check)
    if (pkg_cache_bootstrap(progress)) seal_current(romfs, src, list_hash);
    else if (access(SEAL_FILE, F_OK) != 0 && access(PKG_VERSION, F_OK) == 0) seal_current(romfs, src, list_hash);
#endif
    const char *force = getenv("LARECOMP_SHADER_PREP_FULL");
    bool record = getenv("LARECOMP_RECORD_KEYS") != NULL;  // (a recording tour: the point is to walk the list)
    Seal seal = {0};
    size_t missing_spv = 0;
    const char *why = force && atoi(force) ? "LARECOMP_SHADER_PREP_FULL"
                     : record ? "LARECOMP_RECORD_KEYS"
                              : seal_check(romfs, src, list_hash, &seal, &missing_spv);
    if (why) LOG("[shader] fast path: no (%s); full tour\n", why);
    // Past here a tour runs. A valid seal only means the shipped list is done: records added to the player's list by
    // the last session (the file is append-only; a rewritten file makes all of it new) are what may still need a
    // background pass, and only those are prepared.
    bool fast = why == NULL;
    char *fill = NULL;
    uint64_t seen_game;
    char *seen = shader_seen_read(&seen_game);  // (the player's own list: after the shipped one)
    size_t seen_cover = seen ? strlen(seen) : 0;  // (what this run can cover)
    bool seen_rewritten = false;
    if (fast) {
        size_t n = seen ? strlen(seen) : 0;
        bool covered = n >= seal.seen_len &&
                       (!seal.seen_len || shader_code_hash((const uint8_t *)seen, (size_t)seal.seen_len) == seal.seen_hash);
        fill = strdup(covered && seen ? seen + seal.seen_len : seen ? seen : "");
        int nfill = 0;
        for (const char *p = fill; p && *p; p++)
            if ((p == fill || p[-1] == '\n') && (*p == 'G' || *p == 'C')) nfill++;
#ifdef __ORBIS__
        // On PS4 HDD, indexing all 9,000+ shaders from RomFS takes >60 s just to re-prepare a handful of
        // newly-seen records whose SPIR-V and RADV pipeline cache were already written during the session that
        // saw them. When the seal is valid, advance the seal over small incremental seen additions and boot fast.
        if (nfill > 0 && nfill < 64) {
            LOG("[shader] fast path: seal valid (%zu SPIR-V); skipping RomFS index for %d already-cached seen record(s), %.0f ms\n",
                seal.nspv, nfill, ms_now() - t0);
            seal_write(romfs, src, list_hash, seen_cover, false);
            nfill = 0;
        }
#endif
        if (!nfill) {
            if (missing_spv)
                LOG("[shader] fast path: seal valid, %zu of %zu SPIR-V missing (they translate at first use); no tour, %.0f ms\n",
                    missing_spv, seal.nspv, ms_now() - t0);
            else LOG("[shader] fast path: seal valid, %zu SPIR-V present; no tour, %.0f ms\n", seal.nspv, ms_now() - t0);
            if (progress) progress(0, 0), progress(1, 1);
            seal_free(&seal);
            free(seen);
            free(fill);
            free(list);
            return true;
        }
        LOG("[shader] fast path: seal valid but %d new seen record(s); preparing only those", nfill);
        if (missing_spv) LOG(", %zu of %zu SPIR-V missing (they translate at first use)", missing_spv, seal.nspv);
        LOG("\n");
    }
    seal_free(&seal);
    if (!renderer_prepare_begin()) { free(seen); free(fill); free(list); LOG("[shader] preparation: no GPU device yet\n"); return false; }
    if (progress) progress(0, 0);  // (the total once the game files are indexed)
    if (!idx_n) {
        idx_dir(romfs, 0);
        char main_nso[1100];  // (<game files>/exefs/main, next to romfs/)
        snprintf(main_nso, sizeof main_nso, "%s/../exefs/main", romfs);
        idx_nso(main_nso);
    }
    double t_idx = ms_now() - t0;
    if (idx_n) {  // (the player's list of other game files - none yet, or an update: only what this game has)
        uint64_t game = idx_game_id();
        char *keep = NULL;
        if (seen && seen_game != game) {
            size_t n = 0;
            keep = calloc(1, strlen(seen) + 1);
            for (char *line = seen, *next; *line; line = next) {
                next = strchr(line, '\n');
                size_t l = next ? (size_t)(next - line) : strlen(line);
                next = next ? next + 1 : line + l;
                char one[2048];
                ShaderRec r;
                if (l >= sizeof one) continue;
                memcpy(one, line, l), one[l] = 0;
                if (!shader_rec_parse(one, &r) || !idx_find(r.vs) || (r.kind == 'G' && !idx_find(r.fs))) continue;
                memcpy(keep + n, line, l), n += l, keep[n++] = '\n';
            }
            free(seen);
            seen = strdup(keep);
            seen_rewritten = true;
        }
        shader_seen_prep_done(game, keep);
        free(keep);
    }
    if (fast) {  // (the fill alone: the shipped list's records are done already)
        free(list);
        list = fill;
        fill = NULL;
        free(seen);
        seen = NULL;
    }
    // The records this run prepares, counted first so the count the start screen shows is real: lines that parse,
    // the player's own ones not in the shipped list, and only those whose shaders are in the game files
    int nwork = 0, cap = 0, missing = 0, nshipped = 0;  // (work[0 .. nshipped): the shipped list's)
    char **work = NULL;
    for (int own = 0; own < 2; own++)  // the shipped list, then the player's own
    for (char *line = own ? seen : list, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        else next = line + strlen(line);
        ShaderRec r;
        if (!shader_rec_parse(line, &r)) continue;
        if (own && !getenv("LARECOMP_SHADER_LIST") && shader_seen_shipped(line)) continue;  // (prepared already)
        if (!idx_find(r.vs) || (r.kind == 'G' && !idx_find(r.fs))) { missing++; continue; }
        if (nwork == cap) work = realloc(work, (size_t)(cap = cap ? cap * 2 : 1024) * sizeof *work);
        work[nwork++] = line;
        if (!own) nshipped = nwork;
    }
    // The bar follows the shaders *processed*: with the queued builds (renderer_prepare_pending) taken out, a cache
    // hit queued thousands of builds and the bar sat clamped at 0 for minutes (the queue is filled up front). The
    // count shown only goes up, and never past the total; the last builds still gate the end below.
    int total = nwork, shown = 0;
#define PREP_REPORT(d) do { int d_ = (d); if (d_ > total) d_ = total; if (d_ > shown) shown = d_; \
                            if (progress) progress(shown, total); } while (0)
    PREP_REPORT(0);
    FILE **files = calloc((size_t)idx_nfiles + 1, sizeof *files);
    int done = 0, prepared = 0, failed = 0, prepared_seen = 0;
    for (int i = 0; i < nwork && !(cancel && *cancel); i++) {
        ShaderRec r;
        shader_rec_parse(work[i], &r);
        const IdxEnt *ev = idx_find(r.vs), *ef = r.kind == 'G' ? idx_find(r.fs) : NULL;
        ShaderBlob bv = {0}, bf = {0};
        uint8_t *dv = blob_read(ev, &bv, files), *df = ef ? blob_read(ef, &bf, files) : NULL;
        if (!dv || (r.kind == 'G' && !df)) missing++;
        else if (renderer_prepare(&r, &bv, &bf)) *(i >= nshipped ? &prepared_seen : &prepared) += 1;
        else failed++;
        free(dv);
        free(df);
        if ((++done & 7) == 0) PREP_REPORT(done);
    }
    while (!(cancel && *cancel) && renderer_prepare_pending()) {  // (the last builds)
        PREP_REPORT(done);
        struct timespec ts = {0, 5000000};
        nanosleep(&ts, NULL);
    }
    bool completed = !(cancel && *cancel);
    if (completed) renderer_prepare_end();
    PREP_REPORT(total);
#undef PREP_REPORT
    free(work);
    for (int i = 0; i < idx_nfiles; i++) if (files[i]) fclose(files[i]);
    free(files);
    free(list);
    free(seen);
    LOG("[shader] prepared %d + %d seen before, not found %d%s%s (%d failed; index %zu shaders in %.0f ms, total %.0f ms)\n",
        prepared, prepared_seen, missing, cancel && *cancel ? ", " : "", cancel && *cancel ? "skipped" : "", failed, idx_n, t_idx, ms_now() - t0);
    // (a cancelled run: no seal, the next start tours again. A fill that left failures: the old seal stays, so the
    // next start is still fast and those records are retried)
    if (completed && !(fast && failed)) seal_write(romfs, src, list_hash, seen_cover, seen_rewritten);
    else if (completed && failed) LOG("[shader] seal: kept (%d record(s) failed, retried next start)\n", failed);
    return true;
}

void shader_prep_boot(const char *romfs) {
    const char *e = getenv("LARECOMP_SHADER_PREP");
    if (!e || !atoi(e)) return;  // (the start screen prepares them, EoW's too)
    shader_prep_run(romfs, NULL, NULL);
}
