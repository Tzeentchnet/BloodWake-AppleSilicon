/* The whole way from the title's draw commands to the triangles a back end is
 * given, with vertex programs run together (bw_vsh_batch.h) and one at a time.
 *
 * The same random draws go through the executor in two child processes, since
 * it reads its settings once: BW_VSH_BATCH unset, and 0. Every vertex handed to
 * the back end must be the same float for float, NaN for NaN. What varies is
 * what the batches had to get right here rather than in the interpreter: data
 * formats and strides, inputs with no array, arrays that run off the end of
 * memory, repeated indices, indices too big for the vertex cache, inline
 * vertices, points, and the position fix-ups after the program. */
/* The interpreter is built in here, so that this file can stand between the
 * executor and its batches and count them. By path, as in test_main.c. */
#define bw_vsh_batch_run run_batch
#include "../../src/toolkit_patches/kernel/nv2a_vsh_interp.c"
#undef bw_vsh_batch_run
#include "bw_backend_ext.h"
#include "platform/win32_compat.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MEM_BYTES 0x4000000u                          /* all 64 MB of the console's */
#define DATA_AT   0x20000u
#define DATA_BYTES 0x480000u                          /* past the highest index's vertex */
#define COLOR_AT  0x1000u
#define DRAWS     6000u

static _Alignas(16) uint8_t s_mem[MEM_BYTES + 64];
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base = 0x300000u, g_xbox_stack_size = 0x200000u;

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
void xbox_Nv2aFrameCounterFlip(void) {}
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
int nv2a_pb_dma_walk(void) { return 1; }
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 0; }
ULONGLONG GetTickCount64(void) { return 1000; }
int bw_ab_off(const char *fix) { (void)fix; return 0; }
void bw_ab_frame(uint32_t frame) { (void)frame; }

extern void nv2a_pb_exec_method(uint32_t subchannel, uint32_t method, uint32_t parameter);

static unsigned long s_batches;
void bw_vsh_batch_run(const BwVshReg in[NV2A_VSH_INPUTS], uint32_t n,
                      Nv2aVshOutput *out, const uint32_t *slot)
{
    s_batches++;
    run_batch(in, n, out, slot);
}

static FILE *s_file;
static uint32_t s_draw_no;

/* One record per batch handed over: which draw, how many vertices, the lot. */
static void record(const Nv2aSurface *s, const BwXBatch *b)
{
    uint32_t head[2] = { s_draw_no, b->count };
    (void)s;
    fwrite(head, sizeof head, 1, s_file);
    fwrite(b->vertices, sizeof *b->vertices, b->count, s_file);
}
static void plain_draw(const Nv2aSurface *s, const Nv2aBatch *b) { (void)s; (void)b; }
static const Nv2aBackend s_backend = { NULL, plain_draw, NULL };
static const BwXBackend s_xbackend = { record, NULL, NULL, NULL };

static void method(uint32_t m, uint32_t value) { nv2a_pb_exec_method(0, m, value); }
static void methodf(uint32_t m, float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    method(m, u);
}

static uint32_t s_rng = 2463534242u;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}
static float rndf(void) { return ((float)(rnd() & 0xFFFF) / 65535.0f - 0.5f) * 8.0f; }

/* Up to 30 random instructions, then oPos = v0 * c + c', so that most batches
 * have triangles to hand over. Now and then oPos.w is left 0 or infinite. */
static void load_program(void)
{
    uint32_t len = rnd() % 30, i, k, w[4];
    method(0x1E9C, 0);
    for (i = 0; i <= len; i++) {
        w[0] = 0;
        w[1] = rnd() & 0x0FFFFFFFu;
        w[2] = rnd();
        w[3] = rnd() & ~1u;
        w[1] = (w[1] & ~(0xFFu << 13)) | (rnd() % 160u) << 13;
        if (((w[3] >> 11) & 1) && !((w[3] >> 3) & 0xFF))
            w[3] += 3u << 3;                           /* oPos is the last one's */
        if (i == len) {                                /* mad oPos, v0, c[190], -c[190].wzyx.. */
            w[1] = 4u << 21 | 190u << 13 | 0x1Bu;
            w[2] = 2u << 26 | 0x1Bu << 17 | 3u << 11 | 0xE4u << 2;
            w[3] = 3u << 28 | 0xFu << 12 | 1u << 11 | 1u;
        }
        for (k = 0; k < 4; k++)
            method(0x0B00 + 4 * k, w[k]);
    }
    method(0x1EA0, 0);
}

static void load_constants(void)
{
    static const float w[] = { 1.0f, 0.5f, 2.0f, 0.0f, INFINITY };
    uint32_t i;
    method(0x1EA4, 0);
    for (i = 0; i < 192 * 4; i++)
        methodf(0x0B80 + 4 * (i % 4), rndf());
    method(0x1EA4, 190);
    methodf(0x0B80, w[rnd() % (rnd() % 8 ? 3 : 5)]);
    methodf(0x0B84, 1.0f + rndf() / 8.0f);
    methodf(0x0B88, 1.0f);
    methodf(0x0B8C, 1.0f);
}

static void load_arrays(void)
{
    uint32_t a;
    for (a = 0; a < 16; a++) {
        static const uint32_t types[] = { 0, 1, 2, 2, 2, 4, 5, 6, 3 };
        uint32_t type = types[rnd() % 9], size = 1 + rnd() % 4;
        uint32_t at = DATA_AT + (rnd() % 0x20000u) * 4, stride = (rnd() % 16) * 4;
        if (a == 0) {                                  /* positions: floats, mostly there */
            type = 2;
            size = 3 + rnd() % 2;
            stride = 16 + (rnd() % 4) * 4;
        }
        if (type == 0)
            size = 4;
        if (a && rnd() % 3 == 0)
            size = 0;                                  /* no array: the current value */
        if (rnd() % 24 == 0)
            at = 0x03FFFFE0u + (rnd() % 16) * 4;       /* runs off the end of memory */
        if (rnd() % 24 == 0)
            stride = 0;
        method(0x1720 + 4 * a, at);
        method(0x1760 + 4 * a, type | size << 4 | stride << 8);
        if (size == 0) {
            uint32_t k;
            for (k = 0; k < 4; k++)
                methodf(0x1A00 + 16 * a + 4 * k, rndf());
        }
    }
}

static void draw(void)
{
    static const uint32_t prims[] = { 5, 5, 6, 6, 7, 8, 9, 10, 1 };
    uint32_t n = 1 + rnd() % (rnd() % 8 ? 48 : 400), base = rnd() % 512, i;
    uint32_t how = rnd() % 6;
    method(0x17FC, prims[rnd() % 9]);
    if (how == 0) {                                    /* a run */
        method(0x1810, base | (n > 256 ? 255 : n - 1) << 24);
    } else if (how == 1) {                             /* the vertices themselves */
        for (i = 0; i < n * 8; i++)
            methodf(0x1818, rndf() * 40.0f);
    } else {                                           /* indices, many repeated */
        uint32_t range = 1 + rnd() % n;
        for (i = 0; i < n; i++) {
            if (how == 2 && rnd() % 16 == 0)
                method(0x1808, 65500 + rnd() % 100);   /* both sides of the cache's end */
            else if (how == 3)
                method(0x1800, (base + rnd() % range) | (base + rnd() % range) << 16);
            else
                method(0x1808, base + rnd() % range);
        }
    }
    method(0x17FC, 0);
}

static int run_draws(const char *path, const char *batch)
{
    uint32_t i;
    if (batch)
        setenv("BW_VSH_BATCH", batch, 1);
    else
        unsetenv("BW_VSH_BATCH");
    setenv("RECOMP_PB_EXEC", "1", 1);
    setenv("RECOMP_FLIP_PACING", "0", 1);
    if (!(s_file = fopen(path, "wb")))
        return 1;
    for (i = 0; i < DATA_BYTES + 64; i += 4) {         /* floats that are also fair bytes */
        float f = rndf() * 40.0f;                      /* the last 64, memory's last bytes */
        memcpy(s_mem + (i < DATA_BYTES ? DATA_AT + i : MEM_BYTES - 64 + i - DATA_BYTES), &f, 4);
    }
    nv2a_backend_register(&s_backend);
    bw_backend_ext_register(&s_xbackend);
    method(0x0208, 0x0008);
    method(0x0200, 640u << 16);
    method(0x0204, 480u << 16);
    method(0x020C, 2560);
    method(0x0210, COLOR_AT);
    method(0x1E60, 1);                                 /* combiners seen */
    method(0x1E94, 2);                                 /* vertex programs */
    for (s_draw_no = 0; s_draw_no < DRAWS; s_draw_no++) {
        if (s_draw_no == DRAWS / 2)
            method(0x0208, 0x1108);                    /* an anti-aliased surface */
        if (rnd() % 3 == 0) load_program();
        if (rnd() % 3 == 0) load_constants();
        if (rnd() % 2 == 0) load_arrays();
        method(0x1E98, rnd() % 16 == 0);               /* CXT_WRITE: one at a time */
        draw();
    }
    if (batch ? s_batches != 0 : s_batches < DRAWS / 2)
        return 1;                                      /* not the path asked for */
    return fclose(s_file) != 0;
}

static float *read_all(const char *path, size_t *count)
{
    FILE *f = fopen(path, "rb");
    long size;
    float *p;
    if (!f || fseek(f, 0, SEEK_END) || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET))
        return NULL;
    p = malloc((size_t)size);
    *count = p ? fread(p, 4, (size_t)size / 4, f) : 0;
    fclose(f);
    return p;
}

int main(void)
{
    char dir[] = "/tmp/bw-vertex-programs-XXXXXX", path[2][64];
    size_t n[2] = {0, 0}, i, bad = 0, nans = 0;
    float *v[2];
    int k, status;

    if (!mkdtemp(dir))
        return 2;
    for (k = 0; k < 2; k++) {
        pid_t child;
        snprintf(path[k], sizeof path[k], "%s/%d", dir, k);
        if (!(child = fork())) {
            freopen("/dev/null", "w", stderr);         /* the executor's report */
            _exit(run_draws(path[k], k ? "0" : NULL));
        }
        if (child < 0 || waitpid(child, &status, 0) != child || status)
            bad++;
    }
    for (k = 0; k < 2; k++) {
        v[k] = read_all(path[k], &n[k]);
        remove(path[k]);
    }
    rmdir(dir);
    if (bad || !v[0] || !v[1] || n[0] != n[1]) {
        fprintf(stderr, "runs failed or differ in length: %zu and %zu\n", n[0], n[1]);
        return 1;
    }
    for (i = 0; i < n[0]; i++) {
        int both = v[0][i] != v[0][i] && v[1][i] != v[1][i];
        nans += (size_t)both;
        if (!both && memcmp(&v[0][i], &v[1][i], 4) && bad++ < 8)
            fprintf(stderr, "float %zu: %.9g together, %.9g alone\n", i, v[0][i], v[1][i]);
    }
    printf("%zu floats handed over (%zu NaN), %zu differ\n", n[0], nans, bad);
    return bad || n[0] < 1000000;                      /* and it did draw */
}
