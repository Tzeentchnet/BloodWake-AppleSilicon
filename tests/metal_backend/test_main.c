#include <stddef.h>
#include <stdint.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "bw_metal_backend.h"
#include "bw_backend_sync.h"
#include "bw_gpu_audit.h"
#include "bw_metal_pipeline_artifact.h"
#include "d3d/d3d8_swizzle.h"
#include "../../src/bw_edition.h"

#define WIDTH 16u
#define HEIGHT 12u
#define PITCH 80u
#define AA_WIDTH (WIDTH * 2u)
#define AA_PITCH (AA_WIDTH * 4u + 16u)
#define COLOR_AT 0x10000u
#define POS_AT 0x20000u
#define DIFF_AT 0x21000u
#define UV_AT 0x22000u
#define TEX_AT 0x30000u
#define ZETA_AT 0x38000u
#define ZETA2_AT 0x39000u
#define ZETA3_AT 0x3A000u
#define MEM_BYTES 0x40000u

static _Alignas(16) uint8_t s_mem[MEM_BYTES];
static uint8_t *s_guest_base = s_mem;
static void *s_runtime_base, *s_runtime_contig;
static size_t s_runtime_low_size, s_runtime_contig_size;
static uint32_t s_runtime_contig_va;
static uint32_t s_contig_high;
static uint32_t s_ab_frame;
static uint32_t s_fence_va;
static int s_fence_register_enabled;
static volatile uint32_t s_fence_register;
static atomic_uint_fast64_t s_host_now_ns, s_host_now_step;
static int s_failed;
static bw_edition_t s_edition = BW_ED_ORIGINAL;
static int s_audit_enabled;
static char s_water_capture_prefix[PATH_MAX];
static char s_water_capture_trigger[PATH_MAX];
static uint64_t s_ocean_audit_hashes[64];
static int s_ocean_audit_mismatches[64];
static unsigned s_ocean_audit_count;

ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_guest_base; }
void *xbox_GetMemoryBase(void) { return s_runtime_base; }
size_t xbox_GetMappedSize(void) { return s_runtime_low_size; }
int bw_xbox_contiguous_memory_region(void **host, uint32_t *guest_va, size_t *bytes)
{
    if (!s_runtime_contig)
        return 0;
    *host = s_runtime_contig;
    *guest_va = s_runtime_contig_va;
    *bytes = s_runtime_contig_size;
    return 1;
}

enum {
    EVENT_SYNC = 1,
    EVENT_PRESENT,
    EVENT_FLIP,
    EVENT_DESCRIPTOR,
    EVENT_PUBLISH,
};
static int s_events[32], s_event_count, s_capture_present;
static uint32_t s_present_va, s_present_pitch, s_present_pixel, s_present_aa;
static uint32_t s_present_probe_pixel, s_framebuffer_probe_pixel;
static unsigned s_probe_x, s_probe_y;
static int s_capture_probe;
static int s_present_count;
static BwMetalFramebuffer s_framebuffer_info;
static unsigned s_framebuffer_info_count;
static uint32_t s_framebuffer_info_pixel;
static int s_framebuffer_info_accept = 1;

static void event(int value)
{
    if (s_event_count < (int)(sizeof s_events / sizeof s_events[0]))
        s_events[s_event_count++] = value;
}

static int capture_framebuffer_info(const BwMetalFramebuffer *framebuffer)
{
    s_framebuffer_info = *framebuffer;
    s_framebuffer_info_count++;
    memcpy(&s_framebuffer_info_pixel, (void *)((uintptr_t)s_guest_base + framebuffer->guest_va),
           sizeof s_framebuffer_info_pixel);
    if (s_capture_probe) {
        if (framebuffer->width <= s_probe_x || framebuffer->height <= s_probe_y) {
            fprintf(stderr, "Framebuffer probe is outside the descriptor\n");
            s_failed = 1;
            s_capture_probe = 0;
        } else {
            memcpy(&s_framebuffer_probe_pixel,
                   (void *)((uintptr_t)s_guest_base + framebuffer->guest_va +
                            (size_t)s_probe_y * framebuffer->pitch + s_probe_x * 4u),
                   sizeof s_framebuffer_probe_pixel);
        }
    }
    event(EVENT_DESCRIPTOR);
    return s_framebuffer_info_accept;
}

uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return s_contig_high; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { s_present_aa = sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return s_fence_va; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch)
{
    if (s_capture_present) {
        event(EVENT_PRESENT);
        s_present_count++;
        s_present_va = va;
        s_present_pitch = pitch;
        memcpy(&s_present_pixel, (void *)((uintptr_t)s_guest_base + va), sizeof s_present_pixel);
        if (s_capture_probe)
            memcpy(&s_present_probe_pixel,
                   (void *)((uintptr_t)s_guest_base + va +
                            (size_t)s_probe_y * pitch + s_probe_x * 4u),
                   sizeof s_present_probe_pixel);
    }
}
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void)
{
    uint64_t now = atomic_load_explicit(
        &s_host_now_ns, memory_order_relaxed);
    uint64_t step = atomic_load_explicit(
        &s_host_now_step, memory_order_relaxed);
    if (now && step)
        now = atomic_fetch_add_explicit(
            &s_host_now_ns, step, memory_order_relaxed);
    return now;
}
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset)
{
    return s_fence_register_enabled && offset == 0x400B10u ? &s_fence_register : NULL;
}
int bw_ab_off(const char *fix) { (void)fix; return 0; }
void bw_ab_frame(uint32_t frame) { s_ab_frame = frame; }
int bw_audit_on(void) { return s_audit_enabled; }
int bw_gamma_lut(uint8_t lut[768]) { (void)lut; return 0; }
void bw_set_host_flip_pace(unsigned hz);
void nv2a_pb_exec_walk_begin(void);
int nv2a_pb_exec_flip_poll(void);
unsigned char g_bw_fix_on[BW_FIX_COUNT];
bw_edition_t bw_edition(void) { return s_edition; }
void bw_audit_method(uint32_t subch, uint32_t method, uint32_t param)
{ (void)subch; (void)method; (void)param; }
void bw_audit_draw(const BwAuditDraw *draw) { (void)draw; }
void bw_audit_ocean_fingerprint(uint64_t fingerprint, int scope_mismatch)
{
    if (s_ocean_audit_count >= sizeof s_ocean_audit_hashes / sizeof s_ocean_audit_hashes[0]) {
        s_failed = 1;
        return;
    }
    s_ocean_audit_hashes[s_ocean_audit_count] = fingerprint;
    s_ocean_audit_mismatches[s_ocean_audit_count] = scope_mismatch;
    s_ocean_audit_count++;
}
void bw_audit_clear(uint32_t flags, uint32_t width, uint32_t height, const uint32_t *rect)
{ (void)flags; (void)width; (void)height; (void)rect; }
void bw_audit_flip(uint32_t offset, uint32_t format) { (void)offset; (void)format; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_report(void);
extern void nv2a_pb_set_semaphore_target(uint32_t guest_va);
extern int bw_metal_test_read_depth(uint32_t va, uint32_t x, uint32_t y,
                                    float *z, uint8_t *stencil);
extern int bw_metal_test_read_depth_surface(uint32_t va, float *z, uint8_t *stencil,
                                            size_t count);
extern void bw_metal_test_draw_extended(const Nv2aSurface *surface, const BwXBatch *batch);
extern size_t bw_metal_test_color_surface_count(void);
extern uint64_t bw_metal_test_command_submission_count(void);
extern uint64_t bw_metal_test_draw_encoder_creation_count(void);
extern uint64_t bw_metal_test_vertex_upload_allocation_count(void);
extern uint64_t bw_metal_test_texture_upload_count(void);
extern uint64_t bw_metal_test_surface_seed_count(void);
extern void bw_metal_test_feedback_counts(uint64_t *checks, uint64_t *gpu_private,
                                          uint64_t *fallbacks,
                                          uint64_t *publications,
                                          uint64_t *preparations, uint64_t *bytes);
extern void bw_metal_test_set_async_display(int enabled, int defer_retirement);
extern void bw_metal_test_fail_next_submission(void);
extern void bw_metal_test_async_counts(size_t *depth, unsigned *high_water,
                                       uint64_t *saturation_waits,
                                       uint64_t *publications,
                                       uint64_t *display_frames);
extern int bw_metal_test_publish_snapshot(uint32_t color_va, uint32_t pitch);
extern int bw_metal_test_drain_submissions(void);
extern int bw_metal_test_prepare_surface(const Nv2aSurface *surface);
extern int bw_metal_test_prepare_present_surface(const Nv2aSurface *surface,
                                                 uint32_t format);
extern int bw_metal_test_current_surface(uint32_t *width, uint32_t *height,
                                         int *private_storage);
extern int bw_metal_test_current_depth(uint32_t va, uint32_t *width, uint32_t *height,
                                       int *private_storage);
extern int bw_metal_test_water_reflect_depth(uint32_t *width, uint32_t *height,
                                             uint32_t *scale_epoch);
extern void bw_metal_test_set_present_size(uint32_t width, uint32_t height);
extern int bw_metal_test_write_surface_pixel(uint32_t x, uint32_t y, uint32_t argb);
extern unsigned bw_metal_test_sampler_anisotropy(int min_linear, unsigned mip_mode);
extern void bw_metal_test_apply_pending_render_settings(void);
extern unsigned bw_metal_test_active_water_preset(void);
extern void bw_metal_test_fail_water_pipeline(unsigned pass);
extern void bw_metal_test_realistic_water_counts(uint64_t *enhanced, uint64_t *fallback);
extern void bw_metal_test_water_reflect_counts(uint64_t *copies, uint64_t *primes,
                                               uint64_t *filtered);
extern void bw_metal_test_water_reflect_fail(int fail);
extern void bw_metal_test_water_benchmark(int *complete, size_t *retail_samples,
                                          size_t *realistic_samples);
extern void bw_metal_test_water_capture(int *complete, unsigned *images,
                                        unsigned *supported_frames);
extern void bw_ocean_marker_test_counts(unsigned long *received, unsigned long *scopes,
                                        unsigned long *rejected);
extern void bw_water_marker_test_semantics(unsigned long pass_scopes[3],
                                           unsigned long view_begins[4],
                                           unsigned long view_ends[4]);
extern uint64_t bw_ocean_fingerprint_test_hash(const BwXBatch *batch,
                                               const uint32_t (*program)[4],
                                               uint32_t ninstr);
extern void bw_ocean_fingerprint_test_scope_reset(void);
extern void bw_ocean_fingerprint_test_collect(const BwXBatch *batch,
                                              const uint32_t (*program)[4],
                                              uint32_t ninstr);

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); \
        s_failed = 1; \
    } \
} while (0)

static void method(uint32_t method_number, uint32_t value)
{
    nv2a_pb_exec_method(0, method_number, value);
}

static void anisotropy_test(unsigned expected)
{
    CHECK(bw_metal_backend_anisotropy() == expected);
    CHECK(bw_metal_test_sampler_anisotropy(0, 0) == 1);
    CHECK(bw_metal_test_sampler_anisotropy(0, 2) == 1);
    CHECK(bw_metal_test_sampler_anisotropy(1, 0) == 1);
    CHECK(bw_metal_test_sampler_anisotropy(1, 1) == expected);
    CHECK(bw_metal_test_sampler_anisotropy(1, 2) == expected);
    CHECK(bw_metal_backend_set_anisotropy(4));
    CHECK(bw_metal_backend_anisotropy() == 4);
    CHECK(bw_metal_test_sampler_anisotropy(1, 2) == expected);
    bw_metal_test_apply_pending_render_settings();
    CHECK(bw_metal_test_sampler_anisotropy(1, 2) == 4);
    CHECK(!bw_metal_backend_set_anisotropy(3));
    CHECK(bw_metal_backend_anisotropy() == 4);
}

static void water_preset_test(void)
{
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_REALISTIC);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_REALISTIC);
    CHECK(bw_metal_backend_set_water_preset(BW_METAL_WATER_RETAIL));
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_REALISTIC);
    bw_metal_test_apply_pending_render_settings();
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(bw_metal_backend_set_water_preset(BW_METAL_WATER_REALISTIC));
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_REALISTIC);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_RETAIL);
    bw_metal_test_apply_pending_render_settings();
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_REALISTIC);
    CHECK(!bw_metal_backend_set_water_preset((BwMetalWaterPreset)2));
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_REALISTIC);
}

static void water_preset_original_test(void)
{
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(!bw_metal_backend_set_water_preset(BW_METAL_WATER_REALISTIC));
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
}

static void water_benchmark_validation_test(void)
{
    struct {
        const char *value;
        bw_edition_t edition;
        int diagnostic, audit, realistic;
        const char *error;
    } cases[] = {
        {"yes", BW_ED_REMASTERED, 1, 1, 0, "must be 1"},
        {"1", BW_ED_ORIGINAL, 1, 1, 0, "requires Remastered"},
        {"1", BW_ED_REMASTERED, 0, 1, 0, "private diagnostic runner"},
        {"1", BW_ED_REMASTERED, 1, 0, 0, "requires BW_GPU_AUDIT=1"},
        {"1", BW_ED_REMASTERED, 1, 1, 1, "retail starting preset"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        s_edition = cases[i].edition;
        setenv("BW_METAL_WATER_BENCHMARK", cases[i].value, 1);
        if (cases[i].diagnostic)
            setenv("BW_NATIVE_DIAGNOSTIC", "1", 1);
        else
            unsetenv("BW_NATIVE_DIAGNOSTIC");
        if (cases[i].audit)
            setenv("BW_GPU_AUDIT", "1", 1);
        else
            unsetenv("BW_GPU_AUDIT");
        if (cases[i].realistic)
            setenv("BW_METAL_WATER", "realistic", 1);
        else
            unsetenv("BW_METAL_WATER");
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(), cases[i].error));
        bw_metal_backend_stop();
    }
    unsetenv("BW_METAL_WATER_BENCHMARK");
    unsetenv("BW_NATIVE_DIAGNOSTIC");
    unsetenv("BW_GPU_AUDIT");
    unsetenv("BW_METAL_WATER");
}

static void water_capture_validation_test(void)
{
    const char *absolute = "/tmp/bw-metal-water-capture-validation.trigger";
    struct {
        const char *value;
        bw_edition_t edition;
        int diagnostic, audit, benchmark, dump_paths;
        const char *error;
    } cases[] = {
        {"relative", BW_ED_REMASTERED, 1, 1, 0, 1, "bounded absolute path"},
        {absolute, BW_ED_ORIGINAL, 1, 1, 0, 1, "requires Remastered"},
        {absolute, BW_ED_REMASTERED, 0, 1, 0, 1, "private diagnostic runner"},
        {absolute, BW_ED_REMASTERED, 1, 0, 0, 1, "requires BW_GPU_AUDIT=1"},
        {absolute, BW_ED_REMASTERED, 1, 1, 1, 1, "cannot run with"},
        {absolute, BW_ED_REMASTERED, 1, 1, 0, 0, "matching framebuffer dump paths"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        s_edition = cases[i].edition;
        setenv("BW_METAL_WATER_CAPTURE_TRIGGER", cases[i].value, 1);
        if (cases[i].diagnostic)
            setenv("BW_NATIVE_DIAGNOSTIC", "1", 1);
        else
            unsetenv("BW_NATIVE_DIAGNOSTIC");
        if (cases[i].audit)
            setenv("BW_GPU_AUDIT", "1", 1);
        else
            unsetenv("BW_GPU_AUDIT");
        if (cases[i].benchmark)
            setenv("BW_METAL_WATER_BENCHMARK", "1", 1);
        else
            unsetenv("BW_METAL_WATER_BENCHMARK");
        if (cases[i].dump_paths) {
            setenv("RECOMP_FB_DUMP", "/tmp/bw-metal-water-capture-", 1);
            setenv("RECOMP_FB_DUMP_FLIPS", cases[i].value, 1);
        } else {
            unsetenv("RECOMP_FB_DUMP");
            unsetenv("RECOMP_FB_DUMP_FLIPS");
        }
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(), cases[i].error));
        bw_metal_backend_stop();
    }
    unsetenv("BW_METAL_WATER_CAPTURE_TRIGGER");
    unsetenv("BW_METAL_WATER_BENCHMARK");
    unsetenv("BW_NATIVE_DIAGNOSTIC");
    unsetenv("BW_GPU_AUDIT");
    unsetenv("RECOMP_FB_DUMP");
    unsetenv("RECOMP_FB_DUMP_FLIPS");
}

static void method_float(uint32_t method_number, float value)
{
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    method(method_number, bits);
}

static void put32(uint32_t address, uint32_t value)
{
    memcpy((void *)((uintptr_t)s_guest_base + address), &value, sizeof value);
}

static void semaphore_release_test(void)
{
    const uint32_t target = 0x1000u, initial = 0xA1B2C3D4u, marker = 0xABCDEF03u;
    uint32_t actual;

    put32(target, initial);
    nv2a_pb_set_semaphore_target(0);
    nv2a_pb_exec_method(0, 0x1D70u, 0x11111111u);
    memcpy(&actual, s_mem + target, sizeof actual);
    CHECK(actual == initial);

    nv2a_pb_set_semaphore_target(target);
    nv2a_pb_exec_method(1, 0x1D70u, 0x22222222u);
    memcpy(&actual, s_mem + target, sizeof actual);
    CHECK(actual == initial);
    nv2a_pb_exec_method(0, 0x1D70u, 0x12345678u);
    memcpy(&actual, s_mem + target, sizeof actual);
    CHECK(actual == 0x12345678u);

    nv2a_pb_set_semaphore_target(0);
    nv2a_pb_exec_method(0, 0x1D70u, 0x33333333u);
    memcpy(&actual, s_mem + target, sizeof actual);
    CHECK(actual == 0x12345678u);

    s_fence_register_enabled = 1;
    s_fence_va = 0x3000u;
    put32(s_fence_va, 0x1Au);
    nv2a_pb_exec_method(5, 0x0310u, marker);
    CHECK(s_fence_register == ((marker & ~0x7Cu) | (0x1Au << 2)));
    nv2a_pb_set_semaphore_target(target);
    nv2a_pb_exec_method(5, 0x0310u, marker);
    CHECK(s_fence_register == marker);
    nv2a_pb_set_semaphore_target(0);
}

static atomic_int s_sem_ready, s_sem_stop;

static void *publish_semaphore_targets(void *unused)
{
    (void)unused;
    nv2a_pb_set_semaphore_target(0x1000u);
    atomic_store(&s_sem_ready, 1);
    while (!atomic_load(&s_sem_stop)) {
        nv2a_pb_set_semaphore_target(0);
        nv2a_pb_set_semaphore_target(0x1000u);
        nv2a_pb_set_semaphore_target(0x2000u);
    }
    return NULL;
}

static void semaphore_concurrent_test(void)
{
    const uint32_t marker = 0xABCDEF03u, release = 0x12345678u;
    const uint32_t mirrored = (marker & ~0x7Cu) | (0x1Au << 2);
    pthread_t publisher;
    uint32_t first, second;

    s_fence_register_enabled = 1;
    s_fence_va = 0x3000u;
    put32(s_fence_va, 0x1Au);
    if (pthread_create(&publisher, NULL, publish_semaphore_targets, NULL) != 0) {
        CHECK(0 && "cannot start semaphore target publisher");
        return;
    }
    while (!atomic_load(&s_sem_ready))
        sched_yield();
    for (unsigned i = 0; i < 50000; i++) {
        nv2a_pb_exec_method(0, 0x1D70u, release);
        nv2a_pb_exec_method(5, 0x0310u, marker);
        if (s_fence_register != marker && s_fence_register != mirrored) {
            CHECK(0 && "semaphore marker used an inconsistent target");
            break;
        }
    }
    atomic_store(&s_sem_stop, 1);
    pthread_join(publisher, NULL);
    nv2a_pb_set_semaphore_target(0);
    memcpy(&first, s_mem + 0x1000u, sizeof first);
    memcpy(&second, s_mem + 0x2000u, sizeof second);
    CHECK((first == release || second == release) &&
          (first == 0 || first == release) && (second == 0 || second == release));
}

static void put_float(uint32_t address, float value)
{
    memcpy((void *)((uintptr_t)s_guest_base + address), &value, sizeof value);
}

static uint32_t surface_pixel(uint32_t address, uint32_t pitch, unsigned x, unsigned y)
{
    uint32_t value;
    memcpy(&value, s_mem + address + y * pitch + x * 4u, sizeof value);
    return value;
}

static uint32_t pixel(unsigned x, unsigned y)
{
    return surface_pixel(COLOR_AT, PITCH, x, y);
}

static uint32_t aa_pixel(unsigned x, unsigned y)
{
    uint32_t value;
    memcpy(&value, s_mem + COLOR_AT + y * AA_PITCH + x * 4u, sizeof value);
    return value;
}

static void setup_xrgb_aa_surface(void)
{
    method(0x0208, 0x1124);
    method(0x020C, (AA_PITCH << 16) | AA_PITCH);
    method(0x0210, COLOR_AT);
}

static void setup_xrgb_single_surface(uint32_t address)
{
    method(0x0208, 0x0104);
    method(0x020C, PITCH);
    method(0x0210, address);
}

static void setup_surface(int fixed_function)
{
    static const float identity[16] = {
        1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1
    };
    method(0x0208, 0x0008);
    method(0x0200, WIDTH << 16);
    method(0x0204, HEIGHT << 16);
    method(0x020C, PITCH);
    method(0x0210, COLOR_AT);
    if (fixed_function)
        for (unsigned i = 0; i < 16; i++)
            method_float(0x0680 + 4u * i, identity[i]);
    method(0x1E94, 0);
    method_float(0x0394, 0.0f);
    method_float(0x0398, 1.0f);
    method(0x1720, POS_AT);
    method(0x1760, 2 | (3 << 4) | (12 << 8));
    method(0x172C, DIFF_AT);
    method(0x176C, 0 | (4 << 4) | (4 << 8));
}

static void vertex(unsigned n, float x, float y, uint32_t color, float u, float v)
{
    put_float(POS_AT + n * 12u, x);
    put_float(POS_AT + n * 12u + 4u, y);
    put_float(POS_AT + n * 12u + 8u, 0.5f);
    put32(DIFF_AT + n * 4u, color);
    put_float(UV_AT + n * 8u, u);
    put_float(UV_AT + n * 8u + 4u, v);
}

static void draw(unsigned count)
{
    method(0x17FC, 5);
    method(0x1810, (count - 1u) << 24);
    method(0x17FC, 0);
}

static void clear(uint32_t color)
{
    method(0x1D90, color);
    method(0x1D94, 0xF0);
}

static void flip(void)
{
    method(0x0130, 0);
}

static void triangle(uint32_t color)
{
    vertex(0, 2, 2, color, 0, 0);
    vertex(1, 14, 2, color, 0, 0);
    vertex(2, 2, 10, color, 0, 0);
}

static void triangle_z(uint32_t color, float z)
{
    triangle(color);
    for (unsigned i = 0; i < 3; i++)
        put_float(POS_AT + i * 12u + 8u, z);
}

static void setup_texture(uint32_t address, uint32_t filter)
{
    method(0x1B00, address);
    method(0x1B04, 0x00101200);
    method(0x1B08, 0x303);
    method(0x1B10, 8u << 16);
    method(0x1B14, filter);
    method(0x1B1C, (2u << 16) | 2u);
    method(0x1744, UV_AT);
    method(0x1784, 2 | (2 << 4) | (8 << 8));
}

static void quad(void)
{
    const uint32_t white = 0xFFFFFFFFu;
    vertex(0, 2, 2, white, -1, -1);
    vertex(1, 14, 2, white, 3, -1);
    vertex(2, 2, 10, white, -1, 3);
    vertex(3, 14, 2, white, 3, -1);
    vertex(4, 14, 10, white, 3, 3);
    vertex(5, 2, 10, white, -1, 3);
}

static void expect_no_error(void)
{
    const char *error = bw_metal_backend_error();
    if (error) {
        fprintf(stderr, "Unexpected Metal error: %s\n", error);
        s_failed = 1;
    }
}

static void expect_error(const char *text, const uint8_t *before)
{
    const char *error = bw_metal_backend_error();
    if (!error || !strstr(error, text)) {
        fprintf(stderr, "Expected Metal error containing '%s'; got '%s'\n",
                text, error ? error : "(none)");
        s_failed = 1;
    }
    flip();
    CHECK(memcmp(before, s_mem + COLOR_AT, PITCH * HEIGHT) == 0);
}

static void visual_test(void)
{
    clear(0x7F102030u);
    triangle(0xC0CE3721u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0x7F102030u);
    CHECK(pixel(4, 3) == 0xC0CE3721u);
    CHECK(pixel(13, 9) == 0x7F102030u);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = WIDTH * 4; x < PITCH; x++)
            CHECK(s_mem[COLOR_AT + y * PITCH + x] == 0xA5);

    put32(TEX_AT, 0xFFFF0000u);
    put32(TEX_AT + 4, 0xFF00FF00u);
    put32(TEX_AT + 8, 0xFF0000FFu);
    put32(TEX_AT + 12, 0xFFFFFFFFu);
    setup_texture(TEX_AT, 0x01010000u);
    quad();
    clear(0xFF010203u);
    draw(6);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF010203u);
    CHECK(pixel(4, 3) == 0xFFFF0000u);
    CHECK(pixel(11, 3) == 0xFF00FF00u);
    CHECK(pixel(4, 8) == 0xFF0000FFu);
    CHECK(pixel(11, 8) == 0xFFFFFFFFu);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = WIDTH * 4; x < PITCH; x++)
            CHECK(s_mem[COLOR_AT + y * PITCH + x] == 0xA5);
}

static void seed_order_test(void)
{
    put32(COLOR_AT, 0xFF124689u);
    triangle(0xFFEE1100u);
    draw(3);
    triangle(0xFF11CC44u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF124689u);
    CHECK(pixel(4, 3) == 0xFF11CC44u);
    CHECK(pixel(13, 9) == 0xA5A5A5A5u);
}

static void command_batching_test(void)
{
    const uint32_t next_at = COLOR_AT + 0x2000u;
    uint64_t submissions = bw_metal_test_command_submission_count();
    uint64_t encoders = bw_metal_test_draw_encoder_creation_count();
    uint64_t uploads = bw_metal_test_vertex_upload_allocation_count();
    clear(0xFF102030u);
    triangle(0xFFEE1100u);
    draw(3);
    triangle(0xFF11CC44u);
    draw(3);
    CHECK(bw_metal_test_command_submission_count() == submissions);
    CHECK(bw_metal_test_draw_encoder_creation_count() == encoders + 1u);
    CHECK(bw_metal_test_vertex_upload_allocation_count() == uploads + 1u);
    flip();
    expect_no_error();
    CHECK(bw_metal_test_command_submission_count() == submissions + 1u);
    CHECK(pixel(4, 3) == 0xFF11CC44u);

    submissions = bw_metal_test_command_submission_count();
    setup_xrgb_single_surface(next_at);
    clear(0xFF214365u);
    setup_surface(1);
    clear(0xFFABCDEFu);
    CHECK(bw_metal_test_command_submission_count() == submissions);
    flip();
    expect_no_error();
    CHECK(bw_metal_test_command_submission_count() == submissions + 1u);
    CHECK(pixel(0, 0) == 0xFFABCDEFu);

    submissions = bw_metal_test_command_submission_count();
    for (unsigned i = 0; i < 9; i++) {
        setup_xrgb_single_surface((i & 1u) ? COLOR_AT : next_at);
        clear(0xFF102030u + i);
    }
    CHECK(bw_metal_test_command_submission_count() == submissions + 1u);
    flip();
    expect_no_error();
    CHECK(bw_metal_test_command_submission_count() == submissions + 2u);
}

static void async_submission_ownership_test(void)
{
    uint64_t uploads = bw_metal_test_vertex_upload_allocation_count();
    size_t depth = 0;
    unsigned high_water = 0;
    uint64_t waits = 0, publications = 0, display_frames = 0;
    const uint32_t colors[] = {
        0xFF204060u, 0xFF406080u, 0xFF6080A0u, 0xFF80A0C0u,
    };

    bw_metal_test_set_async_display(1, 1);
    for (unsigned i = 0; i < 3; i++) {
        triangle(colors[i]);
        draw(3);
        flip();
        expect_no_error();
    }
    bw_metal_test_async_counts(&depth, &high_water, &waits,
                               &publications, &display_frames);
    CHECK(depth == 3u && high_water == 3u && waits == 0u);
    CHECK(display_frames == 3u && publications == 0u);
    CHECK(bw_metal_test_vertex_upload_allocation_count() == uploads + 3u);
    CHECK(pixel(4, 3) == 0xA5A5A5A5u);

    triangle(colors[3]);
    draw(3);
    flip();
    expect_no_error();
    bw_metal_test_async_counts(&depth, &high_water, &waits,
                               &publications, &display_frames);
    CHECK(depth == 3u && high_water == 3u && waits == 1u);
    CHECK(display_frames == 4u && publications == 0u);
    CHECK(bw_metal_test_vertex_upload_allocation_count() == uploads + 3u);

    CHECK(bw_metal_test_publish_snapshot(COLOR_AT, PITCH));
    expect_no_error();
    CHECK(pixel(4, 3) == colors[3]);
    bw_metal_test_async_counts(&depth, &high_water, &waits,
                               &publications, &display_frames);
    CHECK(depth == 0u && publications == 1u);
    bw_metal_test_set_async_display(0, 0);
    CHECK(bw_metal_test_drain_submissions());
}

static void async_cpu_write_merge_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const uint32_t gpu_color = 0xFF214365u;
    const uint32_t cpu_color = 0xFFABCDEFu;
    const uint32_t draw_color = 0xFF6080A0u;

    bw_metal_test_set_async_display(1, 0);
    clear(gpu_color);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xA5A5A5A5u);

    put32(COLOR_AT, cpu_color);
    CHECK(bw_metal_test_prepare_surface(&surface));
    expect_no_error();
    CHECK(pixel(0, 0) == cpu_color);
    CHECK(pixel(1, 0) == gpu_color);

    triangle(draw_color);
    draw(3);
    flip();
    CHECK(bw_metal_test_publish_snapshot(COLOR_AT, PITCH));
    expect_no_error();
    CHECK(pixel(0, 0) == cpu_color);
    CHECK(pixel(4, 3) == draw_color);
    bw_metal_test_set_async_display(0, 0);
    CHECK(bw_metal_test_drain_submissions());
}

static void async_command_failure_test(void)
{
    bw_metal_test_set_async_display(1, 0);
    bw_metal_test_fail_next_submission();
    triangle(0xFF204060u);
    draw(3);
    flip();
    CHECK(!bw_metal_test_drain_submissions());
    const char *error = bw_metal_backend_error();
    CHECK(error && strstr(error, "synthetic test failure"));
}

static void vertex4(unsigned n, float x, float y, float w, uint32_t color)
{
    put_float(POS_AT + n * 16u, x * w);
    put_float(POS_AT + n * 16u + 4u, y * w);
    put_float(POS_AT + n * 16u + 8u, 0.5f * w);
    put_float(POS_AT + n * 16u + 12u, w);
    put32(DIFF_AT + n * 4u, color);
}

static int color_near(uint32_t actual, uint32_t expected, int tolerance)
{
    for (unsigned shift = 0; shift < 32; shift += 8) {
        int delta = (int)((actual >> shift) & 255u) - (int)((expected >> shift) & 255u);
        if (delta < -tolerance || delta > tolerance)
            return 0;
    }
    return 1;
}

static void check_pixel_near(uint32_t expected, int tolerance, const char *label,
                             uint32_t value)
{
    uint32_t actual = pixel(4, 3);
    if (!color_near(actual, expected, tolerance)) {
        fprintf(stderr, "%s 0x%08x: expected %08x, got %08x\n",
                label, value, expected, actual);
        s_failed = 1;
    }
}

static void blend_state(uint32_t src, uint32_t dst, uint32_t equation, uint32_t constant)
{
    method(0x0304, 1);
    method(0x0344, src);
    method(0x0348, dst);
    method(0x034C, constant);
    method(0x0350, equation);
}

static float reference_factor(uint32_t factor, unsigned channel,
                              const float src[4], const float dst[4], const float constant[4])
{
    switch (factor) {
    case 0: return 0;
    case 1: return 1;
    case 0x300: return src[channel];
    case 0x301: return 1 - src[channel];
    case 0x302: return src[3];
    case 0x303: return 1 - src[3];
    case 0x304: return dst[3];
    case 0x305: return 1 - dst[3];
    case 0x306: return dst[channel];
    case 0x307: return 1 - dst[channel];
    case 0x308: return channel == 3 ? 1 : fminf(src[3], 1 - dst[3]);
    case 0x8001: return constant[channel];
    case 0x8002: return 1 - constant[channel];
    case 0x8003: return constant[3];
    case 0x8004: return 1 - constant[3];
    default: abort();
    }
}

static uint32_t reference_blend(uint32_t source, uint32_t destination, uint32_t constant,
                                uint32_t src_factor, uint32_t dst_factor, uint32_t equation)
{
    const unsigned shifts[4] = {16, 8, 0, 24};
    float src[4], dst[4], color[4];
    uint32_t result = 0;
    for (unsigned i = 0; i < 4; i++) {
        src[i] = ((source >> shifts[i]) & 255u) / 255.0f;
        dst[i] = ((destination >> shifts[i]) & 255u) / 255.0f;
        color[i] = ((constant >> shifts[i]) & 255u) / 255.0f;
    }
    for (unsigned i = 0; i < 4; i++) {
        float s = src[i] * reference_factor(src_factor, i, src, dst, color);
        float d = dst[i] * reference_factor(dst_factor, i, src, dst, color);
        float value;
        switch (equation) {
        case 0:
        case 0x8006: value = s + d; break;
        case 0x8007: value = fminf(src[i], dst[i]); break;
        case 0x8008: value = fmaxf(src[i], dst[i]); break;
        case 0x800A: value = s - d; break;
        case 0x800B: value = d - s; break;
        default: abort();
        }
        value = fmaxf(0, fminf(1, value));
        result |= (uint32_t)lroundf(value * 255) << shifts[i];
    }
    return result;
}

static void blend_test(void)
{
    static const uint32_t factors[] = {
        0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305, 0x306, 0x307,
        0x308, 0x8001, 0x8002, 0x8003, 0x8004
    };
    static const uint32_t equations[] = {0, 0x8006, 0x8007, 0x8008, 0x800A, 0x800B};
    const uint32_t source = 0x8064C832u, destination = 0xB0402080u, constant = 0x604080C0u;
    for (unsigned i = 0; i < sizeof factors / sizeof factors[0]; i++) {
        blend_state(factors[i], 0, 0x8006, constant);
        clear(destination);
        triangle(source);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(reference_blend(source, destination, constant, factors[i], 0, 0x8006),
                         1, "source blend factor", factors[i]);
        if (factors[i] == 0x308)
            continue;
        blend_state(0, factors[i], 0x8006, constant);
        clear(destination);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(reference_blend(source, destination, constant, 0, factors[i], 0x8006),
                         1, "destination blend factor", factors[i]);
    }
    for (unsigned i = 0; i < sizeof equations / sizeof equations[0]; i++) {
        blend_state(0x302, 0x303, equations[i], constant);
        clear(destination);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(reference_blend(source, destination, constant, 0x302, 0x303, equations[i]),
                         1, "blend equation", equations[i]);
    }
    blend_state(0x8001, 0x8004, 0x8006, constant);
    clear(destination);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(reference_blend(source, destination, constant, 0x8001, 0x8004, 0x8006),
                     1, "mixed constant factors", constant);
    method(0x0304, 0);
    method(0x0344, 0xFFFF);
    method(0x0350, 0xFFFF);
    clear(destination);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(source, 0, "disabled blend state", 0);
}

static void color_mask_test(void)
{
    const uint32_t source = 0x12345678u, destination = 0xA1B2C3D4u;
    const uint32_t nv_bits[] = {0x00010000u, 0x00000100u, 0x00000001u, 0x01000000u};
    const unsigned shifts[] = {16, 8, 0, 24};
    for (unsigned mask = 0; mask < 16; mask++) {
        uint32_t nv_mask = 0, expected = destination;
        for (unsigned i = 0; i < 4; i++) {
            if (mask & (1u << i)) {
                nv_mask |= nv_bits[i];
                expected = (expected & ~(255u << shifts[i])) | (source & (255u << shifts[i]));
            }
        }
        method(0x0358, nv_mask);
        clear(destination);
        triangle(source);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(expected, 0, "colour mask", nv_mask);
    }
    method(0x0358, 0x00010001u);
    blend_state(0x302, 0x303, 0x8006, 0);
    clear(destination);
    triangle(source);
    draw(3);
    flip();
    expect_no_error();
    uint32_t blended = reference_blend(source, destination, 0, 0x302, 0x303, 0x8006);
    check_pixel_near((destination & 0xFF00FF00u) | (blended & 0x00FF00FFu),
                     1, "blended colour mask", 0x00010001u);
}

static void extended_basic_test(void);
static void setup_dxt1_texture(uint32_t color0, uint32_t color1,
                               uint32_t selectors);
static void setup_combiner(const Nv2aCombiner *rc);
static Nv2aCombiner synthetic_combiner(void);

static void pipeline_cache_test(void)
{
    const uint32_t factors[] = {0, 1, 0x300, 0x301, 0x302, 0x303, 0x304, 0x305, 0x306};
    const uint32_t nv_bits[] = {0x00010000u, 0x00000100u, 0x00000001u, 0x01000000u};
    const uint32_t source = 0x8064C832u, destination = 0xB0402080u;
    triangle(source);
    for (unsigned i = 0; i < 129; i++) {
        unsigned mask = (i + 15u) % 16u;
        uint32_t nv_mask = 0;
        for (unsigned j = 0; j < 4; j++)
            if (mask & (1u << j))
                nv_mask |= nv_bits[j];
        method(0x0358, nv_mask);
        blend_state(factors[i / 16u], 1, 0x8006, 0);
        clear(destination);
        draw(3);
    }
    method(0x0358, 0x01010101u);
    blend_state(0, 1, 0x8006, 0);
    clear(destination);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(destination, 0, "pipeline cache eviction", 0);
}

static void pipeline_diagnostic_disabled_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(!snapshot.enabled);
    CHECK(snapshot.event_count == 0);
    CHECK(snapshot.cache_hits == 0);
    CHECK(snapshot.cache_misses == 0);
    CHECK(snapshot.library_load_attempts == 0);
    CHECK(snapshot.library_fallbacks == 0);
    CHECK(snapshot.library_attempts == 0);
    CHECK(snapshot.specialization_attempts == 0);
    CHECK(snapshot.pipeline_attempts == 0);
}

static void pipeline_diagnostic_lifecycle_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    extended_basic_test();
    method(0x0358, 0x00010101u);
    triangle(0xFF807060u);
    draw(3);
    flip();
    expect_no_error();
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.library_load_timed == snapshot.library_load_attempts);
    CHECK(snapshot.library_timed == snapshot.library_attempts);
    CHECK(snapshot.library_artifact_loaded
              ? snapshot.library_attempts == 0
              : snapshot.library_attempts == 1);
    CHECK(snapshot.library_fallbacks == snapshot.library_attempts);
    CHECK(snapshot.library_artifact_loaded + snapshot.library_unavailable +
              snapshot.library_rejections == 1);
    CHECK(snapshot.specialization_attempts >= 2);
    CHECK(snapshot.specialization_timed == snapshot.specialization_attempts);
    CHECK(snapshot.pipeline_attempts >= 6);
    CHECK(snapshot.pipeline_timed == snapshot.pipeline_attempts);
    CHECK(snapshot.cache_misses >= 2);
    CHECK(snapshot.wall_frame_intervals >= 1);
    CHECK(snapshot.wall_frame_max_ns > 0);
    CHECK(snapshot.events_on_wall_max >= 3);
    CHECK(snapshot.timing_unavailable == 0);
    CHECK(snapshot.timing_non_monotonic == 0);
}

static void pipeline_diagnostic_cache_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    pipeline_cache_test();
    draw(3);
    flip();
    expect_no_error();
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.cache_hits >= 1);
    CHECK(snapshot.cache_misses == 130);
    CHECK(snapshot.cache_entry_high_water == 128);
    CHECK(snapshot.whole_cache_resets == 1);
}

static void pipeline_diagnostic_report_test(void)
{
    static const char expected_event[] =
        "{\"schema\":\"bloodwake.metal-pipeline-lifecycle/v2\","
        "\"record\":\"event\",\"sequence\":7,"
        "\"kind\":\"function_specialization\","
        "\"key_hash\":\"0123456789abcdef\",\"frame\":42,"
        "\"command_role\":\"render\",\"status\":\"ok\","
        "\"timing_status\":\"ok\",\"duration_ns\":1234,"
        "\"wall_timing_status\":\"ok\",\"wall_frame_ns\":16666667,"
        "\"wall_frame_max_so_far\":true}";
    static const char *prohibited[] = {
        "descriptor", "combiner", "function_constants", "retail",
        "texture_identity", "address", "\"va\"",
    };
    char event[1024], summary[2048], expected_summary[2048], too_small[32];
    BwMetalPipelineDiagnosticSnapshot snapshot;
    bw_metal_test_pipeline_diagnostic_clear();
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    snprintf(
        expected_summary, sizeof expected_summary,
        "{\"schema\":\"bloodwake.metal-pipeline-lifecycle/v2\","
        "\"record\":\"summary\",\"sequence\":0,\"enabled\":true,"
        "\"event_capacity\":512,\"events_recorded\":0,\"events_reported\":0,"
        "\"events_dropped\":0,\"cache_hits\":0,"
        "\"cache_misses\":0,\"cache_entry_high_water\":0,"
        "\"cache_entry_limit\":128,\"whole_cache_resets\":0,"
        "\"library_artifact_available\":%s,\"library_artifact_loaded\":false,"
        "\"library_load_attempts\":0,\"library_load_timed\":0,"
        "\"library_load_total_ns\":0,\"library_load_max_ns\":0,"
        "\"library_fallbacks\":0,\"library_unavailable\":0,"
        "\"library_rejections\":0,"
        "\"library_attempts\":0,\"library_timed\":0,\"library_total_ns\":0,"
        "\"library_max_ns\":0,\"specialization_attempts\":0,"
        "\"specialization_timed\":0,\"specialization_total_ns\":0,"
        "\"specialization_max_ns\":0,\"pipeline_attempts\":0,"
        "\"pipeline_timed\":0,\"pipeline_total_ns\":0,\"pipeline_max_ns\":0,"
        "\"wall_frame_intervals\":0,\"wall_frame_max_frame\":null,"
        "\"wall_frame_max_ns\":null,\"timing_unavailable\":0,"
        "\"timing_non_monotonic\":0,\"wall_timing_unavailable\":0,"
        "\"wall_timing_non_monotonic\":0,\"allocation_failures\":0,"
        "\"metal_failures\":0}",
        snapshot.library_artifact_available ? "true" : "false");
    CHECK(bw_metal_test_pipeline_diagnostic_format_event(event, sizeof event));
    CHECK(!strcmp(event, expected_event));
    CHECK(!bw_metal_test_pipeline_diagnostic_format_event(
        too_small, sizeof too_small));
    CHECK(bw_metal_test_pipeline_diagnostic_format_summary(
        summary, sizeof summary));
    CHECK(!strcmp(summary, expected_summary));
    for (size_t i = 0; i < sizeof prohibited / sizeof prohibited[0]; i++) {
        CHECK(!strstr(event, prohibited[i]));
        CHECK(!strstr(summary, prohibited[i]));
    }
    for (uint64_t i = 0; i < 515; i++)
        bw_metal_test_pipeline_diagnostic_inject_cache_miss(
            UINT64_C(0x8000000000000000) | i, (uint32_t)i);
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.event_capacity == 512);
    CHECK(snapshot.event_count == snapshot.event_capacity);
    CHECK(snapshot.events_dropped == 3);
    CHECK(snapshot.cache_misses == 515);
    CHECK(bw_metal_test_pipeline_diagnostic_format_summary(
        summary, sizeof summary));
    CHECK(strstr(summary, "\"events_recorded\":512"));
    CHECK(strstr(summary, "\"events_dropped\":3"));
    bw_metal_test_pipeline_diagnostic_clear();
}

static void pipeline_diagnostic_failure_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.library_load_attempts + snapshot.library_attempts >= 1);
    CHECK(snapshot.pipeline_attempts == 4);
    CHECK(snapshot.timing_unavailable ==
          snapshot.library_load_attempts + snapshot.library_attempts +
              snapshot.pipeline_attempts);
    CHECK(snapshot.library_load_timed == 0);
    CHECK(snapshot.library_timed == 0);
    CHECK(snapshot.pipeline_timed == 0);

    bw_metal_test_pipeline_diagnostic_clear();
    bw_metal_test_fail_next_pipeline_allocation();
    triangle(0xFF102030u);
    draw(3);
    CHECK(bw_metal_backend_error() &&
          strstr(bw_metal_backend_error(), "draw pipeline descriptor"));
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.cache_misses == 1);
    CHECK(snapshot.pipeline_attempts == 1);
    CHECK(snapshot.pipeline_timed == 0);
    CHECK(snapshot.allocation_failures == 1);
    CHECK(snapshot.metal_failures == 0);
}

static void pipeline_diagnostic_library_selection_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(!strcmp(
        bw_metal_test_shader_source_sha256(),
        "91bb9a9f73a40a9e406822504d995361b07ee6d1602e759cbaf06eb37bc65f02"));
    if (snapshot.library_artifact_available) {
        CHECK(snapshot.library_artifact_loaded);
        CHECK(snapshot.library_load_attempts == 1);
        CHECK(snapshot.library_load_timed == 1);
        CHECK(snapshot.library_attempts == 0);
        CHECK(snapshot.library_fallbacks == 0);
        CHECK(snapshot.library_unavailable == 0);
        CHECK(snapshot.library_rejections == 0);
    } else {
        CHECK(!snapshot.library_artifact_loaded);
        CHECK(snapshot.library_load_attempts == 0);
        CHECK(snapshot.library_attempts == 1);
        CHECK(snapshot.library_fallbacks == 1);
        CHECK(snapshot.library_unavailable == 1);
        CHECK(snapshot.library_rejections == 0);
    }
}

static void pipeline_diagnostic_library_fallback_test(void)
{
    BwMetalPipelineDiagnosticSnapshot snapshot;
    bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(!snapshot.library_artifact_loaded);
    CHECK(snapshot.library_load_attempts == 1);
    CHECK(snapshot.library_load_timed == 1);
    CHECK(snapshot.library_attempts == 1);
    CHECK(snapshot.library_timed == 1);
    CHECK(snapshot.library_fallbacks == 1);
    CHECK(snapshot.library_unavailable == 0);
    CHECK(snapshot.library_rejections == 1);
    triangle(0xFF807060u);
    draw(3);
    flip();
    expect_no_error();
}

static void pipeline_warmup_workload(void)
{
    triangle(0xFF807060u);
    method(0x0358, 0x01010101u);
    draw(3);
    method(0x0358, 0x00010101u);
    draw(3);
    flip();
    expect_no_error();
}

static void pipeline_warmup_disabled_test(void)
{
    BwMetalPipelineWarmupSnapshot snapshot;
    BwMetalPipelineAsyncSnapshot async;
    bw_metal_test_pipeline_warmup_snapshot(&snapshot);
    bw_metal_test_pipeline_async_snapshot(&async);
    CHECK(!snapshot.load_enabled);
    CHECK(!snapshot.trace_enabled);
    CHECK(!snapshot.identity_ready);
    CHECK(!snapshot.load_entries);
    CHECK(!snapshot.preloaded_entries);
    CHECK(!snapshot.trace_entries);
    CHECK(!snapshot.trace_write_attempts);
    CHECK(!async.requested);
    CHECK(!async.enabled);
    CHECK(async.capacity == 32);
    CHECK(!async.entries);
    CHECK(!async.scheduled);
}

static void pipeline_warmup_capture_test(int expect_failure)
{
    BwMetalPipelineWarmupSnapshot snapshot;
    pipeline_warmup_workload();
    bw_metal_test_pipeline_warmup_snapshot(&snapshot);
    CHECK(!snapshot.load_enabled);
    CHECK(snapshot.trace_enabled);
    CHECK(snapshot.identity_ready);
    CHECK(snapshot.trace_entries == 2);
    CHECK(snapshot.trace_entries_dropped == 0);
    CHECK(snapshot.trace_write_attempts == 1);
    CHECK(snapshot.trace_write_successes == (uint64_t)!expect_failure);
    CHECK(snapshot.trace_write_failures == (uint64_t)expect_failure);
    CHECK(snapshot.trace_write_status ==
          (expect_failure ? BW_METAL_PIPELINE_ARTIFACT_POLICY
                          : BW_METAL_PIPELINE_ARTIFACT_OK));
    expect_no_error();
}

static void pipeline_warmup_capture_bounded_test(void)
{
    BwMetalPipelineWarmupSnapshot snapshot;
    pipeline_cache_test();
    bw_metal_test_pipeline_warmup_snapshot(&snapshot);
    CHECK(snapshot.trace_enabled);
    CHECK(snapshot.identity_ready);
    CHECK(snapshot.trace_entries == 128);
    CHECK(snapshot.trace_entries_dropped >= 1);
    CHECK(snapshot.trace_write_attempts == 1);
    CHECK(snapshot.trace_write_successes == 1);
    CHECK(snapshot.trace_write_failures == 0);
    expect_no_error();
}

static void pipeline_warmup_load_test(void)
{
    BwMetalPipelineWarmupSnapshot warmup;
    BwMetalPipelineAsyncSnapshot async;
    BwMetalPipelineDiagnosticSnapshot before, after;
    bw_metal_test_pipeline_warmup_snapshot(&warmup);
    CHECK(warmup.load_enabled);
    CHECK(warmup.identity_ready);
    CHECK(warmup.load_artifact_status ==
          BW_METAL_PIPELINE_ARTIFACT_OK);
    CHECK(warmup.load_compatible);
    CHECK(!warmup.runtime_fallback);
    CHECK(warmup.load_entries == 2);
    CHECK(warmup.preloaded_entries == 2);
    bw_metal_test_pipeline_async_snapshot(&async);
    CHECK(async.requested);
    CHECK(async.enabled);
    CHECK(!async.initialization_failed);
    CHECK(!async.entries);
    CHECK(!async.scheduled);
    bw_metal_test_pipeline_diagnostic_snapshot(&before);
    pipeline_warmup_workload();
    bw_metal_test_pipeline_diagnostic_snapshot(&after);
    CHECK(after.pipeline_attempts == before.pipeline_attempts);
    CHECK(after.specialization_attempts == before.specialization_attempts);
    CHECK(after.cache_misses == before.cache_misses);
    CHECK(after.cache_hits >= before.cache_hits + 2);
    expect_no_error();
}

static void pipeline_warmup_fallback_test(
    BwMetalPipelineArtifactStatus expected_status,
    int artifact_compatible)
{
    BwMetalPipelineWarmupSnapshot warmup;
    BwMetalPipelineDiagnosticSnapshot before, after;
    bw_metal_test_pipeline_warmup_snapshot(&warmup);
    CHECK(warmup.load_enabled);
    CHECK(warmup.identity_ready);
    CHECK(warmup.load_artifact_status == (int)expected_status);
    CHECK(!warmup.load_compatible);
    CHECK(warmup.runtime_fallback);
    CHECK(!warmup.preloaded_entries);
    CHECK((warmup.load_entries != 0) == artifact_compatible);
    bw_metal_test_pipeline_diagnostic_snapshot(&before);
    pipeline_warmup_workload();
    bw_metal_test_pipeline_diagnostic_snapshot(&after);
    CHECK(after.cache_misses == before.cache_misses + 2);
    CHECK(after.pipeline_attempts == before.pipeline_attempts + 2);
    expect_no_error();
}

static BwMetalPipelineAsyncSnapshot pipeline_async_wait_for_terminal(
    uint64_t expected)
{
    const struct timespec delay = {.tv_nsec = 5000000};
    BwMetalPipelineAsyncSnapshot snapshot = {0};
    for (unsigned attempt = 0; attempt < 400; attempt++) {
        bw_metal_test_drain_async_pipelines();
        bw_metal_test_pipeline_async_snapshot(&snapshot);
        uint64_t terminal =
            snapshot.installed + snapshot.function_failures +
            snapshot.pipeline_failures + snapshot.allocation_failures;
        if (terminal >= expected)
            return snapshot;
        nanosleep(&delay, NULL);
    }
    CHECK(0 && "asynchronous pipeline did not complete");
    return snapshot;
}

static void pipeline_async_success_test(void)
{
    BwMetalPipelineAsyncSnapshot snapshot;
    BwMetalPipelineDiagnosticSnapshot before, after;
    bw_metal_test_pipeline_diagnostic_snapshot(&before);
    extended_basic_test();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.scheduled == 1);
    CHECK(snapshot.generic_fallback_draws >= 1);
    snapshot = pipeline_async_wait_for_terminal(1);
    CHECK(snapshot.installed == 1);
    CHECK(snapshot.function_failures == 0);
    CHECK(snapshot.pipeline_failures == 0);
    CHECK(snapshot.allocation_failures == 0);
    CHECK(snapshot.function_timed == 1);
    CHECK(snapshot.pipeline_timed == 1);
    CHECK(snapshot.timing_unavailable == 0);
    CHECK(snapshot.timing_non_monotonic == 0);
    bw_metal_test_pipeline_diagnostic_snapshot(&after);
    CHECK(after.specialization_attempts ==
          before.specialization_attempts + 1);
    CHECK(after.specialization_timed ==
          before.specialization_timed + 1);
    CHECK(after.pipeline_attempts == before.pipeline_attempts + 2);
    CHECK(after.pipeline_timed == before.pipeline_timed + 2);
    extended_basic_test();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.scheduled == 1);
    expect_no_error();
}

static void pipeline_async_coalescing_test(void)
{
    BwMetalPipelineAsyncSnapshot snapshot;
    bw_metal_test_hold_async_pipeline_install(1);
    extended_basic_test();
    extended_basic_test();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.scheduled == 1);
    CHECK(snapshot.entries == 1);
    CHECK(snapshot.coalesced_misses >= 1);
    CHECK(snapshot.generic_fallback_draws >= 2);
    bw_metal_test_hold_async_pipeline_install(0);
    snapshot = pipeline_async_wait_for_terminal(1);
    CHECK(snapshot.installed == 1);
    CHECK(snapshot.entries == 0);
    expect_no_error();
}

static void pipeline_async_failure_test(unsigned stage)
{
    BwMetalPipelineAsyncSnapshot snapshot;
    bw_metal_test_async_pipeline_failures(
        stage == 0, stage == 1, stage == 2);
    extended_basic_test();
    snapshot = pipeline_async_wait_for_terminal(1);
    CHECK(snapshot.enabled);
    CHECK(snapshot.scheduled == 1);
    CHECK(snapshot.installed == 0);
    CHECK(snapshot.entries == 1);
    CHECK(snapshot.failed == 1);
    CHECK(snapshot.allocation_failures == (stage == 0));
    CHECK(snapshot.function_failures == (stage == 1));
    CHECK(snapshot.pipeline_failures == (stage == 2));
    extended_basic_test();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.scheduled == 1);
    CHECK(snapshot.coalesced_misses >= 1);
    CHECK(snapshot.generic_fallback_draws >= 2);
    expect_no_error();
}

static void pipeline_async_report_test(void)
{
    static const char expected[] =
        "{\"schema\":\"bloodwake.metal-pipeline-async/v1\","
        "\"record\":\"summary\",\"requested\":true,\"enabled\":true,"
        "\"entry_capacity\":32,\"entries\":0,\"pending\":0,\"ready\":0,"
        "\"failed_retained\":0,\"scheduled\":0,\"coalesced_misses\":0,"
        "\"generic_fallback_draws\":0,\"installed\":0,"
        "\"function_failures\":0,\"pipeline_failures\":0,"
        "\"allocation_failures\":0,\"capacity_fallbacks\":0,"
        "\"function_timed\":0,\"function_total_ns\":0,"
        "\"function_max_ns\":0,\"pipeline_timed\":0,"
        "\"pipeline_total_ns\":0,\"pipeline_max_ns\":0,"
        "\"timing_unavailable\":0,\"timing_non_monotonic\":0,"
        "\"initialization_failed\":false,\"final\":false}";
    static const char *prohibited[] = {
        "path", "descriptor", "combiner", "function_constants",
        "retail", "texture_identity", "address", "key_hash",
    };
    char report[2048], too_small[32];
    CHECK(bw_metal_test_pipeline_async_format_summary(
        report, sizeof report, 0));
    CHECK(!strcmp(report, expected));
    CHECK(!bw_metal_test_pipeline_async_format_summary(
        too_small, sizeof too_small, 0));
    for (size_t i = 0; i < sizeof prohibited / sizeof prohibited[0]; i++)
        CHECK(!strstr(report, prohibited[i]));
}

static void pipeline_async_bounded_test(void)
{
    const uint32_t factors[] = {0, 1, 0x300};
    const uint32_t nv_bits[] = {
        0x00010000u, 0x00000100u, 0x00000001u, 0x01000000u,
    };
    Nv2aCombiner rc = synthetic_combiner();
    BwMetalPipelineAsyncSnapshot snapshot;
    BwMetalPipelineDiagnosticSnapshot diagnostic;
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(0x8064C832u);
    bw_metal_test_hold_async_pipeline_install(1);
    for (unsigned i = 0; i < 33; i++) {
        unsigned mask = (i + 15u) % 16u;
        uint32_t nv_mask = 0;
        for (unsigned j = 0; j < 4; j++)
            if (mask & (1u << j))
                nv_mask |= nv_bits[j];
        method(0x0358, nv_mask);
        blend_state(factors[i / 16u], 1, 0x8006, 0);
        clear(0xFF102030u);
        draw(3);
    }
    flip();
    expect_no_error();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.capacity == 32);
    CHECK(snapshot.entries == snapshot.capacity);
    CHECK(snapshot.scheduled == snapshot.capacity);
    CHECK(snapshot.capacity_fallbacks == 1);
    CHECK(snapshot.generic_fallback_draws == 33);
    bw_metal_test_pipeline_diagnostic_snapshot(&diagnostic);
    CHECK(diagnostic.cache_entry_high_water <= 128);
    CHECK(diagnostic.whole_cache_resets == 0);
    bw_metal_test_hold_async_pipeline_install(0);
    snapshot = pipeline_async_wait_for_terminal(32);
    CHECK(snapshot.installed == 32);
    CHECK(snapshot.entries == 0);
}

static void pipeline_async_stop_test(void)
{
    BwMetalPipelineAsyncSnapshot snapshot;
    bw_metal_test_hold_async_pipeline_install(1);
    extended_basic_test();
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.scheduled == 1);
    CHECK(snapshot.entries == 1);
}

static void pipeline_async_restart_test(void)
{
    BwMetalPipelineAsyncSnapshot snapshot;
    bw_metal_test_hold_async_pipeline_install(1);
    extended_basic_test();
    bw_metal_backend_stop();
    bw_metal_test_hold_async_pipeline_install(0);
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    setup_surface(1);
    bw_metal_test_pipeline_async_snapshot(&snapshot);
    CHECK(snapshot.requested);
    CHECK(snapshot.enabled);
    CHECK(snapshot.scheduled == 0);
    CHECK(snapshot.entries == 0);
    expect_no_error();
}

static void presentation_timing_disabled_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(!snapshot.enabled);
    CHECK(!snapshot.initialization_failed);
    CHECK(snapshot.event_capacity == 512);
    CHECK(snapshot.event_count == 0);
    CHECK(snapshot.events_seen == 0);
}

static void presentation_timing_lifecycle_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    triangle(0xFF807060u);
    draw(3);
    flip();
    expect_no_error();
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.event_count == 1);
    CHECK(snapshot.events_seen == 1);
    CHECK(snapshot.events_dropped == 0);
    CHECK(snapshot.flip_releases == 1);
    CHECK(snapshot.drawables_acquired == 0);
    CHECK(snapshot.present_requests == 0);
    CHECK(snapshot.ordering_failures == 0);
}

static void presentation_timing_stream_test(void)
{
    flip();
    flip();
    fflush(stderr);
    _Exit(s_failed ? 1 : 0);
}

static void presentation_timing_paced_release_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_set_host_flip_pace(60);
    s_host_now_step = UINT64_C(1000000);
    nv2a_pb_exec_walk_begin();
    flip();
    nv2a_pb_exec_walk_begin();
    flip();
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.event_count == 2);
    CHECK(snapshot.flip_releases == 1);
    unsigned polls = 0;
    while (nv2a_pb_exec_flip_poll() && polls++ < 100)
        ;
    CHECK(polls < 100);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.flip_releases == 2);
    CHECK(snapshot.ordering_failures == 0);
    expect_no_error();
}

static void presentation_timing_report_test(void)
{
    static const char expected_event[] =
        "{\"schema\":\"bloodwake.metal-presentation-timing/v1\","
        "\"record\":\"event\",\"sequence\":0,\"frame\":42,"
        "\"status\":\"presented\",\"direct_presenter\":true,"
        "\"flip_stall_ns\":1000,\"flip_release_ns\":1100,"
        "\"flip_hold_ns\":100,\"drawable_status\":\"acquired\","
        "\"drawable_acquire_start_ns\":1200,"
        "\"drawable_acquire_end_ns\":1300,"
        "\"present_request_ns\":1400,\"command_commit_ns\":1500,"
        "\"command_complete_ns\":1600,\"command_status\":\"completed\","
        "\"actual_present_ns\":1700,\"actual_callback_ns\":1800,"
        "\"actual_present_status\":\"presented\","
        "\"actual_present_interval_ns\":1200,"
        "\"display_target_status\":\"unavailable_explicit_presenter\","
        "\"display_target_ns\":null}";
    static const char expected_summary[] =
        "{\"schema\":\"bloodwake.metal-presentation-timing/v1\","
        "\"record\":\"summary\",\"enabled\":true,\"event_capacity\":512,"
        "\"events_seen\":1,\"events_recorded\":1,\"events_dropped\":0,"
        "\"flip_releases\":1,\"drawables_acquired\":1,"
        "\"drawables_unavailable\":0,\"present_requests\":1,"
        "\"commands_completed\":1,\"commands_failed\":0,"
        "\"actual_presented\":1,\"actual_unavailable\":0,"
        "\"actual_invalid\":0,\"display_targets_available\":0,"
        "\"display_targets_unavailable\":1,"
        "\"actual_interval_count\":0,\"actual_interval_min_ns\":null,"
        "\"actual_interval_max_ns\":null,\"ordering_failures\":0,"
        "\"callback_timeouts\":0,\"allocation_failures\":0,"
        "\"initialization_failed\":false}";
    static const char *prohibited[] = {
        "descriptor", "combiner", "function_constants", "retail",
        "texture_identity", "address", "key_hash",
    };
    char event[2048], summary[2048], too_small[32];
    bw_metal_test_presentation_inject(42, 1000, 1);
    CHECK(bw_metal_test_presentation_format_event(
        0, 500, event, sizeof event));
    CHECK(!strcmp(event, expected_event));
    CHECK(!bw_metal_test_presentation_format_event(
        0, 500, too_small, sizeof too_small));
    CHECK(bw_metal_test_presentation_format_summary(
        summary, sizeof summary));
    CHECK(!strcmp(summary, expected_summary));
    for (size_t i = 0; i < sizeof prohibited / sizeof prohibited[0]; i++) {
        CHECK(!strstr(event, prohibited[i]));
        CHECK(!strstr(summary, prohibited[i]));
    }
}

static void presentation_timing_fractional_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_presentation_inject(1, 1000, 1);
    bw_metal_test_presentation_inject(
        2, UINT64_C(16667667), 1);
    bw_metal_test_presentation_inject(
        3, UINT64_C(33351001), 1);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.actual_presented == 3);
    CHECK(snapshot.actual_interval_count == 2);
    CHECK(snapshot.actual_interval_min_ns == UINT64_C(16666667));
    CHECK(snapshot.actual_interval_max_ns == UINT64_C(16683334));
    CHECK(snapshot.ordering_failures == 0);
}

static void presentation_timing_failure_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_presentation_inject(1, 1000, 0);
    bw_metal_test_presentation_inject(2, 2000, 2);
    bw_metal_test_presentation_inject(3, 3000, 3);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.drawables_unavailable == 1);
    CHECK(snapshot.actual_unavailable == 1);
    CHECK(snapshot.actual_invalid == 1);
    CHECK(snapshot.actual_presented == 0);
}

static void presentation_timing_bounded_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    for (unsigned i = 0; i < 515; i++)
        bw_metal_test_presentation_inject(
            i, UINT64_C(1000000) * (i + 1u), 1);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.event_capacity == 512);
    CHECK(snapshot.event_count == snapshot.event_capacity);
    CHECK(snapshot.events_seen == 515);
    CHECK(snapshot.events_dropped == 3);
}

static void timing_percentile_report_test(void)
{
    CHECK(bw_metal_test_timing_sample_capacity() == 60u * 60u * 61u);
    bw_metal_test_timing_percentile_report();
}

static void presentation_timing_allocation_failure_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_fail_presentation_record_allocation();
    flip();
    expect_no_error();
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.events_seen == 1);
    CHECK(snapshot.event_count == 0);
    CHECK(snapshot.allocation_failures == 1);
}

static void presentation_timing_stop_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_presentation_schedule_callbacks(7, 1000);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.event_count == 1);
    CHECK(snapshot.commands_completed == 0);
    CHECK(snapshot.actual_presented == 0);
}

static void presentation_timing_restart_test(void)
{
    BwMetalPresentationTimingSnapshot snapshot;
    bw_metal_test_presentation_inject(1, 1000, 1);
    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    setup_surface(1);
    bw_metal_test_presentation_timing_snapshot(&snapshot);
    CHECK(snapshot.enabled);
    CHECK(snapshot.event_count == 0);
    CHECK(snapshot.events_seen == 0);
    CHECK(snapshot.callback_timeouts == 0);
    expect_no_error();
}

static void cull_test(void)
{
    const uint32_t source = 0xFFABCDEFu, destination = 0xFF123456u;
    const uint32_t faces[] = {0x404, 0x405, 0x408};
    method(0x0308, 1);
    for (uint32_t front = 0x900; front <= 0x901; front++) {
        method(0x03A0, front);
        for (unsigned f = 0; f < 3; f++) {
            method(0x039C, faces[f]);
            for (unsigned ccw = 0; ccw < 2; ccw++) {
                vertex(0, 2, 2, source, 0, 0);
                vertex(1, ccw ? 2 : 14, ccw ? 10 : 2, source, 0, 0);
                vertex(2, ccw ? 14 : 2, ccw ? 2 : 10, source, 0, 0);
                int is_front = (front == 0x901) == (ccw != 0);
                int visible = faces[f] != 0x408 &&
                              (faces[f] == 0x404 ? !is_front : is_front);
                clear(destination);
                draw(3);
                flip();
                expect_no_error();
                check_pixel_near(visible ? source : destination, 0, "cull state",
                                 (front << 16) | (faces[f] << 1) | ccw);
            }
        }
    }
    method(0x0308, 0);
    method(0x039C, 0xFFFF);
    method(0x03A0, 0xFFFF);
    clear(destination);
    triangle(source);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(source, 0, "disabled cull state", 0);
}

/* Draws share a render encoder, so a draw with culling off must not keep the
 * cull mode of the draw before it. The HUD vanished that way while the guns
 * fired: its quads followed the culled shell casings. */
static void cull_disabled_after_culled_draw_test(int extended)
{
    const uint32_t source = 0xFFABCDEFu, culled = 0xFF778899u, destination = 0xFF123456u;
    Nv2aCombiner rc = synthetic_combiner();
    if (extended)
        setup_combiner(&rc);
    for (uint32_t front = 0x900; front <= 0x901; front++) {
        for (uint32_t face = 0x404; face <= 0x405; face++) {
            for (unsigned ccw = 0; ccw < 2; ccw++) {
                clear(destination);
                uint64_t encoders = bw_metal_test_draw_encoder_creation_count();
                method(0x0308, 1);
                method(0x039C, face);
                method(0x03A0, front);
                triangle(culled);
                draw(3);
                method(0x0308, 0);
                vertex(0, 2, 2, source, 0, 0);
                vertex(1, ccw ? 2 : 14, ccw ? 10 : 2, source, 0, 0);
                vertex(2, ccw ? 14 : 2, ccw ? 2 : 10, source, 0, 0);
                draw(3);
                CHECK(bw_metal_test_draw_encoder_creation_count() <= encoders + 1u);
                flip();
                expect_no_error();
                check_pixel_near(source, 1, "culling off after a culled draw",
                                 (front << 16) | (face << 1) | ccw);
            }
        }
    }
}

static int expected_alpha_pass(uint32_t function, uint32_t reference)
{
    switch (function) {
    case 0x200: return 0;
    case 0x201: return 128 < reference;
    case 0x202: return 128 == reference;
    case 0x203: return 128 <= reference;
    case 0x204: return 128 > reference;
    case 0x205: return 128 != reference;
    case 0x206: return 128 >= reference;
    case 0x207: return 1;
    default: abort();
    }
}

static void alpha_test(void)
{
    const uint32_t source = 0x80A0C0E0u, destination = 0xFF123456u;
    method(0x0300, 1);
    for (uint32_t function = 0x200; function <= 0x207; function++) {
        for (uint32_t reference = 127; reference <= 129; reference++) {
            method(0x033C, function);
            method(0x0340, reference);
            clear(destination);
            triangle(source);
            draw(3);
            flip();
            expect_no_error();
            check_pixel_near(expected_alpha_pass(function, reference) ? source : destination,
                             0, "alpha comparison", (function << 16) | reference);
        }
    }
    vertex(0, 2, 2, 0x80FFFFFFu, 0, 0);
    vertex(1, 14, 2, 0x82FFFFFFu, 0, 0);
    vertex(2, 2, 10, 0x80FFFFFFu, 0, 0);
    method(0x0340, 128);
    for (uint32_t function = 0x202; function <= 0x205; function++) {
        method(0x033C, function);
        clear(destination);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(function == 0x203 || function == 0x205 ? destination : 0x80FFFFFFu,
                         1, "interpolated alpha comparison", function);
    }
    method(0x0300, 0);
    method(0x033C, 0xFFFF);
    clear(destination);
    triangle(source);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(source, 0, "disabled alpha state", 0);
    method(0x0300, 1);
    for (unsigned i = 0; i < 4; i++)
        put32(TEX_AT + 4u * i, 0x40FFFFFFu);
    setup_texture(TEX_AT, 0x01010000u);
    quad();
    for (unsigned i = 0; i < 6; i++)
        put32(DIFF_AT + 4u * i, 0x80FFFFFFu);
    method(0x033C, 0x204);
    for (unsigned pass = 0; pass < 2; pass++) {
        method(0x0340, pass ? 20u : 40u);
        clear(destination);
        draw(6);
        flip();
        expect_no_error();
        check_pixel_near(pass ? 0x20FFFFFFu : destination, 1, "textured alpha", pass);
    }
    method(0x0358, 0x00010101u);
    blend_state(0x302, 0x303, 0x8006, 0);
    for (unsigned pass = 0; pass < 2; pass++) {
        method(0x0340, pass ? 20u : 40u);
        clear(destination);
        draw(6);
        flip();
        expect_no_error();
        uint32_t blended = reference_blend(0x20FFFFFFu, destination, 0, 0x302, 0x303, 0x8006);
        uint32_t expected = pass ? (destination & 0xFF000000u) | (blended & 0x00FFFFFFu)
                                 : destination;
        check_pixel_near(expected, 1, "textured alpha with blending", pass);
    }
}

static void perspective_test(void)
{
    method(0x1760, 2 | (4 << 4) | (16 << 8));
    vertex4(0, 2, 2, 1, 0xFFFF0000u);
    vertex4(1, 14, 2, 2, 0xFF00FF00u);
    vertex4(2, 2, 10, 1, 0xFF0000FFu);
    clear(0xFF000000u);
    draw(3);
    flip();
    expect_no_error();
    /* At pixel centre (4.5, 3.5), perspective weights are 29:5:9. */
    CHECK(color_near(pixel(4, 3), 0xFFAC1E35u, 2));
}

static void full_rect_test(void)
{
    method(0x1D98, (WIDTH - 1u) << 16);
    method(0x1D9C, (HEIGHT - 1u) << 16);
    clear(0xFF214365u);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF214365u);
    CHECK(pixel(WIDTH - 1u, HEIGHT - 1u) == 0xFF214365u);
}

static void set_clear_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    method(0x1D98, (x1 << 16) | x0);
    method(0x1D9C, (y1 << 16) | y0);
}

static void seed_color_reference(uint32_t expected[HEIGHT][WIDTH])
{
    memset(s_mem + COLOR_AT, 0xA5, PITCH * HEIGHT);
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++) {
            expected[y][x] = 0x80000000u | ((x * 11u + 3u) << 16) |
                             ((y * 17u + 5u) << 8) | (x + y * WIDTH);
            put32(COLOR_AT + y * PITCH + x * 4u, expected[y][x]);
        }
}

static void update_color_reference(uint32_t expected[HEIGHT][WIDTH], uint32_t flags,
                                   uint32_t color, uint32_t x0, uint32_t y0,
                                   uint32_t x1, uint32_t y1)
{
    uint32_t mask = 0;
    if (flags & 0x10u) mask |= 0x00FF0000u;
    if (flags & 0x20u) mask |= 0x0000FF00u;
    if (flags & 0x40u) mask |= 0x000000FFu;
    if (flags & 0x80u) mask |= 0xFF000000u;
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++)
            if (x >= x0 && x < x1 && y >= y0 && y < y1)
                expected[y][x] = (expected[y][x] & ~mask) | (color & mask);
}

static void check_color_reference(uint32_t expected[HEIGHT][WIDTH])
{
    unsigned mismatches = 0, padding_mismatches = 0;
    for (uint32_t y = 0; y < HEIGHT; y++) {
        for (uint32_t x = 0; x < WIDTH; x++)
            if (pixel(x, y) != expected[y][x])
                mismatches++;
        for (uint32_t x = WIDTH * 4u; x < PITCH; x++)
            if (s_mem[COLOR_AT + y * PITCH + x] != 0xA5u)
                padding_mismatches++;
    }
    if (mismatches || padding_mismatches)
        fprintf(stderr, "Color reference mismatches: %u pixels, %u padding bytes\n",
                mismatches, padding_mismatches);
    CHECK(mismatches == 0 && padding_mismatches == 0);
}

static void partial_color_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    seed_color_reference(expected);
    method(0x0300, 1);
    method(0x0304, 1);
    method(0x0308, 1);
    method(0x033C, 0x0200u);
    method(0x0358, 0);
    method(0x039C, 0x0408u);
    set_clear_rect(2, 3, 9, 8);
    s_capture_present = 1;
    clear(0x7F112233u);
    update_color_reference(expected, 0xF0u, 0x7F112233u, 2, 3, 10, 9);
    flip();
    expect_no_error();
    check_color_reference(expected);
    CHECK(s_present_count == 1 && s_present_pixel == expected[0][0]);
}

static void partial_color_masks_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    const uint32_t color = 0x193B5D7Fu;
    method(0x0358, 0);
    for (uint32_t full = 0; full < 2; full++)
        for (uint32_t mask = 1; mask < 16; mask++) {
            seed_color_reference(expected);
            set_clear_rect(full ? 0u : 2u, full ? 0u : 3u,
                           full ? WIDTH - 1u : 9u, full ? HEIGHT - 1u : 8u);
            method(0x1D90, color);
            method(0x1D94, mask << 4);
            update_color_reference(expected, mask << 4, color,
                                   full ? 0u : 2u, full ? 0u : 3u,
                                   full ? WIDTH : 10u, full ? HEIGHT : 9u);
            flip();
            expect_no_error();
            check_color_reference(expected);
        }
}

static void partial_color_default_rect_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    seed_color_reference(expected);
    method(0x1D90, 0x193B5D7Fu);
    method(0x1D94, 0x10u);
    update_color_reference(expected, 0x10u, 0x193B5D7Fu, 0, 0, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(expected);
}

static void partial_clip_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    seed_color_reference(expected);
    set_clear_rect(WIDTH - 2u, HEIGHT - 2u, 0xFFFFu, 0xFFFFu);
    clear(0xFF102030u);
    update_color_reference(expected, 0xF0u, 0xFF102030u,
                           WIDTH - 2u, HEIGHT - 2u, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(expected);

    set_clear_rect(0, 0, 0xFFFFu, 0xFFFFu);
    clear(0x80406080u);
    update_color_reference(expected, 0xF0u, 0x80406080u, 0, 0, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(expected);

    set_clear_rect(WIDTH - 1u, HEIGHT - 1u, WIDTH - 1u, HEIGHT - 1u);
    clear(0xC0ABCDEFu);
    update_color_reference(expected, 0xF0u, 0xC0ABCDEFu,
                           WIDTH - 1u, HEIGHT - 1u, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(expected);
}

static void partial_empty_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    const uint32_t rects[][4] = {
        {WIDTH + 1u, 1u, WIDTH + 5u, 3u},
        {1u, HEIGHT + 1u, 3u, HEIGHT + 5u},
        {8u, 1u, 3u, 4u},
        {1u, 8u, 4u, 3u},
    };
    seed_color_reference(expected);
    for (unsigned i = 0; i < sizeof rects / sizeof rects[0]; i++) {
        set_clear_rect(rects[i][0], rects[i][1], rects[i][2], rects[i][3]);
        clear(0xFF102030u);
        flip();
        expect_no_error();
        check_color_reference(expected);
    }
}

static void setup_depth(uint32_t address)
{
    method(0x0208, 0x0128u);     /* pitch layout, Z24S8, X8R8G8B8 */
    method(0x020C, (PITCH << 16) | PITCH);
    method(0x0214, address);
}

static void depth_clear(uint32_t flags, uint32_t value)
{
    method(0x1D8C, value);
    method(0x1D94, flags);
}

static void seed_depth_reference(uint32_t address, uint32_t z[HEIGHT][WIDTH],
                                 uint8_t stencil[HEIGHT][WIDTH])
{
    memset(s_mem + address, 0xA5, PITCH * HEIGHT);
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++) {
            uint32_t i = y * WIDTH + x;
            z[y][x] = 0x102030u + i * 0x101u;
            stencil[y][x] = (uint8_t)(0xA5u ^ i);
            put32(address + y * PITCH + x * 4u, (z[y][x] << 8) | stencil[y][x]);
        }
}

static void update_depth_reference(uint32_t z[HEIGHT][WIDTH], uint8_t stencil[HEIGHT][WIDTH],
                                   uint32_t flags, uint32_t value, uint32_t x0, uint32_t y0,
                                   uint32_t x1, uint32_t y1)
{
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++)
            if (x >= x0 && x < x1 && y >= y0 && y < y1) {
                if (flags & 1u) z[y][x] = value >> 8;
                if (flags & 2u) stencil[y][x] = (uint8_t)value;
            }
}

static void check_depth_reference(uint32_t address, uint32_t z[HEIGHT][WIDTH],
                                  uint8_t stencil[HEIGHT][WIDTH])
{
    float actual_z[HEIGHT][WIDTH];
    uint8_t actual_stencil[HEIGHT][WIDTH];
    unsigned mismatches = 0;
    if (!bw_metal_test_read_depth_surface(address, &actual_z[0][0], &actual_stencil[0][0],
                                          WIDTH * HEIGHT)) {
        CHECK(0 && "depth surface readback");
        return;
    }
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++)
            if (fabsf(actual_z[y][x] - (float)z[y][x] / 16777215.0f) >= 0.0000001f ||
                actual_stencil[y][x] != stencil[y][x])
                mismatches++;
    if (mismatches)
        fprintf(stderr, "Depth/stencil reference mismatches: %u pixels\n", mismatches);
    CHECK(mismatches == 0);
}

static void partial_depth_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH], original_guest[PITCH * HEIGHT];
    seed_color_reference(color);
    seed_depth_reference(ZETA_AT, z, stencil);
    memcpy(original_guest, s_mem + ZETA_AT, sizeof original_guest);
    setup_depth(ZETA_AT);
    method(0x030C, 1);
    method(0x032C, 1);
    method(0x0358, 0);
    method(0x035C, 0);
    method(0x0360, 0);

    set_clear_rect(2, 3, 11, 8);
    depth_clear(1, 0x23456711u);
    update_depth_reference(z, stencil, 1, 0x23456711u, 2, 3, 12, 9);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    set_clear_rect(4, 1, 15, 6);
    depth_clear(2, 0x876543C4u);
    update_depth_reference(z, stencil, 2, 0x876543C4u, 4, 1, 16, 7);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    set_clear_rect(0, 0, 7, 5);
    method(0x1D90, 0x40102030u);
    depth_clear(0x11u, 0x334455AAu);
    update_color_reference(color, 0x10u, 0x40102030u, 0, 0, 8, 6);
    update_depth_reference(z, stencil, 1, 0x334455AAu, 0, 0, 8, 6);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    set_clear_rect(6, 4, 10, 9);
    method(0x1D90, 0xA1B2C3D4u);
    depth_clear(0x22u, 0x66778899u);
    update_color_reference(color, 0x20u, 0xA1B2C3D4u, 6, 4, 11, 10);
    update_depth_reference(z, stencil, 2, 0x66778899u, 6, 4, 11, 10);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    set_clear_rect(5, 1, 13, 10);
    method(0x1D90, 0xCC345678u);
    depth_clear(0xC3u, 0x22446688u);
    update_color_reference(color, 0xC0u, 0xCC345678u, 5, 1, 14, 11);
    update_depth_reference(z, stencil, 3, 0x22446688u, 5, 1, 14, 11);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    set_clear_rect(10, 8, 0xFFFFu, 0xFFFFu);
    method(0x1D90, 0xFF214365u);
    depth_clear(0xF3u, 0x789ABC65u);
    update_color_reference(color, 0xF0u, 0xFF214365u, 10, 8, WIDTH, HEIGHT);
    update_depth_reference(z, stencil, 3, 0x789ABC65u, 10, 8, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(color);
    check_depth_reference(ZETA_AT, z, stencil);
    CHECK(memcmp(original_guest, s_mem + ZETA_AT, sizeof original_guest) == 0);
}

static void partial_depth_seed_test(void)
{
    uint32_t z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    seed_depth_reference(ZETA_AT, z, stencil);
    setup_depth(ZETA_AT);
    depth_clear(1, 0x12345600u);
    update_depth_reference(z, stencil, 1, 0x12345600u, 0, 0, WIDTH, HEIGHT);
    set_clear_rect(1, 2, 5, 6);
    depth_clear(2, 0xFFFFFF42u);
    update_depth_reference(z, stencil, 2, 0xFFFFFF42u, 1, 2, 6, 7);
    expect_no_error();
    check_depth_reference(ZETA_AT, z, stencil);

    seed_depth_reference(ZETA2_AT, z, stencil);
    setup_depth(ZETA2_AT);
    set_clear_rect(0, 0, WIDTH - 1u, HEIGHT - 1u);
    depth_clear(2, 0x11111131u);
    update_depth_reference(z, stencil, 2, 0x11111131u, 0, 0, WIDTH, HEIGHT);
    set_clear_rect(3, 1, 13, 9);
    depth_clear(1, 0xABCDEF00u);
    update_depth_reference(z, stencil, 1, 0xABCDEF00u, 3, 1, 14, 10);
    expect_no_error();
    check_depth_reference(ZETA2_AT, z, stencil);
}

static void partial_depth_empty_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    seed_color_reference(color);
    seed_depth_reference(ZETA_AT, z, stencil);
    setup_depth(ZETA_AT);
    set_clear_rect(WIDTH + 1u, 0, WIDTH + 4u, 4);
    depth_clear(3, 0xABCDEF55u);
    flip();
    expect_no_error();
    check_color_reference(color);
    method(0x1D90, 0xFF010203u);
    depth_clear(0xF3u, 0xABCDEF55u);
    float depth;
    uint8_t st;
    CHECK(!bw_metal_test_read_depth(ZETA_AT, 0, 0, &depth, &st));
    flip();
    expect_no_error();
    check_color_reference(color);

    set_clear_rect(0, 0, WIDTH - 1u, HEIGHT - 1u);
    depth_clear(3, 0x12345678u);
    update_depth_reference(z, stencil, 3, 0x12345678u, 0, 0, WIDTH, HEIGHT);
    expect_no_error();
    set_clear_rect(8, 5, 3, 7);
    depth_clear(0xF3u, 0xABCDEF55u);
    flip();
    expect_no_error();
    check_color_reference(color);
    check_depth_reference(ZETA_AT, z, stencil);
}

static void partial_depth_unbound_test(void)
{
    uint32_t color[HEIGHT][WIDTH];
    seed_color_reference(color);
    setup_depth(0);
    set_clear_rect(2, 3, 10, 8);
    method(0x1D90, 0xFF214365u);
    depth_clear(0xF3u, 0xABCDEF55u);
    update_color_reference(color, 0xF0u, 0xFF214365u, 2, 3, 11, 9);
    flip();
    expect_no_error();
    check_color_reference(color);
}

static void partial_depth_flip_only_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    seed_color_reference(color);
    seed_depth_reference(ZETA_AT, z, stencil);
    setup_depth(ZETA_AT);
    set_clear_rect(2, 3, 10, 8);
    depth_clear(1, 0x12345678u);
    update_depth_reference(z, stencil, 1, 0x12345678u, 2, 3, 11, 9);
    color[0][0] = 0xA1B2C3D4u;
    put32(COLOR_AT, color[0][0]);
    s_capture_present = 1;
    flip();
    expect_no_error();
    check_color_reference(color);
    check_depth_reference(ZETA_AT, z, stencil);
    CHECK(s_present_count == 1 && s_present_pixel == color[0][0]);
}

static void partial_depth_unbound_flip_only_test(void)
{
    uint32_t color[HEIGHT][WIDTH];
    seed_color_reference(color);
    setup_depth(0);
    set_clear_rect(2, 3, 10, 8);
    depth_clear(3, 0x12345678u);
    flip();
    expect_no_error();
    check_color_reference(color);
}

static void partial_depth_rebind_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    const uint32_t other = COLOR_AT + PITCH * HEIGHT;
    seed_color_reference(color);
    memset(s_mem + other, 0x6B, PITCH * HEIGHT);
    seed_depth_reference(ZETA_AT, z, stencil);
    clear(0xFF214365u);
    update_color_reference(color, 0xF0u, 0xFF214365u, 0, 0, WIDTH, HEIGHT);
    method(0x0210, other);
    setup_depth(ZETA_AT);
    set_clear_rect(2, 3, 10, 8);
    depth_clear(1, 0x12345678u);
    update_depth_reference(z, stencil, 1, 0x12345678u, 2, 3, 11, 9);
    flip();
    expect_no_error();
    check_color_reference(color);
    check_depth_reference(ZETA_AT, z, stencil);
    for (unsigned i = 0; i < PITCH * HEIGHT; i++)
        CHECK(s_mem[other + i] == 0x6Bu);
}

static void partial_mask_full_depth_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    seed_color_reference(color);
    seed_depth_reference(ZETA_AT, z, stencil);
    setup_depth(ZETA_AT);
    set_clear_rect(0, 0, WIDTH - 1u, HEIGHT - 1u);
    method(0x1D90, 0xA1B2C3D4u);
    depth_clear(0xA1u, 0x654321FFu);
    update_color_reference(color, 0xA0u, 0xA1B2C3D4u, 0, 0, WIDTH, HEIGHT);
    update_depth_reference(z, stencil, 1, 0x654321FFu, 0, 0, WIDTH, HEIGHT);
    flip();
    expect_no_error();
    check_color_reference(color);
    check_depth_reference(ZETA_AT, z, stencil);
}

static void partial_restart_test(void)
{
    uint32_t color[HEIGHT][WIDTH], z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    for (unsigned pass = 0; pass < 2; pass++) {
        seed_color_reference(color);
        seed_depth_reference(ZETA_AT, z, stencil);
        setup_depth(ZETA_AT);
        set_clear_rect(1, 2, 12, 9);
        method(0x1D90, 0x12345678u);
        depth_clear(0x53u, 0x789ABC65u);
        update_color_reference(color, 0x50u, 0x12345678u, 1, 2, 13, 10);
        update_depth_reference(z, stencil, 3, 0x789ABC65u, 1, 2, 13, 10);
        flip();
        expect_no_error();
        check_color_reference(color);
        check_depth_reference(ZETA_AT, z, stencil);
        if (!pass) {
            bw_metal_backend_stop();
            float depth;
            uint8_t st;
            CHECK(!bw_metal_test_read_depth(ZETA_AT, 0, 0, &depth, &st));
            CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
            expect_no_error();
        }
    }
}

static void check_depth(uint32_t address, uint32_t value, uint8_t stencil)
{
    const uint32_t locations[][2] = {{0, 0}, {WIDTH - 1u, HEIGHT - 1u}, {4, 3}};
    for (unsigned i = 0; i < sizeof locations / sizeof locations[0]; i++) {
        float actual = -1;
        uint8_t actual_stencil = 0;
        CHECK(bw_metal_test_read_depth(address, locations[i][0], locations[i][1],
                                       &actual, &actual_stencil));
        CHECK(fabsf(actual - (float)value / 16777215.0f) < 0.000001f);
        CHECK(actual_stencil == stencil);
    }
}

static void depth_clear_test(void)
{
    float z;
    uint8_t stencil;
    memset(s_mem + ZETA_AT, 0xA5, PITCH * HEIGHT);
    setup_depth(ZETA_AT);
    depth_clear(3, 0x4567895Au);
    expect_no_error();
    check_depth(ZETA_AT, 0x456789u, 0x5Au);
    CHECK(pixel(0, 0) == 0xA5A5A5A5u);

    depth_clear(1, 0xABCDEF11u);
    expect_no_error();
    check_depth(ZETA_AT, 0xABCDEFu, 0x5Au);
    depth_clear(2, 0x111111C4u);
    expect_no_error();
    check_depth(ZETA_AT, 0xABCDEFu, 0xC4u);

    setup_depth(ZETA2_AT);
    depth_clear(1, 0x12345600u);
    CHECK(!bw_metal_test_read_depth(ZETA2_AT, 0, 0, &z, &stencil));
    depth_clear(2, 0x65432137u);
    expect_no_error();
    check_depth(ZETA2_AT, 0x123456u, 0x37u);
    check_depth(ZETA_AT, 0xABCDEFu, 0xC4u);

    setup_depth(ZETA3_AT);
    depth_clear(2, 0xFFFFFF42u);
    CHECK(!bw_metal_test_read_depth(ZETA3_AT, 0, 0, &z, &stencil));
    depth_clear(1, 0x00000000u);
    check_depth(ZETA3_AT, 0, 0x42u);
    depth_clear(1, 0xFFFFFF00u);
    check_depth(ZETA3_AT, 0xFFFFFFu, 0x42u);

    setup_depth(ZETA_AT);
    method(0x1D90, 0xFF214365u);
    depth_clear(0xF3u, 0x789ABC65u);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF214365u);
    CHECK(pixel(WIDTH - 1u, HEIGHT - 1u) == 0xFF214365u);
    check_depth(ZETA_AT, 0x789ABCu, 0x65u);
    check_depth(ZETA2_AT, 0x123456u, 0x37u);
    for (unsigned i = 0; i < PITCH * HEIGHT; i++)
        CHECK(s_mem[ZETA_AT + i] == 0xA5u);

    bw_metal_backend_stop();
    CHECK(!bw_metal_test_read_depth(ZETA_AT, 0, 0, &z, &stencil));
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    CHECK(!bw_metal_test_read_depth(ZETA_AT, 0, 0, &z, &stencil));
    expect_no_error();
}

static void depth_draw_test(void)
{
    float z;
    uint8_t stencil;
    setup_depth(ZETA_AT);
    depth_clear(3, 0xC000003Cu);
    clear(0xFF010203u);
    method(0x030C, 1);
    method(0x0354, 0x201u);
    method(0x035C, 1);

    triangle_z(0xFF804020u, 0.5f);
    draw(3);
    triangle_z(0xFF20A060u, 0.8f);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF010203u);
    CHECK(pixel(4, 3) == 0xFF804020u);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - 0.5f) < 0.000001f && stencil == 0x3Cu);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 0, 0, &z, &stencil));
    CHECK(fabsf(z - (float)0xC00000u / 16777215.0f) < 0.000001f &&
          stencil == 0x3Cu);
}

static void polygon_offset_test(int mode)
{
    const int biased = mode == 1;
    float z;
    uint8_t stencil;
    setup_depth(ZETA_AT);
    depth_clear(3, 0xC000003Cu);
    clear(0xFF010203u);
    method(0x030C, 1);
    method(0x0354, 0x201u);
    method(0x035C, 1);
    triangle_z(0xFF804020u, 0.5f);
    draw(3);
    method(0x0338, mode ? 1u : 0u);
    method_float(0x0384, mode == 2 ? 0.0f : -0.25f);
    method_float(0x0388, mode == 2 ? 0.0f : -1.0f);
    triangle_z(0xFF20A060u, 0.5f);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == (biased ? 0xFF20A060u : 0xFF804020u));
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK((biased ? z < 0.5f : fabsf(z - 0.5f) < 0.000001f) &&
          stencil == 0x3Cu);
}

static void stencil_draw_test(void)
{
    float z;
    uint8_t stencil;
    setup_depth(ZETA_AT);
    depth_clear(3, 0x8000003Cu);
    clear(0xFF010203u);
    method(0x030C, 0);
    method(0x035C, 0);
    method(0x032C, 1);
    method(0x0360, 0x0Fu);
    method(0x0364, 0x207u);
    method(0x0368, 0x5Au);
    method(0x036C, 0xFFu);
    method(0x0370, 0x1E00u);
    method(0x0374, 0x1E00u);
    method(0x0378, 0x1E01u);
    triangle(0xFF804020u);
    draw(3);

    method(0x0360, 0);
    method(0x0364, 0x202u);
    method(0x0368, 0x0Au);
    method(0x036C, 0x0Fu);
    method(0x0378, 0x1E00u);
    triangle(0xFF20A060u);
    draw(3);
    method(0x0368, 0x0Bu);
    triangle(0xFF2040A0u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF010203u);
    CHECK(pixel(4, 3) == 0xFF20A060u);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - (float)0x800000u / 16777215.0f) < 0.000001f &&
          stencil == 0x3Au);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 0, 0, &z, &stencil));
    CHECK(stencil == 0x3Cu);
}

static void depth_unbound_test(void)
{
    uint8_t before[PITCH * HEIGHT];
    memcpy(before, s_mem + COLOR_AT, sizeof before);
    setup_depth(0);
    depth_clear(3, 0x12345678u);
    expect_no_error();
    CHECK(memcmp(before, s_mem + COLOR_AT, sizeof before) == 0);
    method(0x1D90, 0xFF214365u);
    depth_clear(0xF3u, 0xABCDEF55u);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF214365u);
}

static void depth_failure_test(const char *which)
{
    uint8_t before[PITCH * HEIGHT];
    memcpy(before, s_mem + COLOR_AT, sizeof before);
    setup_depth((!strcmp(which, "depth-address") ||
                 !strcmp(which, "depth-invalid-combined") ||
                 !strcmp(which, "depth-invalid-partial")) ? MEM_BYTES - 4u
                : (!strcmp(which, "depth-color-alias") ||
                   !strcmp(which, "depth-pending-color-alias")) ? COLOR_AT
                : ZETA_AT);
    if (!strcmp(which, "depth-format"))
        method(0x0208, 0x0118u);
    else if (!strcmp(which, "depth-pitch"))
        method(0x020C, ((WIDTH * 4u - 4u) << 16) | PITCH);
    else if (!strcmp(which, "depth-pending-color-alias")) {
        clear(0xFF010203u);
        method(0x0210, COLOR_AT + PITCH * HEIGHT);
    } else if (!strcmp(which, "depth-unknown-flags")) {
        depth_clear(0x04u, 0xABCDEF55u);
        expect_error("clear flags", before);
        return;
    } else if (!strcmp(which, "depth-invalid-combined") ||
               !strcmp(which, "depth-invalid-partial")) {
        if (!strcmp(which, "depth-invalid-partial"))
            set_clear_rect(2, 3, 9, 8);
        method(0x1D90, 0xFF010203u);
        depth_clear(0xF3u, 0xABCDEF55u);
        expect_error("depth/stencil surface guest-memory span", before);
        return;
    } else if (!strcmp(which, "depth-cache-limit")) {
        for (unsigned i = 0; i < 32; i++) {
            method(0x0214, 0x26000u + i * 0x400u);
            depth_clear(3, 0x12345678u);
            expect_no_error();
        }
        method(0x0214, 0x26000u + 32u * 0x400u);
    } else if (!strcmp(which, "depth-overlap") || !strcmp(which, "depth-reinterpret") ||
               !strcmp(which, "depth-texture") || !strcmp(which, "depth-color-after") ||
               !strcmp(which, "depth-color-after-empty")) {
        depth_clear(3, 0x12345678u);
        expect_no_error();
        if (!strcmp(which, "depth-overlap"))
            method(0x0214, ZETA_AT + 4u);
        else if (!strcmp(which, "depth-reinterpret"))
            method(0x020C, ((PITCH + 4u) << 16) | PITCH);
        else if (!strcmp(which, "depth-color-after") || !strcmp(which, "depth-color-after-empty")) {
            method(0x0210, ZETA_AT);
            if (!strcmp(which, "depth-color-after-empty"))
                set_clear_rect(WIDTH + 1u, 0, WIDTH + 3u, 3u);
            clear(0xFF010203u);
            expect_error("colour surface aliases a cleared depth/stencil", before);
            return;
        } else {
            setup_texture(ZETA_AT, 0x01010000u);
            quad();
            draw(6);
            expect_error("sampling a depth/stencil surface", before);
            return;
        }
    }
    depth_clear(3, 0xABCDEF55u);
    expect_error(!strcmp(which, "depth-format") ? "depth/stencil surface format"
                 : (!strcmp(which, "depth-address") || !strcmp(which, "depth-pitch"))
                     ? "depth/stencil surface guest-memory span"
                 : !strcmp(which, "depth-color-alias") ? "aliases the colour surface"
                 : !strcmp(which, "depth-pending-color-alias") ? "aliases a pending colour"
                 : !strcmp(which, "depth-overlap") ? "overlapping depth/stencil"
                 : !strcmp(which, "depth-reinterpret") ? "reinterpreting a depth/stencil"
                 : "depth/stencil surface cache is full", before);
}

static void extent_boundary_test(void)
{
    method(0x0200, 1u << 16);
    method(0x0204, 16384u << 16);
    method(0x020C, 4u);
    clear(0xFF214365u);
    flip();
    expect_no_error();
    uint32_t first, last;
    memcpy(&first, s_mem + COLOR_AT, sizeof first);
    memcpy(&last, s_mem + COLOR_AT + (16384u - 1u) * 4u, sizeof last);
    CHECK(first == 0xFF214365u && last == 0xFF214365u);
}

static void texture_boundary_test(void)
{
    for (unsigned y = 0; y < 16384u; y++)
        put32(TEX_AT + y * 4u, y < 8192u ? 0xFFFF0000u : 0xFF0000FFu);
    setup_texture(TEX_AT, 0x01010000u);
    method(0x1B10, 4u << 16);
    method(0x1B1C, (1u << 16) | 16384u);
    quad();
    for (unsigned i = 0; i < 6; i++) {
        int bottom = i == 2 || i == 4 || i == 5;
        put_float(UV_AT + i * 8u, 0.5f);
        put_float(UV_AT + i * 8u + 4u, bottom ? 16384.0f : 0.0f);
    }
    clear(0xFF010203u);
    draw(6);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0xFFFF0000u);
    CHECK(pixel(4, 8) == 0xFF0000FFu);
}

static void lifecycle_test(void)
{
    CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "already registered"));
    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    expect_no_error();
    clear(0xFF304050u);
    flip();
    expect_no_error();
    CHECK(pixel(3, 3) == 0xFF304050u);
    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    expect_no_error();
    clear(0xFF607080u);
    flip();
    expect_no_error();
    CHECK(pixel(3, 3) == 0xFF607080u);
}

static void reset_capture(void)
{
    s_event_count = 0;
    s_present_count = 0;
    s_present_va = s_present_pitch = s_present_pixel = s_present_aa = 0;
    s_present_probe_pixel = s_framebuffer_probe_pixel = 0;
    s_capture_probe = 0;
    s_capture_present = 1;
}

static void snapshot_test(int immediate, int preflip_remap, int rebind_aa)
{
    reset_capture();
    clear(0xFF214365u);
    if (preflip_remap)
        s_contig_high = COLOR_AT + 1;
    if (rebind_aa)
        method(0x0208, 0x2008);
    method(0x0210, COLOR_AT + PITCH * HEIGHT);
    method(0x020C, 0);
    if (immediate)
        method(0x0100, 0x300);
    else
        flip();
    expect_no_error();
    CHECK(s_present_count == 1);
    CHECK(s_present_va == COLOR_AT && s_present_pitch == PITCH && s_present_aa == 1);
    CHECK(s_present_pixel == 0xFF214365u);
    CHECK(pixel(0, 0) == 0xFF214365u);

    s_contig_high = 0;
    if (rebind_aa)
        method(0x0208, 0x0008);
    method(0x0210, COLOR_AT);
    method(0x020C, PITCH);
    clear(0xFF98A7B6u);
    if (immediate)
        method(0x0100, 0x300);
    else
        flip();
    expect_no_error();
    CHECK(s_present_count == 2 && s_present_pixel == 0xFF98A7B6u && s_ab_frame == 2);
}

static void seed_aa_color(uint32_t expected[HEIGHT][AA_WIDTH])
{
    memset(s_mem + COLOR_AT, 0xA5, AA_PITCH * HEIGHT);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++) {
            expected[y][x] = 0xA0000000u | (x << 16) | (y << 8) | (x + y);
            put32(COLOR_AT + y * AA_PITCH + x * 4u, expected[y][x]);
        }
}

static void check_aa_color(uint32_t expected[HEIGHT][AA_WIDTH])
{
    unsigned mismatches = 0;
    for (unsigned y = 0; y < HEIGHT; y++) {
        for (unsigned x = 0; x < AA_WIDTH; x++)
            if (aa_pixel(x, y) != expected[y][x])
                mismatches++;
        for (unsigned x = AA_WIDTH * 4; x < AA_PITCH; x++)
            if (s_mem[COLOR_AT + y * AA_PITCH + x] != 0xA5)
                mismatches++;
    }
    if (mismatches)
        fprintf(stderr, "AA colour reference mismatches: %u\n", mismatches);
    CHECK(mismatches == 0);
}

static void xrgb_aa_clear_test(void)
{
    uint32_t expected[HEIGHT][AA_WIDTH];
    setup_xrgb_aa_surface();
    seed_aa_color(expected);
    clear(0xD1214365u);
    flip();
    expect_no_error();
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++)
            expected[y][x] = 0x00214365u;
    check_aa_color(expected);

    for (uint32_t mask = 1; mask < 16; mask++) {
        seed_aa_color(expected);
        set_clear_rect(3, 2, 7, 6);
        method(0x1D90, 0xE13C5A79u);
        method(0x1D94, mask << 4);
        flip();
        expect_no_error();
        uint32_t bytes = ((mask & 1u) ? 0x00FF0000u : 0u) |
                         ((mask & 2u) ? 0x0000FF00u : 0u) |
                         ((mask & 4u) ? 0x000000FFu : 0u) |
                         ((mask & 8u) ? 0xFF000000u : 0u);
        for (unsigned y = 2; y < 7; y++)
            for (unsigned x = 6; x < 16; x++)
                expected[y][x] = (expected[y][x] & ~bytes) | (0x003C5A79u & bytes);
        check_aa_color(expected);
    }
    seed_aa_color(expected);
    set_clear_rect(WIDTH - 1, HEIGHT - 1, 0xFFFF, 0xFFFF);
    method(0x1D90, 0xE107296Bu);
    method(0x1D94, 0xF0);
    flip();
    expect_no_error();
    expected[HEIGHT - 1][AA_WIDTH - 2] = expected[HEIGHT - 1][AA_WIDTH - 1] = 0x0007296Bu;
    check_aa_color(expected);
}

static void xrgb_aa_depth_test(void)
{
    float z[HEIGHT][AA_WIDTH];
    uint8_t stencil[HEIGHT][AA_WIDTH];
    setup_xrgb_aa_surface();
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++)
            put32(ZETA_AT + y * AA_PITCH + x * 4u, ((0x102030u + x + y) << 8) | (x + y));
    method(0x0214, ZETA_AT);
    set_clear_rect(3, 2, 7, 6);
    depth_clear(3, 0x456789A7u);
    expect_no_error();
    CHECK(bw_metal_test_read_depth_surface(ZETA_AT, &z[0][0], &stencil[0][0],
                                           AA_WIDTH * HEIGHT));
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++) {
            int inside = x >= 6 && x < 16 && y >= 2 && y < 7;
            uint32_t expected_z = inside ? 0x456789u : 0x102030u + x + y;
            uint8_t expected_stencil = inside ? 0xA7u : (uint8_t)(x + y);
            CHECK(fabsf(z[y][x] - (float)expected_z / 16777215.0f) < 0.0000001f);
            CHECK(stencil[y][x] == expected_stencil);
        }
}

static void xrgb_aa_draw_test(void)
{
    static const struct { uint32_t src, dst, equation, mask; } cases[] = {
        {0x302, 0x303, 0x8006, 0x01010101},
        {0x304, 1,     0x8006, 0x01010101},
        {0x305, 0,     0x8006, 0x01010101},
        {0x308, 1,     0x8006, 0x01010101},
        {1,     0x304, 0x8006, 0x01010101},
        {1,     0x305, 0x8006, 0x01010101},
        {0x302, 0x303, 0x8007, 0x01010101},
        {0x302, 0x303, 0x8008, 0x01010101},
        {0x304, 1,     0x8006, 0x00010101},
    };
    const uint32_t source = 0x8064C832u, destination = 0xB0402080u;
    setup_xrgb_aa_surface();
    triangle(source);
    for (unsigned i = 0; i <= sizeof cases / sizeof cases[0]; i++) {
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = 0; x < AA_WIDTH; x++)
                put32(COLOR_AT + y * AA_PITCH + x * 4u, destination);
        uint32_t expected;
        if (i == 0) {
            method(0x0304, 0);
            method(0x0358, 0x01010101);
            expected = source & 0x00FFFFFFu;
        } else {
            const unsigned j = i - 1;
            blend_state(cases[j].src, cases[j].dst, cases[j].equation, 0);
            method(0x0358, cases[j].mask);
            expected = reference_blend(source, destination & 0x00FFFFFFu, 0,
                                       cases[j].src, cases[j].dst, cases[j].equation) &
                       0x00FFFFFFu;
            if (!(cases[j].mask & 0x01000000u))
                expected |= destination & 0xFF000000u;
        }
        draw(3);
        flip();
        expect_no_error();
        if (!color_near(aa_pixel(8, 3), expected, 1)) {
            fprintf(stderr, "AA draw case %u: expected %08x, got %08x\n",
                    i, expected, aa_pixel(8, 3));
            s_failed = 1;
        }
        CHECK(aa_pixel(0, 0) == destination);
    }
    method(0x0304, 0);
    for (unsigned mask = 0; mask < 16; mask++) {
        uint32_t mask_register = ((mask & 1u) ? 0x00000001u : 0u) |
                                 ((mask & 2u) ? 0x00000100u : 0u) |
                                 ((mask & 4u) ? 0x00010000u : 0u) |
                                 ((mask & 8u) ? 0x01000000u : 0u);
        uint32_t mask_bytes = ((mask & 1u) ? 0x000000FFu : 0u) |
                              ((mask & 2u) ? 0x0000FF00u : 0u) |
                              ((mask & 4u) ? 0x00FF0000u : 0u) |
                              ((mask & 8u) ? 0xFF000000u : 0u);
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = 0; x < AA_WIDTH; x++)
                put32(COLOR_AT + y * AA_PITCH + x * 4u, destination);
        method(0x0358, mask_register);
        draw(3);
        flip();
        expect_no_error();
        uint32_t expected = (destination & ~mask_bytes) | (source & mask_bytes & 0x00FFFFFFu);
        CHECK(aa_pixel(8, 3) == expected);
    }

    method(0x0358, 0x01010101);
    method(0x0208, 0x0108);
    method(0x020C, PITCH);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == source);
    setup_xrgb_aa_surface();
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(aa_pixel(8, 3) == (source & 0x00FFFFFFu));
}

static void seed_single_color(uint32_t expected[HEIGHT][WIDTH])
{
    memset(s_mem + COLOR_AT, 0xA5, PITCH * HEIGHT);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WIDTH; x++) {
            expected[y][x] = 0xA0000000u | (x << 16) | (y << 8) | (x + y);
            put32(COLOR_AT + y * PITCH + x * 4u, expected[y][x]);
        }
}

static void check_single_color(uint32_t expected[HEIGHT][WIDTH])
{
    unsigned mismatches = 0;
    for (unsigned y = 0; y < HEIGHT; y++) {
        for (unsigned x = 0; x < WIDTH; x++)
            if (pixel(x, y) != expected[y][x])
                mismatches++;
        for (unsigned x = WIDTH * 4; x < PITCH; x++)
            if (s_mem[COLOR_AT + y * PITCH + x] != 0xA5)
                mismatches++;
    }
    if (mismatches)
        fprintf(stderr, "Single-sample XRGB colour reference mismatches: %u\n", mismatches);
    CHECK(mismatches == 0);
}

static void xrgb_single_clear_test(void)
{
    uint32_t expected[HEIGHT][WIDTH];
    setup_xrgb_single_surface(COLOR_AT);
    seed_single_color(expected);
    clear(0xD1214365u);
    flip();
    expect_no_error();
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WIDTH; x++)
            expected[y][x] = 0x00214365u;
    check_single_color(expected);

    for (uint32_t mask = 1; mask < 16; mask++) {
        seed_single_color(expected);
        set_clear_rect(3, 2, 7, 6);
        method(0x1D90, 0xE13C5A79u);
        method(0x1D94, mask << 4);
        flip();
        expect_no_error();
        uint32_t bytes = ((mask & 1u) ? 0x00FF0000u : 0u) |
                         ((mask & 2u) ? 0x0000FF00u : 0u) |
                         ((mask & 4u) ? 0x000000FFu : 0u) |
                         ((mask & 8u) ? 0xFF000000u : 0u);
        for (unsigned y = 2; y < 7; y++)
            for (unsigned x = 3; x < 8; x++)
                expected[y][x] = (expected[y][x] & ~bytes) | (0x003C5A79u & bytes);
        check_single_color(expected);
    }

    seed_single_color(expected);
    set_clear_rect(WIDTH - 1, HEIGHT - 1, 0xFFFF, 0xFFFF);
    method(0x1D90, 0xE107296Bu);
    method(0x1D94, 0xF0);
    flip();
    expect_no_error();
    expected[HEIGHT - 1][WIDTH - 1] = 0x0007296Bu;
    check_single_color(expected);
}

static void xrgb_single_depth_clear_test(void)
{
    uint32_t z[HEIGHT][WIDTH];
    uint8_t stencil[HEIGHT][WIDTH];
    setup_xrgb_single_surface(COLOR_AT);
    method(0x0208, 0x0124u);
    method(0x020C, (PITCH << 16) | PITCH);
    method(0x0214, ZETA_AT);
    seed_depth_reference(ZETA_AT, z, stencil);
    set_clear_rect(2, 2, 7, 6);
    depth_clear(3, 0x456789A7u);
    expect_no_error();
    update_depth_reference(z, stencil, 3, 0x456789A7u, 2, 2, 8, 7);
    check_depth_reference(ZETA_AT, z, stencil);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xA5A5A5A5u);
}

static void xrgb_single_draw_test(void)
{
    static const struct { uint32_t src, dst, equation, mask; } cases[] = {
        {0x302, 0x303, 0x8006, 0x01010101},
        {0x304, 1,     0x8006, 0x01010101},
        {0x305, 0,     0x8006, 0x01010101},
        {0x308, 1,     0x8006, 0x01010101},
        {1,     0x304, 0x8006, 0x01010101},
        {1,     0x305, 0x8006, 0x01010101},
        {0x304, 1,     0x8006, 0x00010101},
    };
    const uint32_t source = 0x8064C832u, destination = 0xB0402080u;
    setup_xrgb_single_surface(COLOR_AT);
    triangle(source);
    for (unsigned i = 0; i <= sizeof cases / sizeof cases[0]; i++) {
        memset(s_mem + COLOR_AT, 0xA5, PITCH * HEIGHT);
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = 0; x < WIDTH; x++)
                put32(COLOR_AT + y * PITCH + x * 4u, destination);
        uint32_t expected;
        if (i == 0) {
            method(0x0304, 0);
            method(0x0358, 0x01010101);
            expected = source & 0x00FFFFFFu;
        } else {
            const unsigned j = i - 1;
            blend_state(cases[j].src, cases[j].dst, cases[j].equation, 0);
            method(0x0358, cases[j].mask);
            expected = reference_blend(source, destination & 0x00FFFFFFu, 0,
                                       cases[j].src, cases[j].dst, cases[j].equation) &
                       0x00FFFFFFu;
            if (!(cases[j].mask & 0x01000000u))
                expected |= destination & 0xFF000000u;
        }
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(expected, 1, "single-sample XRGB blend", i);
        CHECK(pixel(0, 0) == destination);
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = WIDTH * 4; x < PITCH; x++)
                CHECK(s_mem[COLOR_AT + y * PITCH + x] == 0xA5);
    }
    method(0x0304, 0);
    for (unsigned mask = 0; mask < 16; mask++) {
        uint32_t mask_register = ((mask & 1u) ? 0x00000001u : 0u) |
                                 ((mask & 2u) ? 0x00000100u : 0u) |
                                 ((mask & 4u) ? 0x00010000u : 0u) |
                                 ((mask & 8u) ? 0x01000000u : 0u);
        uint32_t mask_bytes = ((mask & 1u) ? 0x000000FFu : 0u) |
                              ((mask & 2u) ? 0x0000FF00u : 0u) |
                              ((mask & 4u) ? 0x00FF0000u : 0u) |
                              ((mask & 8u) ? 0xFF000000u : 0u);
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = 0; x < WIDTH; x++)
                put32(COLOR_AT + y * PITCH + x * 4u, destination);
        method(0x0358, mask_register);
        draw(3);
        flip();
        expect_no_error();
        uint32_t expected = (destination & ~mask_bytes) | (source & mask_bytes & 0x00FFFFFFu);
        CHECK(pixel(4, 3) == expected);
    }

    method(0x0358, 0x01010101);
    method(0x0208, 0x0108);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == source);
    setup_xrgb_single_surface(COLOR_AT);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == (source & 0x00FFFFFFu));
}

#define RC_WORD(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | \
                             ((uint32_t)(c) << 8) | (uint32_t)(d))

static void setup_dxt1_texture_stage(unsigned stage, uint32_t address,
                                     uint32_t color0, uint32_t color1, uint32_t selectors)
{
    uint32_t base = 0x1B00u + stage * 0x40u;
    put32(address, color0 | (color1 << 16));
    put32(address + 4, selectors);
    method(base, address);
    method(base + 4, (2u << 24) | (2u << 20) | (1u << 16) | (0x0Cu << 8) | (2u << 4));
    method(base + 8, 0x00030303u);
    method(base + 12, 1u << 30);
    method(base + 20, (2u << 24) | (6u << 16));
    method(0x1744 + stage * 4u, UV_AT);
    method(0x1784 + stage * 4u, 2 | (2 << 4) | (8 << 8));
}

static void setup_dxt1_texture(uint32_t color0, uint32_t color1, uint32_t selectors)
{
    setup_dxt1_texture_stage(0, TEX_AT, color0, color1, selectors);
}

static void setup_dxt1_cube_texture_stage(unsigned stage, uint32_t address,
                                          const uint16_t colors[6])
{
    uint32_t base = 0x1B00u + stage * 0x40u;
    for (unsigned face = 0; face < 6; face++) {
        put32(address + face * 128u, colors[face]);
        put32(address + face * 128u + 4u, 0);
    }
    method(base, address);
    method(base + 4, (2u << 24) | (2u << 20) | (1u << 16) |
                     (0x0Cu << 8) | (2u << 4) | 4u);
    method(base + 8, 0x00030303u);
    method(base + 12, 1u << 30);
    method(base + 20, (2u << 24) | (6u << 16));
}

static void setup_combiner(const Nv2aCombiner *rc)
{
    for (unsigned i = 0; i < 8; i++) {
        method(0x0AC0 + i * 4u, rc->color_icw[i]);
        method(0x0260 + i * 4u, rc->alpha_icw[i]);
        method(0x1E40 + i * 4u, rc->color_ocw[i]);
        method(0x0AA0 + i * 4u, rc->alpha_ocw[i]);
        method(0x0A60 + i * 4u, rc->factor0[i]);
        method(0x0A80 + i * 4u, rc->factor1[i]);
    }
    method(0x0288, rc->final0);
    method(0x028C, rc->final1);
    method(0x1E20, rc->final_c0);
    method(0x1E24, rc->final_c1);
    method(0x1E70, rc->stage_program);
    method(0x1E60, rc->control);
}

static Nv2aCombiner synthetic_combiner(void)
{
    Nv2aCombiner rc = {0};
    rc.color_icw[0] = RC_WORD(4, 8, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x18, 0, 0);
    rc.color_ocw[0] = 12u << 4;
    rc.alpha_ocw[0] = 12u << 4;
    rc.final0 = RC_WORD(0, 0, 0, 12);
    rc.final1 = RC_WORD(0, 0, 0x1C, 0x80);
    rc.stage_program = rc.control = 1;
    return rc;
}

static uint32_t reference_combiner_with_secondary(const Nv2aCombiner *rc, uint32_t vertex,
                                                   uint32_t secondary, uint32_t texel)
{
    float v0[4], v1[4], fog[4] = {0}, t[4][4] = {{0}}, out[4];
    nv2a_rc_unpack(vertex, v0);
    nv2a_rc_unpack(secondary, v1);
    nv2a_rc_unpack(texel, t[0]);
    for (unsigned i = 1; i < 4; i++)
        t[i][3] = 1.0f;
    nv2a_rc_eval(rc, v0, v1, fog, (const float (*)[4])t, out);
    return ((uint32_t)lroundf(out[3] * 255) << 24) |
           ((uint32_t)lroundf(out[0] * 255) << 16) |
           ((uint32_t)lroundf(out[1] * 255) << 8) |
            (uint32_t)lroundf(out[2] * 255);
}

static uint32_t reference_combiner(const Nv2aCombiner *rc, uint32_t vertex, uint32_t texel)
{
    return reference_combiner_with_secondary(rc, vertex, 0, texel);
}

static void extended_basic_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    const uint32_t source = 0x8064C832u;
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(source);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), reference_combiner(&rc, source, 0xFFFF0000u), 1));
    CHECK(pixel(0, 0) == 0xFF102030u);
}

#define OCEAN_MARKER_REPEAT_COUNT 4096u

static uint8_t s_ocean_marker_seen[40];
static BwXWaterDraw s_water_draw_seen[40];
static BwXWaterConstants s_water_constants_seen[40];
static unsigned s_ocean_marker_seen_count;

static void ocean_marker_probe_draw(const Nv2aSurface *surface, const BwXBatch *batch)
{
    CHECK(surface && batch && s_ocean_marker_seen_count < sizeof s_ocean_marker_seen);
    if (batch && s_ocean_marker_seen_count < sizeof s_ocean_marker_seen) {
        s_ocean_marker_seen[s_ocean_marker_seen_count] = batch->draw_marker;
        s_water_draw_seen[s_ocean_marker_seen_count] = batch->water;
        s_water_constants_seen[s_ocean_marker_seen_count] = batch->water_constants;
        s_ocean_marker_seen_count++;
    }
}

static void check_ocean_marker_counts(unsigned long received, unsigned long scopes,
                                      unsigned long rejected)
{
    unsigned long actual_received = 0, actual_scopes = 0, actual_rejected = 0;
    bw_ocean_marker_test_counts(&actual_received, &actual_scopes, &actual_rejected);
    CHECK(actual_received == received);
    CHECK(actual_scopes == scopes);
    CHECK(actual_rejected == rejected);
}

static void check_water_marker_semantics(const unsigned long pass_scopes[3],
                                         const unsigned long view_begins[4],
                                         const unsigned long view_ends[4])
{
    unsigned long actual_pass_scopes[3] = {0};
    unsigned long actual_view_begins[4] = {0};
    unsigned long actual_view_ends[4] = {0};

    bw_water_marker_test_semantics(actual_pass_scopes, actual_view_begins,
                                   actual_view_ends);
    for (unsigned i = 0; i < 3; i++)
        CHECK(actual_pass_scopes[i] == pass_scopes[i]);
    for (unsigned i = 0; i < 4; i++) {
        CHECK(actual_view_begins[i] == view_begins[i]);
        CHECK(actual_view_ends[i] == view_ends[i]);
    }
}

static void reset_ocean_audit_capture(void)
{
    memset(s_ocean_audit_hashes, 0, sizeof s_ocean_audit_hashes);
    memset(s_ocean_audit_mismatches, 0, sizeof s_ocean_audit_mismatches);
    s_ocean_audit_count = 0;
}

static void ocean_fingerprint_test(void)
{
    static const BwXBackend probe = {.draw = ocean_marker_probe_draw};
    Nv2aRenderState rs_a = {0}, rs_b;
    Nv2aCombiner rc_a = synthetic_combiner(), rc_b;
    BwXVertex vertex_a = {0}, vertex_b = {0};
    BwXBatch a = {0}, b;
    uint32_t program_a[2][4] = {
        {0x10203040u, 0x50607080u, 0x90A0B0C0u, 0xD0E0F000u},
        {0x01020304u, 0x05060708u, 0x090A0B0Cu, 0x00000001u}
    };
    uint32_t program_b[2][4];
    uint64_t baseline;

    rs_a.blend_src = 0x0302u;
    rs_a.blend_dst = 0x0303u;
    rs_a.color_mask = 0x01010101u;
    rs_a.zeta_va = 0x10000u;
    rs_a.depth_min = 0.125f;
    rs_a.depth_max = 0.875f;
    rs_b = rs_a;
    rs_b.zeta_va = 0x20000u;
    rc_b = rc_a;
    a.vertices = &vertex_a;
    a.count = 3;
    a.state = &rs_a;
    a.rc = &rc_a;
    a.tex_valid[0] = 1;
    a.tex_normalized[0] = 1;
    a.tex[0].offset = 0x30000u;
    a.tex[0].width = 64;
    a.tex[0].height = 32;
    a.tex[0].pitch = 256;
    a.tex[0].color = 0x0Cu;
    a.tex[0].addr_u = 1;
    a.tex[0].addr_v = 3;
    a.tex[0].levels = 4;
    a.tex[0].filter = 0x04060000u;
    a.tex_border[0] = 0xFF102030u;
    a.fogc[0] = 0.25f;
    a.fogc[1] = 0.5f;
    a.fogc[2] = 0.75f;
    a.clip_plane_mode = 3;
    a.dot_rgbmapping = 0x1234u;
    a.other_stage_input = 0x5678u;
    b = a;
    b.vertices = &vertex_b;
    b.count = 99;
    b.state = &rs_b;
    b.rc = &rc_b;
    b.tex[0].offset = 0x3F000u;
    memcpy(program_b, program_a, sizeof program_b);

    baseline = bw_ocean_fingerprint_test_hash(
        &a, (const uint32_t (*)[4])program_a, 2);
    CHECK(baseline == bw_ocean_fingerprint_test_hash(
        &a, (const uint32_t (*)[4])program_a, 2));
    CHECK(baseline == bw_ocean_fingerprint_test_hash(
        &b, (const uint32_t (*)[4])program_b, 2));
    rs_b.blend_enable = 1;
    CHECK(baseline != bw_ocean_fingerprint_test_hash(
        &b, (const uint32_t (*)[4])program_b, 2));
    rs_b = rs_a;
    rc_b.final0 ^= 1u;
    CHECK(baseline != bw_ocean_fingerprint_test_hash(
        &b, (const uint32_t (*)[4])program_b, 2));
    rc_b = rc_a;
    b.tex[0].filter ^= 0x10000u;
    CHECK(baseline != bw_ocean_fingerprint_test_hash(
        &b, (const uint32_t (*)[4])program_b, 2));
    b.tex[0].filter = a.tex[0].filter;
    program_b[0][0] ^= 1u;
    CHECK(baseline != bw_ocean_fingerprint_test_hash(
        &b, (const uint32_t (*)[4])program_b, 2));
    memcpy(program_b, program_a, sizeof program_b);

    reset_ocean_audit_capture();
    bw_ocean_fingerprint_test_scope_reset();
    a.draw_marker = BW_X_DRAW_MARKER_OCEAN;
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 0);
    s_audit_enabled = 1;
    a.draw_marker = BW_X_DRAW_MARKER_NONE;
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 0);
    a.draw_marker = BW_X_DRAW_MARKER_OCEAN;
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 2);
    CHECK(s_ocean_audit_hashes[0] == s_ocean_audit_hashes[1]);
    CHECK(!s_ocean_audit_mismatches[0] && !s_ocean_audit_mismatches[1]);
    rs_a.blend_enable = 1;
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 3 && s_ocean_audit_mismatches[2]);
    bw_ocean_fingerprint_test_scope_reset();
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 4 && !s_ocean_audit_mismatches[3]);
    a.draw_marker = BW_X_DRAW_MARKER_NONE;
    bw_ocean_fingerprint_test_collect(&a, (const uint32_t (*)[4])program_a, 2);
    CHECK(s_ocean_audit_count == 4);

    reset_ocean_audit_capture();
    setup_combiner(&rc_a);
    triangle(0xFFFFFFFFu);
    bw_backend_ext_register(&probe);
    draw(3);
    CHECK(s_ocean_audit_count == 0);
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    CHECK(s_ocean_audit_count == 2);
    CHECK(s_ocean_audit_hashes[0] == s_ocean_audit_hashes[1]);
    method(0x0304, 1);
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    CHECK(s_ocean_audit_count == 3);
    CHECK(s_ocean_audit_hashes[2] != s_ocean_audit_hashes[1]);
    draw(3);
    CHECK(s_ocean_audit_count == 3);
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    flip();
    draw(3);
    CHECK(s_ocean_audit_count == 3);
    CHECK(!s_ocean_audit_mismatches[0] && !s_ocean_audit_mismatches[1]
          && !s_ocean_audit_mismatches[2]);
    check_ocean_marker_counts(4, 3, 1);
    bw_backend_ext_register(NULL);
    s_audit_enabled = 0;
}

static void ocean_marker_batches_test(void)
{
    static const BwXBackend probe = {.draw = ocean_marker_probe_draw};
    Nv2aCombiner rc = synthetic_combiner();
    const unsigned long repeated = OCEAN_MARKER_REPEAT_COUNT;

    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    for (unsigned slot = 147; slot <= 189; slot += 42) {
        method(0x1EA4, slot);
        for (unsigned i = 0; i < 4; i++)
            method_float(0x0B80 + i * 4u, (float)slot + 0.25f * i);
    }
    bw_backend_ext_register(&probe);

    draw(3);
    for (unsigned i = 0; i < OCEAN_MARKER_REPEAT_COUNT; i++)
        method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    check_ocean_marker_counts(repeated, 0, 0);
    draw(3);
    draw(3);
    check_ocean_marker_counts(repeated, 1, 0);

    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    flip();
    draw(3);
    check_ocean_marker_counts(repeated + 1, 1, 1);

    method(0x0100, BW_DRAW_MARKER_MAKE(BW_DRAW_MARKER_OP_OCEAN_DRAW, 2));
    draw(3);
    check_ocean_marker_counts(repeated + 2, 1, 2);

    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    method(0x0100, BW_DRAW_MARKER_MAKE(BW_DRAW_MARKER_OP_OCEAN_DRAW, 2));
    draw(3);
    check_ocean_marker_counts(repeated + 4, 1, 3);

    method(0x0100, BW_DRAW_MARKER_MAKE(BW_DRAW_MARKER_OP_OCEAN_DRAW, 2));
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    check_ocean_marker_counts(repeated + 6, 1, 5);

    method(0x17FC, 5);
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    method(0x1810, 2u << 24);
    method(0x17FC, 0);
    check_ocean_marker_counts(repeated + 7, 1, 6);

    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    method(0x17FC, 0);
    draw(3);
    check_ocean_marker_counts(repeated + 8, 1, 7);

    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    method(0x17FC, 5);
    method(0x17FC, 0);
    draw(3);
    check_ocean_marker_counts(repeated + 9, 2, 8);

    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    draw(3);
    check_ocean_marker_counts(repeated + 10, 3, 8);

    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(2));
    method(0x0100, BW_DRAW_MARKER_WATER_REFLECTION);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_FOAM);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_LIT);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_END(2));
    method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW_LEGACY);
    draw(3);
    check_ocean_marker_counts(repeated + 16, 7, 8);

    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(1));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    draw(3);
    draw(3);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    draw(3);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_LIT));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_LIT));
    method(0x0100, BW_DRAW_MARKER_WATER_END(1));
    check_ocean_marker_counts(repeated + 24, 12, 8);

    method(0x0100, BW_DRAW_MARKER_MAKE(
        BW_DRAW_MARKER_OP_WATER_EVENT,
        BW_DRAW_MARKER_WATER_ARG_VERSION(
            2, BW_DRAW_MARKER_WATER_LIT_DRAW, 0)));
    draw(3);
    check_ocean_marker_counts(repeated + 25, 12, 9);

    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(1));
    method(0x0100, BW_DRAW_MARKER_WATER_END(2));
    draw(3);
    check_ocean_marker_counts(repeated + 27, 12, 10);

    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(3));
    method(0x0100, BW_DRAW_MARKER_WATER_REFLECTION);
    method(0x0100, BW_DRAW_MARKER_WATER_END(3));
    draw(3);
    check_ocean_marker_counts(repeated + 30, 12, 11);

    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    draw(3);
    check_ocean_marker_counts(repeated + 32, 12, 12);

    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    draw(3);
    check_ocean_marker_counts(repeated + 34, 12, 13);

    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    flip();
    draw(3);
    check_ocean_marker_counts(repeated + 35, 12, 14);

    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(0));
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_LIT));
    method(0x0100, BW_DRAW_MARKER_WATER_END(0));
    draw(3);
    check_ocean_marker_counts(repeated + 38, 12, 15);

    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    method(0x0100, BW_DRAW_MARKER_WATER_LIT);
    draw(3);
    check_ocean_marker_counts(repeated + 40, 12, 16);

    CHECK(s_ocean_marker_seen_count == 29);
    for (unsigned i = 0; i < s_ocean_marker_seen_count; i++) {
        static const BwXWaterConstants none;
        const BwXWaterConstants *c = &s_water_constants_seen[i];
        if (s_water_draw_seen[i].pass == BW_X_WATER_PASS_NONE)
            CHECK(!memcmp(c, &none, sizeof none));
        else
            for (unsigned j = 0; j < 4; j++)
                CHECK(c->light[j] == 147.0f + 0.25f * j &&
                      c->ripple[j] == 189.0f + 0.25f * j);
    }
    CHECK(s_ocean_marker_seen[0] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[1] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_ocean_marker_seen[2] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[3] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[4] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[5] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[6] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[7] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[8] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[9] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[10] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_ocean_marker_seen[11] == BW_X_DRAW_MARKER_NONE);
    CHECK(s_ocean_marker_seen[12] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_water_draw_seen[12].version == BW_X_WATER_SEMANTIC_VERSION);
    CHECK(s_water_draw_seen[12].pass == BW_X_WATER_PASS_REFLECTION);
    CHECK(s_water_draw_seen[12].view == 2);
    CHECK(s_ocean_marker_seen[13] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_water_draw_seen[13].pass == BW_X_WATER_PASS_FOAM);
    CHECK(s_water_draw_seen[13].view == 2);
    CHECK(s_ocean_marker_seen[14] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_water_draw_seen[14].pass == BW_X_WATER_PASS_LIT);
    CHECK(s_water_draw_seen[14].view == 2);
    CHECK(s_ocean_marker_seen[15] == BW_X_DRAW_MARKER_OCEAN);
    CHECK(s_water_draw_seen[15].pass == BW_X_WATER_PASS_LIT);
    CHECK(s_water_draw_seen[15].view == BW_X_WATER_VIEW_UNKNOWN);
    for (unsigned i = 16; i <= 18; i++) {
        CHECK(s_ocean_marker_seen[i] == BW_X_DRAW_MARKER_OCEAN);
        CHECK(s_water_draw_seen[i].pass == BW_X_WATER_PASS_REFLECTION);
        CHECK(s_water_draw_seen[i].view == 1);
    }
    for (unsigned i = 19; i <= 20; i++) {
        CHECK(s_ocean_marker_seen[i] == BW_X_DRAW_MARKER_OCEAN);
        CHECK(s_water_draw_seen[i].pass == BW_X_WATER_PASS_FOAM);
        CHECK(s_water_draw_seen[i].view == 1);
    }
    for (unsigned i = 21; i < s_ocean_marker_seen_count; i++)
        CHECK(s_ocean_marker_seen[i] == BW_X_DRAW_MARKER_NONE);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    method(0x17FC, 5);
    method(0x17FC, 0);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    check_ocean_marker_counts(repeated + 42, 13, 16);
    {
        const unsigned long pass_scopes[3] = {5, 5, 3};
        const unsigned long view_begins[4] = {1, 2, 1, 1};
        const unsigned long view_ends[4] = {0, 1, 1, 0};
        check_water_marker_semantics(pass_scopes, view_begins, view_ends);
    }
    bw_backend_ext_register(NULL);
}

static void ocean_marker_retail_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    const uint32_t source = 0x8064C832u;
    uint32_t unmarked, marked;
    uint32_t after_marked;

    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(source);
    reset_ocean_audit_capture();
    s_audit_enabled = 1;
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    unmarked = pixel(4, 3);
    CHECK(s_ocean_audit_count == 0);

    clear(0xFF102030u);
    for (unsigned i = 0; i < OCEAN_MARKER_REPEAT_COUNT; i++)
        method(0x0100, BW_DRAW_MARKER_OCEAN_DRAW);
    draw(3);
    flip();
    expect_no_error();
    marked = pixel(4, 3);
    CHECK(s_ocean_audit_count == 1);

    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    after_marked = pixel(4, 3);
    CHECK(marked == unmarked);
    CHECK(after_marked == unmarked);
    CHECK(s_ocean_audit_count == 1);
    s_audit_enabled = 0;
}

static void extended_texture_cache_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    uint64_t uploads = bw_metal_test_texture_upload_count();
    setup_dxt1_texture(0xF800u, 0, 0);
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);

    clear(0xFF102030u);
    draw(3);
    draw(3);
    CHECK(bw_metal_test_texture_upload_count() == uploads + 1u);
    flip();
    expect_no_error();
    check_pixel_near(0xFFFF0000u, 1, "cached texture first frame", 0);

    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(bw_metal_test_texture_upload_count() == uploads + 1u);
    check_pixel_near(0xFFFF0000u, 1, "cached texture unchanged frame", 0);

    put32(TEX_AT, 0x07E0u);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(bw_metal_test_texture_upload_count() == uploads + 2u);
    check_pixel_near(0xFF00FF00u, 1, "cached texture invalidation", 0);
}

static void xrgb_single_extended_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    setup_xrgb_single_surface(COLOR_AT);
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(0x80C86432u);
    clear(0xFF204060u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0x00C80000u, 1));

    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WIDTH; x++)
            put32(COLOR_AT + y * PITCH + x * 4u, 0xA0204060u);
    blend_state(0x304, 1, 0x8006, 0);
    method(0x0358, 0x00010101u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0xA0204060u);

    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WIDTH; x++)
            put32(COLOR_AT + y * PITCH + x * 4u, 0xA0204060u);
    blend_state(0x305, 0, 0x8006, 0);
    method(0x0358, 0x01010101u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0x00C80000u, 1));
    CHECK(pixel(0, 0) == 0xA0204060u);
}

static void xrgb_single_rejection_test(const char *which)
{
    uint8_t before[PITCH * HEIGHT];
    const char *expected = "unsupported colour surface";
    memcpy(before, s_mem + COLOR_AT, sizeof before);
    reset_capture();
    setup_xrgb_single_surface(COLOR_AT);
    if (!strcmp(which, "xrgb-single-reject-default-layout"))
        method(0x0208, 0x0004);
    else if (!strcmp(which, "xrgb-single-reject-swizzled"))
        method(0x0208, 0x0204);
    else if (!strcmp(which, "xrgb-single-reject-fixed-one"))
        method(0x0208, 0x0105);
    else if (!strcmp(which, "xrgb-single-reject-2d-aa"))
        method(0x0208, 0x2104);
    else if (!strcmp(which, "xrgb-single-reject-pitch")) {
        method(0x020C, WIDTH * 4u - 4u);
        expected = "surface guest-memory span";
    } else if (!strcmp(which, "xrgb-single-reject-origin")) {
        method(0x0200, (WIDTH << 16) | 1u);
        expected = "surface clip origin";
    } else if (!strcmp(which, "xrgb-single-reject-unmapped")) {
        method(0x0210, MEM_BYTES - 4u);
        expected = "surface guest-memory span";
    } else if (!strcmp(which, "xrgb-single-reject-incomplete-rect")) {
        method(0x1D98, 0);
        expected = "incomplete clear rectangle";
    } else if (!strcmp(which, "xrgb-single-reject-depth")) {
        clear(0xFF102030u);
        triangle(0xFFFFFFFFu);
        method(0x0214, ZETA_AT);
        method(0x030C, 1);
        method(0x0354, 0x207u);
        draw(3);
        expected = "unsupported depth/stencil surface format";
    } else {
        CHECK(0 && "unknown single-sample XRGB rejection test");
        return;
    }
    if (strcmp(which, "xrgb-single-reject-depth"))
        clear(0xFF102030u);
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), expected));
    flip();
    CHECK(s_present_count == 0 && s_framebuffer_info_count == 0 && s_ab_frame == 0);
    CHECK(memcmp(before, s_mem + COLOR_AT, sizeof before) == 0);
}

static void extended_combiner_test(void)
{
    const uint32_t source = 0x8050A0C0u;
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);
    triangle(source);

    rc.color_icw[0] = RC_WORD(4, 8, 0x24, 0x28);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x18, 0x34, 0x38);
    rc.color_ocw[0] = (12u << 4) | 13u;
    rc.alpha_ocw[0] = (12u << 4) | 13u;
    rc.final0 = RC_WORD(0x14, 12, 13, 0);
    rc.final1 = RC_WORD(0, 0, 0x1D, 0x80);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), reference_combiner(&rc, source, 0xFFFF00FFu), 1));

    /* Alpha must read the pre-stage R0 blue, not the RGB output just written. */
    rc.color_icw[0] = RC_WORD(4, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(12, 0x20, 0, 0);
    rc.color_ocw[0] = rc.alpha_ocw[0] = 12u << 4;
    rc.final0 = RC_WORD(0, 0, 0, 12);
    rc.final1 = RC_WORD(0, 0, 0x1C, 0x80);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), reference_combiner(&rc, source, 0xFFFF00FFu), 1));
    CHECK(color_near(pixel(4, 3), source & 0x00FFFFFFu, 1));

    /* Sum routing and final-stage addition both clamp independently. */
    rc.color_icw[0] = RC_WORD(4, 0x20, 4, 0x20);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0x14, 0x20);
    rc.color_ocw[0] = rc.alpha_ocw[0] = 12u << 8;
    rc.final0 = RC_WORD(0x14, 12, 0, 8);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), reference_combiner(&rc, source, 0xFFFF00FFu), 1));

    /* R0 alpha starts at texture zero's alpha before the general stage. */
    rc.color_icw[0] = RC_WORD(4, 0x1C, 0, 0);
    rc.alpha_icw[0] = 0;
    rc.color_ocw[0] = 12u << 4;
    rc.alpha_ocw[0] = 0;
    rc.final0 = RC_WORD(0, 0, 0, 12);
    rc.final1 = RC_WORD(0, 0, 0x1C, 0x80);
    setup_combiner(&rc);
    setup_dxt1_texture(0x001Fu, 0xF800u, 0);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0xFF50A0C0u, 1));

    put32(TEX_AT + 4, 0xFFFFFFFFu);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0);
}

static void extended_multistage_combiner_test(void)
{
    const uint32_t source = 0x9F4F91BCu, texel = 0xFFFF00FFu;
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);
    triangle(source);
    rc.color_icw[0] = RC_WORD(4, 8, 0x24, 0x28);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x18, 0x34, 0x38);
    rc.color_ocw[0] = rc.alpha_ocw[0] = (12u << 4) | 13u;
    for (unsigned i = 1; i < 8; i++) {
        if (i & 1u) {
            rc.color_icw[i] = RC_WORD(12, 0x20, 13, 0x20);
            rc.alpha_icw[i] = RC_WORD(12, 0x20, 0x1D, 0x20);
            rc.color_ocw[i] = rc.alpha_ocw[i] = 12u << 8;
        } else {
            rc.color_icw[i] = RC_WORD(12, 0x24, 13, 0x28);
            rc.alpha_icw[i] = RC_WORD(0x1C, 0x34, 0x1D, 0x38);
            rc.color_ocw[i] = rc.alpha_ocw[i] = (13u << 4) | 12u;
        }
    }
    for (unsigned count = 1; count <= 8; count++) {
        rc.control = count;
        setup_combiner(&rc);
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(reference_combiner(&rc, source, texel), 1,
                         "multiple combiner stages", count);
    }
}

static void check_extended_combiner(const Nv2aCombiner *rc, uint32_t source,
                                    const char *description, unsigned variant)
{
    setup_combiner(rc);
    triangle(source);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(reference_combiner(rc, source, 0xFFFF00FFu), 1,
                     description, variant);
}

static void extended_combiner_mappings_test(void)
{
    const uint32_t source = 0x7F354A59u;
    const uint32_t output_maps[] = {0, 0x08, 0x10, 0x18, 0x20, 0x30};
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);

    rc.control = 2;
    rc.color_ocw[0] = rc.alpha_ocw[0] = 12u << 4;
    rc.color_ocw[1] = rc.alpha_ocw[1] = 12u << 4;
    for (unsigned map = 0; map < 8; map++) {
        rc.color_icw[0] = RC_WORD((map << 5) | 4u, 0x20, 0, 0);
        rc.alpha_icw[0] = RC_WORD((map << 5) | 0x14u, 0x20, 0, 0);
        for (unsigned negate = 0; negate < 2; negate++) {
            rc.color_icw[1] = RC_WORD((negate ? 0xE0u : 0xC0u) | 12u, 0x20, 0, 0);
            rc.alpha_icw[1] = RC_WORD((negate ? 0xE0u : 0xC0u) | 0x1Cu, 0x20, 0, 0);
            check_extended_combiner(&rc, source, "general input mapping", map * 2 + negate);
        }
    }

    rc = synthetic_combiner();
    rc.color_icw[0] = RC_WORD(4, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0, 0);
    for (unsigned map = 0; map < 8; map++) {
        rc.final0 = RC_WORD(0, 0, 0, (map << 5) | 12u);
        rc.final1 = RC_WORD(0, 0, (map << 5) | 0x1Cu, 0x80);
        check_extended_combiner(&rc, source, "final input mapping", map);
    }

    rc = synthetic_combiner();
    rc.control = 2;
    rc.color_icw[0] = RC_WORD(4, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0, 0);
    rc.color_ocw[1] = rc.alpha_ocw[1] = 12u << 4;
    for (unsigned map = 0; map < sizeof output_maps / sizeof output_maps[0]; map++) {
        rc.color_ocw[0] = rc.alpha_ocw[0] = (12u << 4) | (output_maps[map] << 12);
        for (unsigned negate = 0; negate < 2; negate++) {
            rc.color_icw[1] = RC_WORD((negate ? 0xE0u : 0xC0u) | 12u, 0x20, 0, 0);
            rc.alpha_icw[1] = RC_WORD((negate ? 0xE0u : 0xC0u) | 0x1Cu, 0x20, 0, 0);
            check_extended_combiner(&rc, source, "output mapping", map * 2 + negate);
        }
    }
}

static void extended_combiner_operations_test(void)
{
    const uint32_t source = 0x7F354A59u;
    const uint32_t mux_sources[] = {0x00354A59u, 0x7F354A59u,
                                    0x80354A59u, 0xFF354A59u};
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);

    rc.color_icw[0] = RC_WORD(4, 8, 0x24, 8);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0, 0);
    rc.final0 = RC_WORD(0, 0, 13, 12);
    for (unsigned flags = 0; flags < 4; flags++) {
        rc.color_ocw[0] = (12u << 4) | 13u | (flags << 12);
        check_extended_combiner(&rc, source, "dot product", flags);
    }

    rc = synthetic_combiner();
    rc.control = 2;
    rc.color_icw[0] = RC_WORD(4, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0, 0);
    rc.color_icw[1] = RC_WORD(4, 0x20, 0x24, 0x20);
    rc.alpha_icw[1] = RC_WORD(0x14, 0x20, 0x34, 0x20);
    rc.color_ocw[1] = rc.alpha_ocw[1] = (12u << 8) | (4u << 12);
    for (unsigned select = 0; select < 2; select++) {
        rc.control = 2u | (select << 8);
        for (unsigned value = 0; value < sizeof mux_sources / sizeof mux_sources[0]; value++)
            check_extended_combiner(&rc, mux_sources[value], "mux", select * 4 + value);
    }

    rc = synthetic_combiner();
    rc.color_icw[0] = RC_WORD(4, 0x20, 0x24, 0x20);
    rc.color_ocw[0] = (12u << 4) | 13u | (0xC0u << 12);
    rc.alpha_ocw[0] = 0;
    for (unsigned dest = 12; dest <= 13; dest++) {
        rc.final1 = RC_WORD(0, 0, 0x10u | dest, 0x80);
        check_extended_combiner(&rc, source, "blue to alpha", dest);
    }
    rc.alpha_ocw[0] = 12u << 4;
    rc.final1 = RC_WORD(0, 0, 0x1C, 0x80);
    check_extended_combiner(&rc, source, "alpha overrides blue to alpha", 0);
}

static void extended_combiner_constants_test(void)
{
    const uint32_t source = 0x7F354A59u;
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);

    rc.control = 2;
    rc.factor0[0] = 0xC0804020u;
    rc.factor1[0] = 0x8040A060u;
    rc.factor0[1] = 0x4070C0D0u;
    rc.factor1[1] = 0xE0D05090u;
    rc.color_icw[1] = RC_WORD(1, 2, 0, 0);
    rc.alpha_icw[1] = RC_WORD(0x11, 0x12, 0, 0);
    rc.color_ocw[1] = rc.alpha_ocw[1] = 12u << 4;
    for (unsigned flags = 0; flags < 4; flags++) {
        rc.control = 2u | ((flags & 1u) << 12) | ((flags & 2u) << 15);
        check_extended_combiner(&rc, source, "per-stage constants", flags);
    }

    rc = synthetic_combiner();
    rc.color_icw[0] = RC_WORD(4, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x14, 0x20, 0, 0);
    rc.final_c0 = 0x80904020u;
    rc.final_c1 = 0x6040A070u;
    rc.final0 = RC_WORD(0x11, 1, 2, 12);
    rc.final1 = RC_WORD(0, 0, 0x12, 0x80);
    check_extended_combiner(&rc, source, "final constants", 0);

    for (unsigned flags = 0; flags < 8; flags++) {
        rc.final0 = RC_WORD(0, 0, 0, 14);
        rc.final1 = RC_WORD(0, 0, 0x1C, flags << 5);
        check_extended_combiner(&rc, source, "final sum", flags);
    }
    rc.final0 = RC_WORD(0, 0, 0, 15);
    rc.final1 = RC_WORD(1, 2, 0x1C, 0x80);
    check_extended_combiner(&rc, source, "final product", 0);
    rc.final1 = RC_WORD(14, 1, 0x1C, 0x80);
    check_extended_combiner(&rc, source, "sum feeding final product", 0);

    rc.final0 = rc.final1 = 0;
    check_extended_combiner(&rc, source, "no final combiner", 0);
}

static void extended_combiner_secondary_test(void)
{
    const uint32_t source = 0x7F354A59u, secondary = 0xA04060C0u;
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {
        .vertices = vertices, .count = 3, .state = &state, .rc = &rc,
        .tex = {{.offset = TEX_AT, .width = 4, .height = 4, .color = 0x0C,
                 .addr_u = 3, .addr_v = 3, .levels = 1,
                 .filter = (2u << 24) | (6u << 16)}},
        .tex_valid = {1}, .tex_normalized = {1},
    };
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    setup_dxt1_texture(0xF81Fu, 0x07E0u, 0);
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = vertices[i].tc[0][3] = 1.0f;
        nv2a_rc_unpack(source, vertices[i].d0);
        nv2a_rc_unpack(secondary, vertices[i].d1);
    }

    rc.color_icw[0] = RC_WORD(5, 0x20, 0, 0);
    rc.alpha_icw[0] = RC_WORD(0x15, 0x20, 0, 0);
    for (unsigned flags = 0; flags < 8; flags++) {
        rc.final0 = RC_WORD(0, 0, 0, 14);
        rc.final1 = RC_WORD(0, 0, 0x1C, flags << 5);
        clear(0xFF102030u);
        bw_metal_test_draw_extended(&surface, &batch);
        flip();
        expect_no_error();
        check_pixel_near(reference_combiner_with_secondary(&rc, source, secondary, 0xFFFF00FFu),
                         1, "secondary and final sum", flags);
    }
}

static void extended_fog_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {
        .vertices = vertices, .count = 3, .state = &state, .rc = &rc,
        .fogc = {0xE8 / 255.0f, 0x80 / 255.0f, 0x49 / 255.0f, 0.0f},
    };
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    rc.stage_program = 0;
    rc.final0 = RC_WORD(0, 0, 0, 3);
    rc.final1 = RC_WORD(0, 0, 0x13, 0x80);
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        vertices[i].fog = 0.75f;
        vertices[i].pad[0] = 0.25f;
    }
    method(0x02A4, 1);
    method(0x029C, 0x2601);
    method(0x02A8, 0xFF4980E8u);
    method_float(0x09C0, 1.0f);
    method_float(0x09C4, 1.0f);
    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(0x40E88049u, 1, "extended fog", 0);
}

static void extended_passthrough_stage_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    setup_dxt1_texture_stage(0, TEX_AT, 0xF800u, 0, 0);
    setup_dxt1_texture_stage(1, TEX_AT + 8u, 0x07E0u, 0, 0);
    for (unsigned stage = 0; stage < 2; stage++) {
        batch.tex[stage] = (Nv2aTexture){
            .offset = TEX_AT + stage * 8u, .width = 4, .height = 4, .color = 0x0Cu,
            .addr_u = 3, .addr_v = 3, .levels = 1,
            .filter = (2u << 24) | (6u << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
    }
    rc.stage_program = 0x00021021u;
    rc.final0 = RC_WORD(0, 0, 0, 10);
    rc.final1 = RC_WORD(0, 0, 0x1A, 0x80);
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        vertices[i].tc[0][3] = vertices[i].tc[1][3] = 1.0f;
        vertices[i].tc[2][0] = 1.5f;
        vertices[i].tc[2][1] = 0.5f;
        vertices[i].tc[2][2] = -0.5f;
        vertices[i].tc[2][3] = 0.25f;
    }
    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(0x40FF8000u, 1, "pass-through texture stage", 0);
}

static void extended_texture_stages_test(void)
{
    const uint32_t colors[4] = {0xFFFF00FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFF0000FFu};
    const uint32_t bc1[4] = {0xF81Fu, 0x07E0u, 0xF800u, 0x001Fu};
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    for (unsigned stage = 0; stage < 4; stage++) {
        uint32_t address = TEX_AT + stage * 8u;
        setup_dxt1_texture_stage(stage, address, bc1[stage], 0, 0);
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = 4, .height = 4, .color = 0x0C,
            .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
    }
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        nv2a_rc_unpack(0x7F354A59u, vertices[i].d0);
        for (unsigned stage = 0; stage < 4; stage++)
            vertices[i].tc[stage][3] = 1.0f;
    }

    for (unsigned mask = 0; mask < 16; mask++) {
        rc.stage_program = 0;
        for (unsigned stage = 0; stage < 4; stage++) {
            batch.tex_valid[stage] = !!(mask & (1u << stage));
            for (unsigned i = 0; i < 3; i++)
                vertices[i].tc[stage][3] = batch.tex_valid[stage] ? 1.0f : 0.0f;
            if (batch.tex_valid[stage])
                rc.stage_program |= 1u << (stage * 5u);
        }
        for (unsigned stage = 0; stage < 4; stage++) {
            uint32_t expected = (mask & (1u << stage)) ? colors[stage] : 0xFF000000u;
            rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
            rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
            clear(0xFF102030u);
            bw_metal_test_draw_extended(&surface, &batch);
            flip();
            expect_no_error();
            check_pixel_near(expected, 1, "texture stages", mask * 4u + stage);
        }
    }

    rc.stage_program = 1u | (1u << 5) | (1u << 10) | (1u << 15);
    for (unsigned stage = 1; stage < 4; stage++)
        setup_dxt1_texture_stage(stage, TEX_AT + stage * 8u, 0xF800u, 0x07E0u, 0x44444444u);
    for (unsigned stage = 1; stage < 4; stage++) {
        rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
        rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
        for (unsigned sample = 0; sample < 2; sample++) {
            for (unsigned i = 0; i < 3; i++) {
                for (unsigned coord = 1; coord < 4; coord++) {
                    vertices[i].tc[coord][0] = 0.125f;
                    vertices[i].tc[coord][1] = 0.125f;
                    vertices[i].tc[coord][3] = 1.0f;
                }
                if (sample) {
                    vertices[i].tc[stage][0] = 0.75f;
                    vertices[i].tc[stage][1] = 0.25f;
                    vertices[i].tc[stage][3] = 2.0f;
                }
            }
            clear(0xFF102030u);
            bw_metal_test_draw_extended(&surface, &batch);
            flip();
            expect_no_error();
            check_pixel_near(sample ? 0xFF00FF00u : 0xFFFF0000u, 1,
                             "stage projective coordinates", stage * 2u + sample);
        }
    }

    setup_dxt1_texture_stage(1, TEX_AT + 8u, 0xF800u, 0x07E0u, 0x44444444u);
    rc.stage_program = 1u << 5;
    rc.final0 = RC_WORD(0, 0, 0, 9);
    rc.final1 = RC_WORD(0, 0, 0x19, 0x80);
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    method(0x1748, UV_AT + 0x100u);
    method(0x1788, 2 | (4 << 4) | (16 << 8));
    for (unsigned sample = 0; sample < 2; sample++) {
        for (unsigned i = 0; i < 3; i++) {
            put_float(UV_AT + 0x100u + i * 16u, sample ? 0.75f : 0.125f);
            put_float(UV_AT + 0x104u + i * 16u, sample ? 0.25f : 0.125f);
            put_float(UV_AT + 0x108u + i * 16u, 0.0f);
            put_float(UV_AT + 0x10Cu + i * 16u, sample ? 2.0f : 1.0f);
        }
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(sample ? 0xFF00FF00u : 0xFFFF0000u, 1,
                         "executor projective texture stage", sample);
    }
    rc.stage_program = 0;
    rc.final0 = RC_WORD(0, 0, 0, 8);
    rc.final1 = RC_WORD(0, 0, 0x18, 0x80);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF000000u, 1, "executor inactive texture stages", 0);
}

static void setup_dxt_alpha_texture_stage(unsigned stage, uint32_t address, uint32_t format)
{
    for (unsigned block = 0; block < 4; block++) {
        uint8_t *data = s_mem + address + block * 16u;
        if (format == 0x0Eu) {
            put32(address + block * 16u, 0x76543210u);
            put32(address + block * 16u + 4u, 0xFEDCBA98u);
        } else {
            uint64_t selectors = 0;
            data[0] = block & 1u ? 30u : 230u;
            data[1] = block & 1u ? 220u : 40u;
            for (unsigned i = 0; i < 16; i++)
                selectors |= (uint64_t)(i & 7u) << (3u * i);
            for (unsigned i = 0; i < 6; i++)
                data[2 + i] = (uint8_t)(selectors >> (8u * i));
        }
        uint32_t color0 = block & 1u ? 0xF800u : 0x07E0u;
        uint32_t color1 = block & 1u ? 0x001Fu : 0xF800u;
        put32(address + block * 16u + 8u, color0 | (color1 << 16));
        put32(address + block * 16u + 12u, 0xE4E4E4E4u);
    }
    uint32_t base = 0x1B00u + stage * 0x40u;
    method(base, address);
    method(base + 4, (3u << 24) | (3u << 20) | (1u << 16) |
                      (format << 8) | (2u << 4));
    method(base + 8, 0x00030303u);
    method(base + 12, 1u << 30);
    method(base + 20, (2u << 24) | (6u << 16));
}

static void setup_swizzled_texture_stage(unsigned stage, uint32_t address, uint32_t format,
                                         uint32_t base_width, uint32_t base_height,
                                         uint32_t levels, int solid_levels)
{
    const uint32_t rgb565[4] = {0xF800u, 0x07E0u, 0x001Fu, 0xFFFFu};
    const uint32_t argb[4] = {0x20FF0000u, 0x8000FF00u, 0xC00000FFu, 0xFFFFFFFFu};
    uint32_t width = base_width, height = base_height, cursor = address;
    uint32_t bpp = format == 0x05u ? 2u : 4u, log_width = 0, log_height = 0;
    for (uint32_t n = base_width; n > 1u; n >>= 1) log_width++;
    for (uint32_t n = base_height; n > 1u; n >>= 1) log_height++;
    for (uint32_t level = 0; level < levels; level++) {
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                uint32_t offset = cursor + swizzle_offset(x, y, width, height) * bpp;
                if (bpp == 2u) {
                    uint16_t value = solid_levels ? (uint16_t)rgb565[level]
                        : (uint16_t)((((x * 3u + y * 5u) & 31u) << 11) |
                                     (((x * 7u + y * 9u) & 63u) << 5) |
                                     ((x * 11u + y * 2u) & 31u));
                    memcpy(s_mem + offset, &value, sizeof value);
                } else {
                    uint32_t value = solid_levels ? argb[level]
                        : (((x * 19u + y * 13u + 17u) & 255u) << 24) |
                          (((x * 29u + y * 3u + 11u) & 255u) << 16) |
                          (((x * 7u + y * 31u + 23u) & 255u) << 8) |
                           ((x * 37u + y * 5u + 41u) & 255u);
                    put32(offset, value);
                }
            }
        }
        cursor += width * height * bpp;
        width = width > 1u ? width / 2u : 1u;
        height = height > 1u ? height / 2u : 1u;
    }
    uint32_t base = 0x1B00u + stage * 0x40u;
    method(base, address);
    method(base + 4u, (log_height << 24) | (log_width << 20) | (levels << 16) |
                      (format << 8) | (2u << 4));
    method(base + 8u, 0x00030303u);
    method(base + 12u, (1u << 30) | ((levels - 1u) << 6));
    method(base + 20u, (2u << 24) | (6u << 16));
}

static uint32_t average_argb(uint32_t a, uint32_t b)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift < 32; shift += 8)
        result |= ((((a >> shift) & 255u) + ((b >> shift) & 255u) + 1u) / 2u) << shift;
    return result;
}

static void extended_dot_reflection_test(void)
{
    static const uint16_t diffuse_faces[6] = {
        0xF800u, 0x07E0u, 0x001Fu, 0xFFFFu, 0xFFE0u, 0x07FFu
    };
    static const uint16_t specular_faces[6] = {
        0xF81Fu, 0x07FFu, 0xFFE0u, 0x001Fu, 0xF800u, 0x07E0u
    };
    Nv2aCombiner rc = synthetic_combiner();
    rc.stage_program = 1u | (0x11u << 5) | (0x0Bu << 10) | (0x0Cu << 15);
    rc.final0 = RC_WORD(0, 0, 0, 10);
    rc.final1 = RC_WORD(0, 0, 0x1A, 0x80);

    setup_dxt1_texture_stage(0, TEX_AT, 0xF800u, 0, 0);
    setup_dxt1_texture_stage(1, TEX_AT + 0x100u, 0xFFFFu, 0, 0);
    setup_dxt1_cube_texture_stage(2, TEX_AT + 0x1000u, diffuse_faces);
    setup_dxt1_cube_texture_stage(3, TEX_AT + 0x2000u, specular_faces);
    setup_combiner(&rc);
    method(0x1E74, 0);
    method(0x1E78, 0);
    triangle(0xFFFFFFFFu);

    const float coordinates[3][4] = {
        {0.0f, 1.0f, 0.0f, 0.0f},
        {1.0f, 0.0f, 0.0f, 1.0f},
        {0.0f, 0.0f, 0.0f, 0.0f},
    };
    for (unsigned stage = 1; stage < 4; stage++) {
        uint32_t address = UV_AT + stage * 0x100u;
        method(0x1744 + stage * 4u, address);
        method(0x1784 + stage * 4u, 2 | (4 << 4) | (16 << 8));
        for (unsigned vertex_index = 0; vertex_index < 3; vertex_index++)
            for (unsigned component = 0; component < 4; component++)
                put_float(address + vertex_index * 16u + component * 4u,
                          coordinates[stage - 1u][component]);
    }

    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF0000FFu, 1, "diffuse cube +Y", 0);

    method(0x1E78, 1u << 16);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF00FF00u, 1, "dot prior-stage input", 0);

    method(0x1E78, 0);
    method(0x1E74, 0x111u);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF00FF00u, 1, "dot RGB mapping", 0);

    method(0x1E74, 0);
    method(0x0288, RC_WORD(0, 0, 0, 11));
    method(0x028C, RC_WORD(0, 0, 0x1B, 0x80));
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFFFFFF00u, 1, "specular reflected cube +Y", 0);

    method(0x1E74, 0x111u);
    method(0x1E78, 0x00210000u);
    method(0x0288, RC_WORD(0, 0, 0, 10));
    method(0x028C, RC_WORD(0, 0, 0x1A, 0x80));
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF00FF00u, 1, "retail diffuse dot state", 0);

    method(0x0288, RC_WORD(0, 0, 0, 11));
    method(0x028C, RC_WORD(0, 0, 0x1B, 0x80));
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFFFF00FFu, 1, "retail specular dot state", 0);
}

/* One tile of each ocean pass as the title sets it up (the register words are
 * its own), with synthetic textures: a flat ripple map, white foam and an
 * all-green sky. */
typedef struct {
    Nv2aRenderState state;
    Nv2aCombiner rc;
    BwXVertex vertices[3];
    BwXBatch batch;
} WaterTile;

static void water_combiner(Nv2aCombiner *rc, unsigned pass)
{
    static const uint32_t lit[6][4] = {
        {0x44480000u, 0, 0x820C0u, 0}, {0x48CC206Au, 0x58DC307Au, 0x10D00u, 0x10D00u},
        {0xCD490000u, 0, 0x820D0u, 0}, {0x0D0D0000u, 0x1D1D1010u, 0xD0u, 0xD0u},
        {0x0D0D0000u, 0x1D1D1010u, 0xD0u, 0xD0u}, {0xC10CC20Du, 0, 0xC00u, 0},
    };
    memset(rc, 0, sizeof *rc);
    rc->control = pass == BW_X_WATER_PASS_LIT ? 0x11106u : 0x11101u;
    rc->final0 = pass == BW_X_WATER_PASS_LIT ? 0xF01u : 0x130E0300u;
    rc->final1 = pass == BW_X_WATER_PASS_LIT ? 0x0C1B1580u : 0x1C80u;
    if (pass == BW_X_WATER_PASS_LIT) {
        rc->stage_program = 0x21081u;
        for (unsigned i = 0; i < 6; i++) {
            rc->color_icw[i] = lit[i][0];
            rc->alpha_icw[i] = lit[i][1];
            rc->color_ocw[i] = lit[i][2];
            rc->alpha_ocw[i] = lit[i][3];
        }
        rc->final_c0 = 0x40203040u;                 /* ambient */
        rc->factor0[5] = 0xFF405060u;               /* diffuse */
        rc->factor1[5] = 0xFFFFFFFFu;               /* the sun */
    } else if (pass == BW_X_WATER_PASS_REFLECTION) {
        rc->stage_program = 0x62E21u;
        rc->color_icw[0] = 0xCBD40000u;
        rc->alpha_icw[0] = 0xD4301010u;
        rc->color_ocw[0] = rc->alpha_ocw[0] = 0xC0u;
    } else {
        rc->stage_program = 0x21u;
        rc->color_icw[0] = rc->alpha_icw[0] = 0xC8C4D9D4u;
        rc->color_ocw[0] = rc->alpha_ocw[0] = 0xC00u;
    }
}

static void water_textures(unsigned pass)
{
    static const uint16_t sky[6] = {
        0x07E0u, 0x07E0u, 0x07E0u, 0x07E0u, 0x07E0u, 0x07E0u
    };
    setup_swizzled_texture_stage(pass == BW_X_WATER_PASS_FOAM, TEX_AT, 0x06u, 4, 4, 1, 1);
    for (unsigned i = 0; i < 16; i++)
        put32(TEX_AT + i * 4u, 0xFF8080FFu);
    if (pass == BW_X_WATER_PASS_FOAM)
        setup_dxt1_texture_stage(0, TEX_AT + 0x400u, 0xFFFFu, 0, 0);
    for (unsigned stage = 2; pass == BW_X_WATER_PASS_REFLECTION && stage < 4; stage++)
        setup_dxt1_cube_texture_stage(stage, TEX_AT + 0x1000u, sky);
}

static void water_tile(WaterTile *tile, unsigned pass, unsigned view)
{
    static const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    static const float lit[4][4] = {
        {0.5f, 0.5f, 0, 1}, {0.5f, 0.5f, 1, 1}, {0.25f, 0.25f, 0.5f, 1}, {0, 0, 0, 1},
    };
    static const float reflection[4][4] = {     /* tangent to world, eye overhead */
        {0.5f, 0.5f, 0, 1}, {1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 1},
    };
    static const float foam[4][4] = {
        {0.5f, 0.5f, 0, 1}, {0.5f, 0.5f, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1},
    };
    const uint32_t filter = (2u << 24) | (6u << 16);
    const float (*tc)[4] = pass == BW_X_WATER_PASS_LIT ? lit
                         : pass == BW_X_WATER_PASS_REFLECTION ? reflection : foam;
    memset(tile, 0, sizeof *tile);
    tile->state = (Nv2aRenderState){
        .blend_enable = 1, .blend_src = 0x302u, .blend_dst = 0x303u,
        .blend_eq = 0x8006u, .alpha_test_enable = 1, .alpha_func = 0x206u,
        .alpha_ref = 4, .color_mask = 0x01010101u, .depth_max = 1.0f,
    };
    water_combiner(&tile->rc, pass);
    BwXBatch *b = &tile->batch;
    *b = (BwXBatch){
        .vertices = tile->vertices, .count = 3, .state = &tile->state, .rc = &tile->rc,
        .fogc = {0.96f, 0.98f, 0.98f, 0}, .draw_marker = BW_X_DRAW_MARKER_OCEAN,
        .dot_rgbmapping = pass == BW_X_WATER_PASS_REFLECTION ? 0x111u : 0,
        .water = {.version = BW_X_WATER_SEMANTIC_VERSION, .pass = (uint8_t)pass,
                  .view = (uint8_t)view},
        .water_constants = {.light = {0.6f, 0, 0.8f, 0},
                            .ripple = {0.109375f, 0.25f, 1.5f, 0.109375f}},
    };
    unsigned ripple_stage = pass == BW_X_WATER_PASS_FOAM ? 1u : 0u;
    b->tex[ripple_stage] = (Nv2aTexture){
        .offset = TEX_AT, .width = 4, .height = 4, .color = 0x06u,
        .addr_u = 3, .addr_v = 3, .levels = 1, .filter = filter,
    };
    b->tex_valid[ripple_stage] = b->tex_normalized[ripple_stage] = 1;
    if (pass == BW_X_WATER_PASS_FOAM) {
        b->tex[0] = b->tex[1];
        b->tex[0].offset = TEX_AT + 0x400u;
        b->tex[0].color = 0x0Cu;
        b->tex_valid[0] = b->tex_normalized[0] = 1;
    }
    for (unsigned stage = 2; pass == BW_X_WATER_PASS_REFLECTION && stage < 4; stage++) {
        b->tex[stage] = (Nv2aTexture){
            .offset = TEX_AT + 0x1000u, .width = 4, .height = 4, .color = 0x0Cu,
            .addr_u = 3, .addr_v = 3, .levels = 1, .filter = filter,
        };
        b->tex_valid[stage] = b->tex_normalized[stage] = b->tex_cube[stage] = 1;
    }
    for (unsigned i = 0; i < 3; i++) {
        BwXVertex *v = &tile->vertices[i];
        v->x = xy[i][0];
        v->y = xy[i][1];
        v->z = 0.5f;
        v->rhw = v->fog = v->pad[0] = 1.0f;
        /* the light straight up for the lit pass, thin cover for the foam */
        v->d0[0] = v->d0[1] = pass == BW_X_WATER_PASS_LIT ? 0.5f : 0.1f;
        v->d0[2] = pass == BW_X_WATER_PASS_LIT ? 1.0f : 0.1f;
        v->d0[3] = pass == BW_X_WATER_PASS_FOAM ? 0.1f : 0.5f;
        v->d1[3] = 1.0f;
        memcpy(v->tc, tc, sizeof v->tc);
    }
}

static void water_tile_all(WaterTile *tile, float *component, float value)
{
    ptrdiff_t at = component - (float *)&tile->vertices[0];
    for (unsigned i = 0; i < 3; i++)
        ((float *)&tile->vertices[i])[at] = value;
}

static void water_tile_draw(const WaterTile *tile)
{
    static const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    water_textures(tile->rc.stage_program == 0x21081u ? BW_X_WATER_PASS_LIT
                   : tile->rc.stage_program == 0x62E21u ? BW_X_WATER_PASS_REFLECTION
                                                        : BW_X_WATER_PASS_FOAM);
    bw_metal_test_draw_extended(&surface, &tile->batch);
}

/* Draws a view's three passes and returns a covered pixel. */
static uint32_t water_view(uint32_t background, unsigned view, int marked,
                           void (*edit)(WaterTile *tile, unsigned pass))
{
    clear(background);
    for (unsigned pass = BW_X_WATER_PASS_LIT; pass <= BW_X_WATER_PASS_FOAM; pass++) {
        WaterTile tile;
        water_tile(&tile, pass, view);
        if (edit)
            edit(&tile, pass);
        if (!marked) {
            memset(&tile.batch.water, 0, sizeof tile.batch.water);
            tile.batch.draw_marker = BW_X_DRAW_MARKER_NONE;
        }
        water_tile_draw(&tile);
    }
    flip();
    expect_no_error();
    return pixel(4, 3);
}

/* The lit tile that opens a view, kept clear of the pixel the tests look at. */
static void water_opening_tile(WaterTile *tile, unsigned view)
{
    water_tile(tile, BW_X_WATER_PASS_LIT, view);
    for (unsigned i = 0; i < 3; i++) {
        tile->vertices[i].x = 12.0f + tile->vertices[i].x * 0.125f;
        tile->vertices[i].y = 6.0f + tile->vertices[i].y * 0.125f;
    }
}

/* Draws one pass on its own over a background, in a view that is open. */
static uint32_t water_pass(uint32_t background, WaterTile *tile)
{
    if (tile->batch.water.pass != BW_X_WATER_PASS_LIT) {
        WaterTile first;
        water_opening_tile(&first, tile->batch.water.view);
        memcpy(first.batch.water_constants.light, tile->batch.water_constants.light,
               sizeof first.batch.water_constants.light);
        clear(background);
        water_tile_draw(&first);
    } else {
        clear(background);
    }
    water_tile_draw(tile);
    flip();
    expect_no_error();
    return pixel(4, 3);
}

static unsigned channel(uint32_t color, unsigned shift) { return (color >> shift) & 0xFFu; }

static void check_water_counts(uint64_t enhanced, uint64_t fallback)
{
    uint64_t actual_enhanced = 0, actual_fallback = 0;
    bw_metal_test_realistic_water_counts(&actual_enhanced, &actual_fallback);
    if (actual_enhanced != enhanced || actual_fallback != fallback)
        fprintf(stderr, "water counts %llu/%llu, expected %llu/%llu\n",
                (unsigned long long)actual_enhanced, (unsigned long long)actual_fallback,
                (unsigned long long)enhanced, (unsigned long long)fallback);
    CHECK(actual_enhanced == enhanced && actual_fallback == fallback);
}

static void realistic_water_test(void)
{
    const uint32_t dark = 0xFF102030u, light = 0xFFE0D0C0u, black = 0xFF000000u;
    WaterTile tile;
    uint32_t retail = water_view(dark, 0, 0, NULL), a, b;
    check_water_counts(0, 0);
    a = water_view(dark, 0, 1, NULL);
    CHECK(!color_near(a, retail, 8));
    check_water_counts(3, 0);
    CHECK(water_view(dark, 0, 0, NULL) == retail);
    check_water_counts(3, 0);

    /* The lit pass is solid where the title's is. */
    water_tile(&tile, BW_X_WATER_PASS_LIT, 0);
    a = water_pass(dark, &tile);
    CHECK(water_pass(light, &tile) == a);
    /* A boat's shadow darkens it, and so does losing the highlight. */
    water_tile(&tile, BW_X_WATER_PASS_LIT, 0);
    water_tile_all(&tile, &tile.vertices[0].tc[3][3], 0.0f);
    b = water_pass(dark, &tile);
    CHECK(channel(b, 8) + 8u < channel(a, 8));
    water_tile(&tile, BW_X_WATER_PASS_LIT, 0);
    water_tile_all(&tile, &tile.vertices[0].tc[1][0], 1.0f);     /* eye at the horizon */
    water_tile_all(&tile, &tile.vertices[0].tc[1][2], 0.5f);
    b = water_pass(dark, &tile);
    CHECK(channel(b, 8) + 4u < channel(a, 8));

    /* The sky shows little from overhead and strongly towards the horizon. */
    water_tile(&tile, BW_X_WATER_PASS_REFLECTION, 0);
    a = water_pass(black, &tile);
    CHECK(channel(a, 8) >= 2u && channel(a, 8) <= 12u);
    water_tile_all(&tile, &tile.vertices[0].tc[1][3], 0.995f);
    water_tile_all(&tile, &tile.vertices[0].tc[3][3], 0.0999f);
    a = water_pass(black, &tile);
    CHECK(channel(a, 8) >= 124u && channel(a, 8) <= 144u);
    CHECK(channel(a, 16) <= 4u && channel(a, 0) <= 4u);

    /* The sun glints where the surface mirrors it to the eye, and only there. */
    water_tile(&tile, BW_X_WATER_PASS_REFLECTION, 0);
    water_tile_all(&tile, &tile.vertices[0].tc[1][3], 0.6f);
    water_tile_all(&tile, &tile.vertices[0].tc[3][3], 0.8f);
    a = water_pass(black, &tile);
    CHECK(channel(a, 16) <= 4u);
    tile.batch.water_constants.light[0] = -0.6f;
    a = water_pass(black, &tile);
    CHECK(channel(a, 16) >= 200u && channel(a, 0) >= 200u);

    /* Foam follows the title's weights: none leaves the water alone. */
    water_tile(&tile, BW_X_WATER_PASS_FOAM, 0);
    for (unsigned i = 0; i < 4; i++)
        water_tile_all(&tile, &tile.vertices[0].d0[i], 1.0f);
    a = water_pass(black, &tile);
    CHECK(channel(a, 16) >= 160u && channel(a, 8) >= 160u && channel(a, 0) >= 160u);
    for (unsigned i = 0; i < 4; i++)
        water_tile_all(&tile, &tile.vertices[0].d0[i], 0.0f);
    CHECK(water_pass(dark, &tile) == dark);
    /* The wake (d0.a) and the shore (d0.rgb) each make foam alone. */
    water_tile_all(&tile, &tile.vertices[0].d0[3], 1.0f);
    CHECK(channel(water_pass(black, &tile), 8) >= 160u);
    water_tile_all(&tile, &tile.vertices[0].d0[3], 0.0f);
    for (unsigned i = 0; i < 3; i++)
        water_tile_all(&tile, &tile.vertices[0].d0[i], 1.0f);
    CHECK(channel(water_pass(black, &tile), 8) >= 160u);

    /* Every pass fades into the haze; here it hides them completely. */
    for (unsigned pass = BW_X_WATER_PASS_LIT; pass <= BW_X_WATER_PASS_FOAM; pass++) {
        water_tile(&tile, pass, 0);
        for (unsigned i = 0; pass == BW_X_WATER_PASS_FOAM && i < 4; i++)
            water_tile_all(&tile, &tile.vertices[0].d0[i], 1.0f);
        water_tile_all(&tile, &tile.vertices[0].pad[0], 0.0f);
        CHECK(color_near(water_pass(0xFFF5FAFAu, &tile) | 0xFF000000u, 0xFFF5FAFAu, 2));
    }
}

/* How much of what lies under a pass shows through it, out of 100. */
static unsigned water_shows_through(WaterTile *tile)
{
    uint32_t dark = water_pass(0xFF000000u, tile), light = water_pass(0xFFFFFFFFu, tile);
    return ((channel(light, 8) - channel(dark, 8)) * 100u + 127u) / 255u;
}

/* The seabed and hulls below the surface show as they do in the title. Looking
 * down its lit pass lets 75% through and its reflection 65% of that. By day the
 * Realistic reflection covers next to nothing there, so the lit pass takes both;
 * at night the reflection keeps the title's cover, and dims the sky by it. */
static void realistic_water_cover_test(void)
{
    unsigned through[2][2];
    WaterTile tile;
    for (unsigned night = 0; night < 2; night++)
        for (unsigned pass = BW_X_WATER_PASS_LIT; pass <= BW_X_WATER_PASS_REFLECTION; pass++) {
            water_tile(&tile, pass, 0);
            water_tile_all(&tile, &tile.vertices[0].d1[3], 0.25f);
            if (night)
                memset(tile.batch.fogc, 0, sizeof tile.batch.fogc);
            through[night][pass - BW_X_WATER_PASS_LIT] = water_shows_through(&tile);
        }
    CHECK(through[0][0] >= 48u && through[0][0] <= 50u);
    CHECK(through[0][1] >= 96u);
    CHECK(through[1][0] >= 74u && through[1][0] <= 76u);
    CHECK(through[1][1] >= 64u && through[1][1] <= 66u);
    uint32_t sky = water_pass(0xFF000000u, &tile);      /* 0.35 * 0.35 of full green */
    CHECK(channel(sky, 8) >= 29u && channel(sky, 8) <= 33u);
}

static unsigned s_water_edit;

static void water_edit(WaterTile *tile, unsigned pass)
{
    switch (s_water_edit) {
    case 0: tile->rc.final1 ^= 0x20u << 8; break;
    case 1: tile->rc.color_ocw[0] = 0x20C0u; break;
    case 2: tile->state.alpha_ref = 5; break;
    case 3: tile->batch.water.view = BW_X_WATER_VIEW_UNKNOWN; break;
    case 4: tile->batch.water.version = BW_X_WATER_SEMANTIC_VERSION + 1u; break;
    case 5: memset(&tile->batch.water, 0, sizeof tile->batch.water); break;
    case 6: memset(tile->batch.water_constants.light, 0, sizeof(float[4])); break;
    case 7: tile->batch.water_constants.ripple[0] = 0; break;
    case 8: tile->batch.water_constants.ripple[1] = NAN; break;
    case 9: tile->batch.water_constants.light[0] = NAN; break;
    case 10: tile->batch.other_stage_input = 1; break;
    case 11: tile->batch.dot_rgbmapping ^= 0x222u; break;
    case 12: tile->batch.tex_valid[0] = 0; break;
    default: tile->state.blend_dst = 1; break;
    }
    (void)pass;
}

/* Whatever the shaders cannot be sure of keeps the whole view on Retail. */
static void realistic_water_fallback_test(void)
{
    const uint32_t background = 0xFF102030u;
    uint64_t fallback = 0;
    for (s_water_edit = 0; s_water_edit <= 13; s_water_edit++) {
        uint32_t retail = water_view(background, 0, 0, water_edit);
        uint32_t marked = water_view(background, 0, 1, water_edit);
        if (marked != retail)
            fprintf(stderr, "fallback case %u: %08X, retail %08X\n",
                    s_water_edit, marked, retail);
        CHECK(marked == retail);
        /* a version it does not know is not water at all; a draw with the bare
         * marker counts each time, as it names no pass */
        fallback += s_water_edit == 4 ? 0 : s_water_edit == 5 ? 3 : 1;
        check_water_counts(0, fallback);
        CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_REALISTIC);
    }
    CHECK(water_view(background, 0, 1, NULL) != water_view(background, 0, 0, NULL));
    check_water_counts(3, fallback);
}

static void water_edit_foam(WaterTile *tile, unsigned pass)
{
    if (pass == BW_X_WATER_PASS_FOAM)
        tile->rc.final1 ^= 0x20u << 8;
}

/* Draws one tile without a marker, for what Retail makes of it. */
static void water_tile_draw_retail(WaterTile *tile)
{
    memset(&tile->batch.water, 0, sizeof tile->batch.water);
    tile->batch.draw_marker = BW_X_DRAW_MARKER_NONE;
    water_tile_draw(tile);
}

/* The choice is made once for each view, and never left half made. */
static void realistic_water_views_test(void)
{
    const uint32_t background = 0xFF102030u;
    WaterTile tile;
    uint32_t retail = water_view(background, 0, 0, NULL);
    uint32_t realistic = water_view(background, 0, 1, NULL);
    CHECK(realistic != retail);

    /* Split screen: a view that cannot take it does not cost the other one. */
    for (unsigned frame = 0; frame < 2; frame++) {
        CHECK(water_view(background, 0, 1, NULL) == realistic);
        s_water_edit = 6;
        CHECK(water_view(background, 1, 1, water_edit) == retail);
    }
    check_water_counts(9, 2);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_REALISTIC);

    /* The first lit tile speaks for the rest of its view. */
    clear(background);
    water_tile(&tile, BW_X_WATER_PASS_LIT, 0);
    water_tile_draw(&tile);
    memset(&tile.batch.water_constants, 0, sizeof tile.batch.water_constants);
    water_tile_draw(&tile);
    flip();
    expect_no_error();
    check_water_counts(11, 2);

    /* A later pass that turns out different: that draw and all after it are Retail. */
    (void)water_view(background, 0, 1, water_edit_foam);
    check_water_counts(13, 3);
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(water_view(background, 0, 1, NULL) == retail);
    check_water_counts(13, 3);
}

/* One view's choice is not lent to another that never opened with a lit tile. */
static void realistic_water_stray_test(void)
{
    const uint32_t background = 0xFF102030u;
    WaterTile tile;
    uint32_t expected = 0;
    for (int marked = 0; marked <= 1; marked++) {
        clear(background);
        water_opening_tile(&tile, 0);
        water_tile_draw(&tile);
        water_tile(&tile, BW_X_WATER_PASS_REFLECTION, 1);
        water_tile_all(&tile, &tile.vertices[0].tc[1][3], 0.995f);
        water_tile_all(&tile, &tile.vertices[0].tc[3][3], 0.0999f);
        if (marked)
            water_tile_draw(&tile);
        else
            water_tile_draw_retail(&tile);
        flip();
        expect_no_error();
        if (!marked)
            expected = pixel(4, 3);
    }
    CHECK(pixel(4, 3) == expected);
    check_water_counts(2, 1);
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
}

/* Any one of the three pipelines missing keeps all three passes on Retail. */
static void realistic_water_pipeline_test(unsigned pass)
{
    const uint32_t background = 0xFF102030u;
    uint32_t retail = water_view(background, 0, 0, NULL);
    bw_metal_test_fail_water_pipeline(pass);
    CHECK(water_view(background, 0, 1, NULL) == retail);
    check_water_counts(0, 1);
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_RETAIL);
}

static void setup_ocean_reflect_scene(void)
{
    Nv2aCombiner rc = synthetic_combiner();

    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    setup_depth(ZETA_AT);
    depth_clear(3, 0xFFFFFF42u);
    clear(0xFF000000u);
    method(0x030C, 1);
    method(0x0354, 0x203u);
    method(0x035C, 0);
    method(0x0358, 0);
    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(0));
}

static void end_ocean_reflect_scene(void)
{
    method(0x0100, BW_DRAW_MARKER_WATER_END(0));
}

static void draw_ocean_lit_layers(void)
{
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_LIT));
    triangle_z(0xFFFFFFFFu, 0.6f);
    draw(3);
    triangle_z(0xFFFFFFFFu, 0.4f);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_LIT));
}

static void draw_ocean_reflection_layers(void)
{
    method(0x0358, 0x01010101u);
    method(0x0304, 1);
    method(0x0344, 0x302u);
    method(0x0348, 0x303u);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
    triangle_z(0x80FFFFFFu, 0.6f);
    draw(3);
    triangle_z(0x80FFFFFFu, 0.4f);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_REFLECTION));
}

static void draw_ocean_foam_layer(void)
{
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_BEGIN(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
    triangle_z(0x00000000u, 0.8f);
    draw(3);
    method(0x0100, BW_DRAW_MARKER_WATER_PASS_END(
        BW_DRAW_MARKER_WATER_PASS_FOAM));
}

static void check_ocean_reflect_pixel(int filtered)
{
    uint32_t color = pixel(4, 3);
    uint32_t red = (color >> 16) & 0xFFu;
    CHECK(filtered ? red >= 127u && red <= 129u
                   : red >= 190u && red <= 192u);
}

static void ocean_reflect_single_test(int enabled, int fail)
{
    uint64_t copies = 0, primes = 0, filtered = 0;
    float z;
    uint8_t stencil;

    setup_ocean_reflect_scene();
    bw_metal_test_water_reflect_fail(fail);
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    end_ocean_reflect_scene();
    flip();
    expect_no_error();

    check_ocean_reflect_pixel(enabled && !fail);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - 1.0f) < 0.000001f && stencil == 0x42u);
    bw_metal_test_water_reflect_counts(&copies, &primes, &filtered);
    if (!enabled || fail)
        CHECK(copies == 0 && primes == 0 && filtered == 0);
    else
        CHECK(copies == 1 && primes == 2 && filtered == 2);
}

static void ocean_reflect_single_target_switch_test(void)
{
    uint64_t copies = 0, primes = 0, filtered = 0;
    float z;
    uint8_t stencil;

    setup_ocean_reflect_scene();
    for (uint32_t y = 0; y < HEIGHT; y++)
        for (uint32_t x = 0; x < WIDTH; x++)
            put32(ZETA2_AT + y * PITCH + x * 4u, 0xFFFFFF42u);
    draw_ocean_lit_layers();
    setup_depth(ZETA2_AT);
    draw_ocean_reflection_layers();
    end_ocean_reflect_scene();
    flip();
    expect_no_error();
    check_ocean_reflect_pixel(0);
    bw_metal_test_water_reflect_counts(&copies, &primes, &filtered);
    CHECK(copies == 1 && primes == 2 && filtered == 0);

    clear(0xFF000000u);
    method(0x0358, 0);
    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(0));
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    end_ocean_reflect_scene();
    flip();
    expect_no_error();
    check_ocean_reflect_pixel(1);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - 1.0f) < 0.000001f && stencil == 0x42u);
    CHECK(bw_metal_test_read_depth(ZETA2_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - 1.0f) < 0.000001f && stencil == 0x42u);
    bw_metal_test_water_reflect_counts(&copies, &primes, &filtered);
    CHECK(copies == 2 && primes == 4 && filtered == 2);
}

static void ocean_reflect_single_groups_test(void)
{
    uint64_t copies = 0, primes = 0, filtered = 0;

    setup_ocean_reflect_scene();
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    draw_ocean_foam_layer();
    method(0x0358, 0);
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    end_ocean_reflect_scene();
    flip();
    expect_no_error();
    bw_metal_test_water_reflect_counts(&copies, &primes, &filtered);
    CHECK(copies == 1 && primes == 4 && filtered == 4);
}

static void ocean_reflect_single_resize_test(void)
{
    uint64_t copies = 0, primes = 0, filtered = 0;
    uint32_t width = 0, height = 0, epoch = 0;

    setup_ocean_reflect_scene();
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    CHECK(bw_metal_test_water_reflect_depth(&width, &height, &epoch));
    CHECK(width == WIDTH && height == HEIGHT && epoch == 1u);
    bw_metal_test_set_present_size(1280, 960);
    end_ocean_reflect_scene();
    flip();
    expect_no_error();
    check_ocean_reflect_pixel(1);

    setup_depth(ZETA_AT);
    depth_clear(3, 0xFFFFFF42u);
    clear(0xFF000000u);
    method(0x0358, 0);
    method(0x0100, BW_DRAW_MARKER_WATER_BEGIN(0));
    draw_ocean_lit_layers();
    draw_ocean_reflection_layers();
    CHECK(bw_metal_test_water_reflect_depth(&width, &height, &epoch));
    CHECK(width == WIDTH * 2u && height == HEIGHT * 2u && epoch == 2u);
    end_ocean_reflect_scene();
    flip();
    expect_no_error();
    check_ocean_reflect_pixel(1);
    bw_metal_test_water_reflect_counts(&copies, &primes, &filtered);
    CHECK(copies == 2 && primes == 4 && filtered == 4);
}

static void water_benchmark_test(void)
{
    int complete = 0;
    size_t retail_samples = 0, realistic_samples = 0;
    CHECK(!bw_metal_backend_set_water_preset(BW_METAL_WATER_REALISTIC));
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    for (unsigned frame = 0; frame < 20u && !complete; frame++) {
        (void)water_view(0xFF102030u, 0, 1, NULL);
        bw_metal_test_water_benchmark(&complete, &retail_samples,
                                      &realistic_samples);
    }
    CHECK(complete);
    CHECK(retail_samples == 4u);
    CHECK(realistic_samples == 4u);
    CHECK(bw_metal_backend_water_preset() == BW_METAL_WATER_RETAIL);
    CHECK(bw_metal_test_active_water_preset() == BW_METAL_WATER_RETAIL);
}

static void water_capture_test(void)
{
    int complete = 0;
    unsigned images = 0, supported_frames = 0;
    CHECK(!bw_metal_backend_set_water_preset(BW_METAL_WATER_REALISTIC));
    for (unsigned frame = 0; frame < 8u && !complete; frame++) {
        (void)water_view(0xFF102030u + frame, 0, 1, NULL);
        bw_metal_test_water_capture(&complete, &images, &supported_frames);
    }
    CHECK(complete);
    CHECK(images == 4u);
    CHECK(supported_frames == 4u);
    CHECK(access(s_water_capture_trigger, F_OK) != 0);
    CHECK(bw_metal_backend_set_water_preset(BW_METAL_WATER_RETAIL));
    nv2a_pb_exec_report();
    for (unsigned image = 0; image < 4u; image++) {
        char path[PATH_MAX];
        uint8_t header[54] = {0};
        uint32_t width = 0, height = 0;
        uint16_t bits = 0;
        snprintf(path, sizeof path, "%s%05u.bmp",
                 s_water_capture_prefix, image);
        FILE *file = fopen(path, "rb");
        CHECK(file != NULL);
        if (file) {
            CHECK(fread(header, 1, sizeof header, file) == sizeof header);
            fclose(file);
            memcpy(&width, header + 18, sizeof width);
            memcpy(&height, header + 22, sizeof height);
            memcpy(&bits, header + 28, sizeof bits);
            CHECK(header[0] == 'B' && header[1] == 'M');
            CHECK(width == WIDTH && height == HEIGHT && bits == 24u);
        }
        remove(path);
    }
    {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s%05u.bmp",
                 s_water_capture_prefix, 4u);
        CHECK(access(path, F_OK) != 0);
    }
}

static void extended_swizzled_test(void)
{
    const uint32_t formats[3] = {0x05u, 0x06u, 0x07u};
    const uint32_t widths[3] = {8u, 4u, 8u}, heights[3] = {4u, 8u, 8u};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    uint32_t expected[3][64];
    rc.stage_program = 1u | (1u << 5) | (1u << 10) | (1u << 15);
    for (unsigned stage = 0; stage < 3; stage++) {
        uint32_t address = TEX_AT + stage * 256u;
        setup_swizzled_texture_stage(stage, address, formats[stage],
                                     widths[stage], heights[stage], 1, 0);
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = widths[stage], .height = heights[stage],
            .color = formats[stage], .addr_u = 3, .addr_v = 3, .levels = 1,
            .filter = (2u << 24) | (6u << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
        CHECK(nv2a_backend_decode_texture(&batch.tex[stage], expected[stage]));
    }
    setup_dxt1_texture_stage(3, TEX_AT + 768u, 0xF81Fu, 0, 0);
    batch.tex[3] = (Nv2aTexture){
        .offset = TEX_AT + 768u, .width = 4, .height = 4, .color = 0x0C,
        .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
    };
    batch.tex_valid[3] = batch.tex_normalized[3] = 1;
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        for (unsigned stage = 0; stage < 4; stage++)
            vertices[i].tc[stage][3] = 1.0f;
    }
    triangle(0xFFFFFFFFu);
    for (unsigned stage = 0; stage < 3; stage++) {
        rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
        rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
        setup_combiner(&rc);
        uint32_t uv = UV_AT + 0x100u + stage * 0x40u;
        method(0x1744u + stage * 4u, uv);
        method(0x1784u + stage * 4u, 2 | (2 << 4) | (8 << 8));
        for (unsigned sample = 0; sample < widths[stage] * heights[stage]; sample++) {
            uint32_t x = sample % widths[stage];
            uint32_t y = sample / widths[stage];
            float u = (x + 0.5f) / widths[stage];
            float v = (y + 0.5f) / heights[stage];
            for (unsigned i = 0; i < 3; i++) {
                vertices[i].tc[stage][0] = u;
                vertices[i].tc[stage][1] = v;
                put_float(uv + i * 8u, u);
                put_float(uv + i * 8u + 4u, v);
            }
            clear(0xFF102030u);
            bw_metal_test_draw_extended(&surface, &batch);
            flip();
            expect_no_error();
            check_pixel_near(expected[stage][y * widths[stage] + x], 1,
                             "swizzled texture decode", stage * 64u + sample);
            if (sample < 2) {
                clear(0xFF102030u);
                draw(3);
                flip();
                expect_no_error();
                check_pixel_near(expected[stage][y * widths[stage] + x], 1,
                                 "executor swizzled texture", stage * 64u + sample);
            }
        }
        for (unsigned i = 0; i < 3; i++) {
            vertices[i].tc[stage][0] = 1.0f / widths[stage];
            vertices[i].tc[stage][1] = 0.5f / heights[stage];
        }
        clear(0xFF102030u);
        bw_metal_test_draw_extended(&surface, &batch);
        flip();
        expect_no_error();
        check_pixel_near(average_argb(expected[stage][0], expected[stage][1]), 2,
                         "swizzled bilinear filtering", stage);
    }
}

static void extended_swizzled_mips_test(void)
{
    const uint32_t formats[3] = {0x05u, 0x06u, 0x07u};
    const uint32_t widths[3] = {8u, 4u, 8u}, heights[3] = {4u, 8u, 8u};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const float scales[5] = {1.0f, 2.0f, 4.0f, 8.0f, 2.828427125f};
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    uint32_t expected[3][4];
    rc.stage_program = 1u | (1u << 5) | (1u << 10);
    for (unsigned stage = 0; stage < 3; stage++) {
        uint32_t address = TEX_AT + stage * 512u;
        uint32_t w = widths[stage], h = heights[stage];
        uint32_t bpp = formats[stage] == 0x05u ? 2u : 4u;
        setup_swizzled_texture_stage(stage, address, formats[stage], w, h, 4, 1);
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = w, .height = h, .color = formats[stage],
            .addr_u = 3, .addr_v = 3, .levels = 4, .filter = (2u << 24) | (6u << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
        for (unsigned level = 0; level < 4; level++) {
            uint32_t pixels[64];
            Nv2aTexture probe = batch.tex[stage];
            probe.offset = address;
            probe.width = w;
            probe.height = h;
            probe.levels = 1;
            CHECK(nv2a_backend_decode_texture(&probe, pixels));
            expected[stage][level] = pixels[0];
            address += w * h * bpp;
            w = w > 1u ? w / 2u : 1u;
            h = h > 1u ? h / 2u : 1u;
        }
    }
    triangle(0xFFFFFFFFu);
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        for (unsigned stage = 0; stage < 3; stage++)
            vertices[i].tc[stage][3] = 1.0f;
    }
    for (unsigned sample = 0; sample < 5; sample++) {
        for (unsigned stage = 0; stage < 3; stage++) {
            uint32_t uv = UV_AT + 0x100u + stage * 0x40u;
            method(0x1744u + stage * 4u, uv);
            method(0x1784u + stage * 4u, 2 | (2 << 4) | (8 << 8));
            for (unsigned i = 0; i < 3; i++) {
                float u = (xy[i][0] - 2.0f) * scales[sample] / widths[stage];
                float v = (xy[i][1] - 2.0f) * scales[sample] / heights[stage];
                vertices[i].tc[stage][0] = u;
                vertices[i].tc[stage][1] = v;
                put_float(uv + i * 8u, u);
                put_float(uv + i * 8u + 4u, v);
            }
        }
        for (unsigned stage = 0; stage < 3; stage++) {
            uint32_t value = sample == 4u
                           ? average_argb(expected[stage][1], expected[stage][2])
                           : expected[stage][sample];
            rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
            rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
            clear(0xFF102030u);
            bw_metal_test_draw_extended(&surface, &batch);
            flip();
            expect_no_error();
            check_pixel_near(value, 2, "swizzled mip selection", sample * 3u + stage);
            setup_combiner(&rc);
            clear(0xFF102030u);
            draw(3);
            flip();
            expect_no_error();
            check_pixel_near(value, 2, "executor swizzled mips", sample * 3u + stage);
        }
    }

    setup_swizzled_texture_stage(2, TEX_AT + 1024u, 0x07u, 1, 1, 1, 0);
    batch.tex[2].width = batch.tex[2].height = batch.tex[2].levels = 1;
    rc.stage_program = 1u << 10;
    rc.final0 = RC_WORD(0, 0, 0, 10);
    rc.final1 = RC_WORD(0, 0, 0x1A, 0x80);
    uint32_t one_pixel;
    CHECK(nv2a_backend_decode_texture(&batch.tex[2], &one_pixel));
    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(one_pixel, 1, "one-pixel swizzled texture", 0);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(one_pixel, 1, "executor one-pixel swizzled texture", 0);

    setup_swizzled_texture_stage(0, TEX_AT + 1538u, 0x05u, 1, 1, 1, 0);
    batch.tex[0].offset = TEX_AT + 1538u;
    batch.tex[0].width = batch.tex[0].height = batch.tex[0].levels = 1;
    rc.stage_program |= 1u;
    rc.final0 = RC_WORD(0, 0, 0, 8);
    rc.final1 = RC_WORD(0, 0, 0x18, 0x80);
    CHECK(nv2a_backend_decode_texture(&batch.tex[0], &one_pixel));
    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(one_pixel, 1, "two-byte aligned RGB565", 0);
}

static unsigned reference_address(int coordinate, unsigned size, unsigned mode)
{
    int n = (int)size;
    if (mode == 1u)
        return (unsigned)((coordinate % n + n) % n);
    if (mode == 2u) {
        int value = (coordinate % (2 * n) + 2 * n) % (2 * n);
        return (unsigned)(value < n ? value : 2 * n - 1 - value);
    }
    return coordinate < 0 ? 0u : (coordinate >= n ? size - 1u : (unsigned)coordinate);
}

static void extended_texture_address_test(void)
{
    const int coords[][2] = {{-9, 6}, {-1, -1}, {0, 0}, {3, 3}, {4, 4}, {5, -4}, {8, 9}};
    const unsigned modes[] = {1u, 2u, 3u, 5u};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    uint32_t expected[4][16];
    rc.stage_program = 1u | (1u << 5) | (1u << 10) | (1u << 15);
    triangle(0xFFFFFFFFu);
    for (unsigned stage = 0; stage < 4; stage++) {
        uint32_t address = TEX_AT + stage * 256u;
        if (stage == 3u) {
            setup_dxt1_texture_stage(stage, address, 0xF800u, 0x001Fu, 0xE4E4E4E4u);
        } else {
            setup_swizzled_texture_stage(stage, address, 0x06u, 4, 4, 1, 0);
            for (unsigned i = 0; i < 16; i++) {
                uint32_t value;
                memcpy(&value, s_mem + address + i * 4u, sizeof value);
                put32(address + i * 4u, value ^ (stage * 0x11220408u));
            }
        }
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = 4, .height = 4, .color = stage == 3u ? 0x0Cu : 0x06u,
            .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
        CHECK(nv2a_backend_decode_texture(&batch.tex[stage], expected[stage]));
        method(0x1744u + stage * 4u, UV_AT + 0x100u + stage * 0x40u);
        method(0x1784u + stage * 4u, 2 | (2 << 4) | (8 << 8));
    }
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        for (unsigned stage = 0; stage < 4; stage++)
            vertices[i].tc[stage][3] = 1.0f;
    }
    for (unsigned pass = 0; pass < 4; pass++) {
        for (unsigned stage = 0; stage < 4; stage++) {
            unsigned pair = pass * 4u + stage;
            unsigned u = modes[pair % 4u], v = modes[pair / 4u];
            batch.tex[stage].addr_u = u;
            batch.tex[stage].addr_v = v;
            method(0x1B08u + stage * 0x40u, (3u << 16) | (v << 8) | u);
        }
        for (unsigned sample = 0; sample < sizeof coords / sizeof coords[0] + 1u; sample++) {
            int x = sample == 7u ? -1 : coords[sample][0];
            int y = sample == 7u ? 1 : coords[sample][1];
            float u = sample == 7u ? 0.0f : (x + 0.5f) / 4.0f;
            float v = (y + 0.5f) / 4.0f;
            for (unsigned stage = 0; stage < 4; stage++) {
                uint32_t uv = UV_AT + 0x100u + stage * 0x40u;
                for (unsigned i = 0; i < 3; i++) {
                    vertices[i].tc[stage][0] = u;
                    vertices[i].tc[stage][1] = v;
                    put_float(uv + i * 8u, u);
                    put_float(uv + i * 8u + 4u, v);
                }
            }
            for (unsigned stage = 0; stage < 4; stage++) {
                unsigned col = reference_address(x, 4u, batch.tex[stage].addr_u);
                unsigned row = reference_address(y, 4u, batch.tex[stage].addr_v);
                uint32_t value = expected[stage][row * 4u + col];
                if (sample == 7u) {
                    unsigned next = reference_address(0, 4u, batch.tex[stage].addr_u);
                    value = average_argb(value, expected[stage][row * 4u + next]);
                }
                rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
                rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
                clear(0xFF102030u);
                bw_metal_test_draw_extended(&surface, &batch);
                flip();
                expect_no_error();
                check_pixel_near(value, 2, "texture address mode", pass * 32u + sample * 4u + stage);
                setup_combiner(&rc);
                clear(0xFF102030u);
                draw(3);
                flip();
                expect_no_error();
                check_pixel_near(value, 2, "executor texture address mode",
                                 pass * 32u + sample * 4u + stage);
            }
        }
    }
    setup_swizzled_texture_stage(3, TEX_AT + 768u, 0x06u, 4, 4, 3, 1);
    batch.tex[3].color = 0x06u;
    batch.tex[3].levels = 3;
    batch.tex[3].addr_u = 1;
    batch.tex[3].addr_v = 2;
    method(0x1BC8, 0x00030201u);
    rc.stage_program = 1u << 15;
    rc.final0 = RC_WORD(0, 0, 0, 11);
    rc.final1 = RC_WORD(0, 0, 0x1B, 0x80);
    for (unsigned i = 0; i < 3; i++) {
        float u = (xy[i][0] - 2.0f) / 2.0f;
        float v = (xy[i][1] - 2.0f) / 2.0f;
        vertices[i].tc[3][0] = u;
        vertices[i].tc[3][1] = v;
        put_float(UV_AT + 0x1C0u + i * 8u, u);
        put_float(UV_AT + 0x1C0u + i * 8u + 4u, v);
    }
    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(0x8000FF00u, 2, "mipped wrap and mirror", 0);
    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0x8000FF00u, 2, "executor mipped wrap and mirror", 0);
}

static void setup_dxt_mip_texture_stage(unsigned stage, uint32_t address,
                                        uint32_t format, uint32_t min_filter,
                                        uint32_t base_width, uint32_t base_height)
{
    const uint32_t colors[4] = {0xF800u, 0x07E0u, 0x001Fu, 0xFFFFu};
    uint32_t cursor = address, width = base_width, height = base_height;
    uint32_t log_width = 0, log_height = 0;
    uint32_t block_bytes = format == 0x0Cu ? 8u : 16u;
    for (uint32_t n = base_width; n > 1u; n >>= 1) log_width++;
    for (uint32_t n = base_height; n > 1u; n >>= 1) log_height++;
    for (unsigned level = 0; level < 4; level++) {
        unsigned blocks = ((width + 3u) / 4u) * ((height + 3u) / 4u);
        for (unsigned block = 0; block < blocks; block++) {
            uint32_t color_at = cursor;
            if (format == 0x0Eu) {
                put32(cursor, 0xFFFFFFFFu);
                put32(cursor + 4u, 0xFFFFFFFFu);
                color_at += 8u;
            } else if (format == 0x0Fu) {
                put32(cursor, 0x0000FFFFu);
                put32(cursor + 4u, 0);
                color_at += 8u;
            }
            put32(color_at, colors[level]);
            put32(color_at + 4u, 0);
            cursor += block_bytes;
        }
        width = width > 1u ? width / 2u : 1u;
        height = height > 1u ? height / 2u : 1u;
    }
    uint32_t base = 0x1B00u + stage * 0x40u;
    method(base, address);
    method(base + 4u, (log_height << 24) | (log_width << 20) | (4u << 16) |
                      (format << 8) | (2u << 4));
    method(base + 8u, 0x00030303u);
    method(base + 12u, (1u << 30) | (3u << 6));
    method(base + 20u, (2u << 24) | (min_filter << 16));
}

static void extended_dxt_mips_test(void)
{
    const uint32_t formats[4] = {0x0Cu, 0x0Eu, 0x0Fu, 0x0Cu};
    const uint32_t widths[4] = {8u, 8u, 4u, 8u};
    const uint32_t heights[4] = {8u, 4u, 8u, 8u};
    const uint32_t colors[5] = {
        0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu, 0xFF008080u
    };
    const float scales[5] = {1.0f, 2.0f, 4.0f, 8.0f, 2.828427125f};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};

    rc.stage_program = 1u | (1u << 5) | (1u << 10) | (1u << 15);
    for (unsigned stage = 0; stage < 4; stage++) {
        uint32_t address = TEX_AT + stage * 256u;
        uint32_t min_filter = stage & 1u ? 6u : 2u;
        setup_dxt_mip_texture_stage(stage, address, formats[stage], min_filter,
                                    widths[stage], heights[stage]);
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = widths[stage], .height = heights[stage],
            .color = formats[stage],
            .addr_u = 3, .addr_v = 3, .levels = 4,
            .filter = (2u << 24) | (min_filter << 16),
        };
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
    }
    triangle(0xFFFFFFFFu);
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        for (unsigned stage = 0; stage < 4; stage++)
            vertices[i].tc[stage][3] = 2.0f;
    }
    for (unsigned pass = 0; pass < 3; pass++) {
        uint32_t levels = pass == 2 ? 3u : 4u;
        for (unsigned stage = 0; stage < 4; stage++) {
            uint32_t min_filter = (stage + pass) & 1u ? 6u : 2u;
            uint32_t base = 0x1B00u + stage * 0x40u;
            uint32_t log_width = widths[stage] == 8u ? 3u : 2u;
            uint32_t log_height = heights[stage] == 8u ? 3u : 2u;
            method(base + 4u, (log_height << 24) | (log_width << 20) | (levels << 16) |
                              (formats[stage] << 8) | (2u << 4));
            method(base + 20u, (2u << 24) | (min_filter << 16));
            batch.tex[stage].levels = levels;
            batch.tex[stage].filter = (2u << 24) | (min_filter << 16);
        }
        for (unsigned sample = 0; sample < 5; sample++) {
            for (unsigned stage = 0; stage < 4; stage++) {
                uint32_t uv = UV_AT + 0x100u + stage * 0x40u;
                method(0x1744u + stage * 4u, uv);
                method(0x1784u + stage * 4u, 2 | (4 << 4) | (16 << 8));
                for (unsigned i = 0; i < 3; i++) {
                    float u = (xy[i][0] - 2.0f) * scales[sample] * 2.0f / widths[stage];
                    float v = (xy[i][1] - 2.0f) * scales[sample] * 2.0f / heights[stage];
                    vertices[i].tc[stage][0] = u;
                    vertices[i].tc[stage][1] = v;
                    put_float(uv + i * 16u, u);
                    put_float(uv + i * 16u + 4u, v);
                    put_float(uv + i * 16u + 8u, 0.0f);
                    put_float(uv + i * 16u + 12u, 2.0f);
                }
            }
            for (unsigned stage = 0; stage < 4; stage++) {
                unsigned index = ((stage + pass) & 1u) ? sample : 0u;
                if (levels == 3u && index == 3u)
                    index = 2u;
                uint32_t expected = colors[index];
                rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
                rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
                clear(0xFF102030u);
                bw_metal_test_draw_extended(&surface, &batch);
                flip();
                expect_no_error();
                check_pixel_near(expected, 2, "direct BC mip selection",
                                 pass * 20u + sample * 4u + stage);

                setup_combiner(&rc);
                clear(0xFF102030u);
                draw(3);
                flip();
                expect_no_error();
                check_pixel_near(expected, 2, "executor BC mip selection",
                                 pass * 20u + sample * 4u + stage);
            }
        }
    }
}

static void extended_dxt_nearest_mip_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};

    setup_dxt_mip_texture_stage(0, TEX_AT, 0x0Fu, 4u, 8u, 8u);
    batch.tex[0] = (Nv2aTexture){
        .offset = TEX_AT, .width = 8, .height = 8, .color = 0x0Fu,
        .addr_u = 3, .addr_v = 3, .levels = 4,
        .filter = (2u << 24) | (4u << 16),
    };
    batch.tex_valid[0] = batch.tex_normalized[0] = 1;
    rc.final0 = RC_WORD(0, 0, 0, 8);
    rc.final1 = RC_WORD(0, 0, 0x18, 0x80);
    triangle(0xFFFFFFFFu);
    method(0x1744, UV_AT + 0x100u);
    method(0x1784, 2 | (4 << 4) | (16 << 8));
    for (unsigned i = 0; i < 3; i++) {
        float u = (xy[i][0] - 2.0f);
        float v = (xy[i][1] - 2.0f);
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        vertices[i].tc[0][0] = u;
        vertices[i].tc[0][1] = v;
        vertices[i].tc[0][3] = 2.0f;
        put_float(UV_AT + 0x100u + i * 16u, u);
        put_float(UV_AT + 0x104u + i * 16u, v);
        put_float(UV_AT + 0x108u + i * 16u, 0.0f);
        put_float(UV_AT + 0x10Cu + i * 16u, 2.0f);
    }

    clear(0xFF102030u);
    bw_metal_test_draw_extended(&surface, &batch);
    flip();
    expect_no_error();
    check_pixel_near(0xFF0000FFu, 2, "direct nearest BC mip", 0);

    setup_combiner(&rc);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF0000FFu, 2, "executor nearest BC mip", 0);
}

static void extended_dxt_mip_limit_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    uint32_t width = 2048, height = 4, cursor = TEX_AT;
    for (unsigned level = 0; level < 12; level++) {
        uint32_t color = level == 11u ? 0xFFFFu : level == 10u ? 0x001Fu : 0xF800u;
        uint32_t blocks = ((width + 3u) / 4u) * ((height + 3u) / 4u);
        for (uint32_t block = 0; block < blocks; block++) {
            put32(cursor, 0x0000FFFFu);
            put32(cursor + 4u, 0);
            put32(cursor + 8u, color);
            put32(cursor + 12u, 0);
            cursor += 16u;
        }
        width = width > 1u ? width / 2u : 1u;
        height = height > 1u ? height / 2u : 1u;
    }
    method(0x1B00, TEX_AT);
    method(0x1B04, (2u << 24) | (11u << 20) | (12u << 16) | (0x0Fu << 8) | (2u << 4));
    method(0x1B08, 0x00030303u);
    method(0x1B0C, (1u << 30) | (11u << 6));
    method(0x1B14, (2u << 24) | (6u << 16));
    batch.tex[0] = (Nv2aTexture){
        .offset = TEX_AT, .width = 2048, .height = 4, .color = 0x0Fu,
        .addr_u = 3, .addr_v = 3, .levels = 12, .filter = (2u << 24) | (6u << 16),
    };
    batch.tex_valid[0] = batch.tex_normalized[0] = 1;
    rc.final0 = RC_WORD(0, 0, 0, 8);
    rc.final1 = RC_WORD(0, 0, 0x18, 0x80);
    for (unsigned sample = 0; sample < 2; sample++) {
        float scale = sample ? 2048.0f : 1024.0f;
        for (unsigned i = 0; i < 3; i++) {
            vertices[i].x = xy[i][0];
            vertices[i].y = xy[i][1];
            vertices[i].z = 0.5f;
            vertices[i].rhw = 1.0f;
            vertices[i].tc[0][0] = (xy[i][0] - 2.0f) * scale / 2048.0f;
            vertices[i].tc[0][1] = (xy[i][1] - 2.0f) * scale / 4.0f;
            vertices[i].tc[0][3] = 1.0f;
        }
        clear(0xFF102030u);
        bw_metal_test_draw_extended(&surface, &batch);
        flip();
        expect_no_error();
        check_pixel_near(sample ? 0xFFFFFFFFu : 0xFF0000FFu, 2,
                         "maximum BC mip chain", sample);
    }
}

static void extended_dxt_alpha_test(void)
{
    const Nv2aSurface surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aRenderState state = {.color_mask = 0x01010101u, .depth_max = 1.0f};
    BwXVertex vertices[3] = {0};
    Nv2aCombiner rc = synthetic_combiner();
    BwXBatch batch = {.vertices = vertices, .count = 3, .state = &state, .rc = &rc};
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const unsigned ys[4] = {0, 3, 4, 7};
    for (unsigned i = 0; i < 3; i++) {
        vertices[i].x = xy[i][0];
        vertices[i].y = xy[i][1];
        vertices[i].z = 0.5f;
        vertices[i].rhw = 1.0f;
        for (unsigned stage = 0; stage < 4; stage++)
            vertices[i].tc[stage][3] = 1.0f;
    }
    for (uint32_t format = 0x0Eu; format <= 0x0Fu; format++) {
        for (unsigned stage = 0; stage < 4; stage++) {
            uint32_t address = TEX_AT + stage * 64u;
            setup_dxt_alpha_texture_stage(stage, address, format);
            memset(batch.tex_valid, 0, sizeof batch.tex_valid);
            batch.tex[stage] = (Nv2aTexture){
                .offset = address, .width = 8, .height = 8, .color = format,
                .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
            };
            batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
            rc.stage_program = 1u << (stage * 5u);
            rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
            rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
            for (unsigned row = 0; row < 4; row++) {
                for (unsigned x = 0; x < 8; x++) {
                    uint32_t expected = 0;
                    CHECK(d3d8_dxt_decode_texel(s_mem + address, format, x, ys[row], 8, &expected));
                    for (unsigned i = 0; i < 3; i++) {
                        vertices[i].tc[stage][0] = (x + 0.5f) / 8.0f;
                        vertices[i].tc[stage][1] = (ys[row] + 0.5f) / 8.0f;
                    }
                    clear(0xFF102030u);
                    bw_metal_test_draw_extended(&surface, &batch);
                    flip();
                    expect_no_error();
                    check_pixel_near(expected, format == 0x0Fu ? 2 : 1, "DXT alpha texture",
                                     (format << 24) | (stage << 16) | (ys[row] << 8) | x);
                }
            }
            if (stage == 2) {
                uint32_t expected = 0;
                CHECK(d3d8_dxt_decode_texel(s_mem + address, format, 5, 7, 8, &expected));
                setup_combiner(&rc);
                triangle(0xFFFFFFFFu);
                method(0x1744u + stage * 4u, UV_AT + 0x100u);
                method(0x1784u + stage * 4u, 2 | (2 << 4) | (8 << 8));
                for (unsigned i = 0; i < 3; i++) {
                    put_float(UV_AT + 0x100u + i * 8u, 5.5f / 8.0f);
                    put_float(UV_AT + 0x104u + i * 8u, 7.5f / 8.0f);
                }
                clear(0xFF102030u);
                draw(3);
                flip();
                expect_no_error();
                check_pixel_near(expected, format == 0x0Fu ? 2 : 1,
                                 "executor DXT alpha texture", format);
            }
        }
    }
    const uint32_t formats[4] = {0x0Cu, 0x0Eu, 0x0Fu, 0x0Eu};
    const unsigned xs[4] = {0, 7, 5, 1}, sample_y[4] = {0, 3, 7, 0};
    uint32_t expected[4] = {0};
    setup_dxt1_texture_stage(0, TEX_AT, 0xF800u, 0x001Fu, 0);
    batch.tex[0] = (Nv2aTexture){
        .offset = TEX_AT, .width = 4, .height = 4, .color = 0x0C,
        .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
    };
    for (unsigned stage = 1; stage < 4; stage++) {
        uint32_t address = TEX_AT + stage * 64u;
        setup_dxt_alpha_texture_stage(stage, address, formats[stage]);
        batch.tex[stage] = (Nv2aTexture){
            .offset = address, .width = 8, .height = 8, .color = formats[stage],
            .addr_u = 3, .addr_v = 3, .levels = 1, .filter = (2u << 24) | (6u << 16),
        };
    }
    rc.stage_program = 1u | (1u << 5) | (1u << 10) | (1u << 15);
    for (unsigned stage = 0; stage < 4; stage++) {
        unsigned width = stage ? 8u : 4u;
        batch.tex_valid[stage] = batch.tex_normalized[stage] = 1;
        CHECK(d3d8_dxt_decode_texel(s_mem + batch.tex[stage].offset, formats[stage],
                                    xs[stage], sample_y[stage], width, &expected[stage]));
        for (unsigned i = 0; i < 3; i++) {
            vertices[i].tc[stage][0] = (xs[stage] + 0.5f) / width;
            vertices[i].tc[stage][1] = (sample_y[stage] + 0.5f) / width;
        }
    }
    for (unsigned stage = 0; stage < 4; stage++) {
        rc.final0 = RC_WORD(0, 0, 0, 8u + stage);
        rc.final1 = RC_WORD(0, 0, 0x18u + stage, 0x80);
        clear(0xFF102030u);
        bw_metal_test_draw_extended(&surface, &batch);
        flip();
        expect_no_error();
        check_pixel_near(expected[stage], formats[stage] == 0x0Fu ? 2 : 1,
                         "mixed BC texture stages", stage);

        setup_combiner(&rc);
        triangle(0xFFFFFFFFu);
        for (unsigned coord = 0; coord < 4; coord++) {
            unsigned width = coord ? 8u : 4u;
            uint32_t uv = UV_AT + 0x100u + coord * 0x40u;
            method(0x1744u + coord * 4u, uv);
            method(0x1784u + coord * 4u, 2 | (2 << 4) | (8 << 8));
            for (unsigned i = 0; i < 3; i++) {
                put_float(uv + i * 8u, (xs[coord] + 0.5f) / width);
                put_float(uv + i * 8u + 4u, (sample_y[coord] + 0.5f) / width);
            }
        }
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(expected[stage], formats[stage] == 0x0Fu ? 2 : 1,
                         "executor mixed BC texture stages", stage);
    }
}

static void set_triangle_uv(float u, float v)
{
    for (unsigned i = 0; i < 3; i++) {
        put_float(UV_AT + i * 8u, u);
        put_float(UV_AT + i * 8u + 4u, v);
    }
}

static void setup_xrgb_convolution_texture(uint32_t address, uint32_t filter)
{
    method(0x1B00, address);
    method(0x1B04, (1u << 16) | (0x1Eu << 8) | (2u << 4));
    method(0x1B08, 0x00030303u);
    method(0x1B0C, 1u << 30);
    method(0x1B10, AA_PITCH << 16);
    method(0x1B14, filter);
    method(0x1B1C, (AA_WIDTH << 16) | HEIGHT);
    method(0x1744, UV_AT);
    method(0x1784, 2 | (2 << 4) | (8 << 8));
}

static void setup_linear_texture(uint32_t address, uint32_t color, uint32_t width,
                                 uint32_t height, uint32_t pitch, uint32_t filter)
{
    method(0x1B00, address);
    method(0x1B04, (1u << 16) | (color << 8) | (2u << 4) | 0xAu);
    method(0x1B08, 0x00010303u);
    method(0x1B0C, 0x4003FFC0u);
    method(0x1B10, pitch << 16);
    method(0x1B14, filter);
    method(0x1B1C, (width << 16) | height);
    method(0x1744, UV_AT);
    method(0x1784, 2 | (2 << 4) | (8 << 8));
}

static void extended_linear_texture_test(void)
{
    const uint32_t width = 4u, height = 4u, pitch = 24u;
    const uint32_t colors[4][4] = {
        {0x10204080u, 0x20408020u, 0x30602040u, 0x40804020u},
        {0x506080A0u, 0x6080A060u, 0x70A06080u, 0x80C08040u},
        {0x90402060u, 0xA0604080u, 0xB08060A0u, 0xC0A08060u},
        {0xD02060A0u, 0xE04080C0u, 0xF060A080u, 0x8080C0A0u},
    };
    Nv2aCombiner rc = synthetic_combiner();
    memset(s_mem + TEX_AT, 0xA5, pitch * height);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++)
            put32(TEX_AT + y * pitch + x * 4u, colors[y][x]);
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);

    setup_linear_texture(TEX_AT, 0x1Eu, width, height, pitch, 0x01032000u);
    set_triangle_uv(1.5f, 2.5f);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == (colors[2][1] | 0xFF000000u));

    setup_linear_texture(TEX_AT, 0x12u, width, height, pitch, 0x02022000u);
    set_triangle_uv(1.0f, 1.0f);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    uint32_t top = average_argb(colors[0][0], colors[0][1]);
    uint32_t bottom = average_argb(colors[1][0], colors[1][1]);
    check_pixel_near(average_argb(top, bottom), 2, "pitch-linear bilinear texture", 0);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = width * 4u; x < pitch; x++)
            CHECK(s_mem[TEX_AT + y * pitch + x] == 0xA5u);
}

/* The first mission's opening samples a 16-bit pitch-linear texture. */
static void extended_linear_a1r5g5b5_test(void)
{
    enum { TW = 6, TH = 3, TPITCH = 16 };
    static const uint16_t texels[TH][TW] = {
        {0x8000u, 0x0000u, 0xFFFFu, 0x7FFFu, 0xFC00u, 0x7C00u},
        {0x83E0u, 0x03E0u, 0x801Fu, 0x001Fu, 0xA529u, 0x2529u},
        {0xC210u, 0x4210u, 0xBDEFu, 0x3DEFu, 0x8421u, 0x0421u},
    };
    /* The last row ends on the last byte of guest memory. */
    const uint32_t address = MEM_BYTES - ((TH - 1) * TPITCH + TW * 2);
    const Nv2aTexture reference = {
        .offset = address, .width = TW, .height = TH, .pitch = TPITCH,
        .color = 0x10u, .addr_u = 3, .addr_v = 3, .levels = 1,
        .filter = 0x02062000u,
    };
    uint32_t expected[TW * TH];
    Nv2aCombiner rc = synthetic_combiner();
    memset(s_mem + address, 0xA5, MEM_BYTES - address);
    for (unsigned y = 0; y < TH; y++)
        memcpy(s_mem + address + y * TPITCH, texels[y], sizeof texels[y]);
    CHECK(nv2a_backend_decode_texture(&reference, expected));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    setup_linear_texture(address, 0x10u, TW, TH, TPITCH, 0x01012000u);
    for (unsigned sample = 0; sample < TW * TH; sample++) {
        set_triangle_uv(sample % TW + 0.5f, sample / TW + 0.5f);
        clear(0xFF010203u);
        draw(3);
        flip();
        expect_no_error();
        check_pixel_near(expected[sample], 1, "linear A1R5G5B5 texel", sample);
    }

    setup_linear_texture(address, 0x10u, TW, TH, TPITCH, 0x02062000u);
    set_triangle_uv(1.0f, 0.5f);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(average_argb(expected[0], expected[1]), 2,
                     "linear A1R5G5B5 bilinear", 0);

    /* The title rewrites the texels in place. */
    s_mem[address] = 0x1Fu;
    s_mem[address + 1u] = 0x80u;
    set_triangle_uv(0.5f, 0.5f);
    clear(0xFF010203u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFF0000FFu, 1, "linear A1R5G5B5 update", 0);
    for (unsigned y = 0; y + 1u < TH; y++)
        for (unsigned x = TW * 2u; x < TPITCH; x++)
            CHECK(s_mem[address + y * TPITCH + x] == 0xA5u);
}

static void extended_bc1_inactive_kernel_test(int immediate)
{
    const uint32_t other_at = COLOR_AT + 0x2000u;
    Nv2aCombiner rc = synthetic_combiner();
    static const struct {
        uint32_t kernel, min;
        int minifying;
        float u;
        uint32_t expected;
    } cases[] = {
        {1, 2, 0, 0.3750f, 0x000000FFu}, {2, 2, 0, 0.3750f, 0x000000FFu},
        {1, 6, 0, -2.000f, 0x00FF0000u}, {2, 6, 0, -2.000f, 0x00FF0000u},
        {1, 2, 0, 0.1875f, 0x00BF0040u}, {2, 2, 0, 0.1875f, 0x00BF0040u},
        {1, 6, 1, -1.0625f, 0x00BF0040u}, {2, 6, 1, -1.0625f, 0x00BF0040u},
    };
    reset_capture();
    memset(s_mem + other_at, 0x6B, PITCH * HEIGHT);
    setup_xrgb_single_surface(COLOR_AT);
    setup_dxt1_texture(0xF800u, 0x001Fu, 1u << 2);
    setup_combiner(&rc);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        method(0x1B14, (2u << 24) | (cases[i].min << 16) | (cases[i].kernel << 13));
        triangle(0xFFFFFFFFu);
        set_triangle_uv(cases[i].u, 0.125f);
        if (cases[i].minifying)
            put_float(UV_AT + 8u, cases[i].u + 6.0f);
        clear(0xFF214365u);
        draw(3);
        setup_xrgb_single_surface(other_at);
        if (immediate)
            method(0x0100, 0x300);
        else
            flip();
        expect_no_error();
        CHECK(pixel(4, 3) == cases[i].expected);
        CHECK(pixel(0, 0) == 0x00214365u);
        CHECK(surface_pixel(other_at, PITCH, 0, 0) == 0x6B6B6B6Bu);
        CHECK(s_framebuffer_info_count == i + 1u && s_present_count == (int)i + 1);
        CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_present_va == COLOR_AT);
        CHECK(s_framebuffer_info_pixel == 0x00214365u && s_present_pixel == 0x00214365u);
        CHECK(s_event_count == (int)(2u * (i + 1u)) &&
              s_events[2u * i] == EVENT_DESCRIPTOR && s_events[2u * i + 1u] == EVENT_PRESENT);
        setup_xrgb_single_surface(COLOR_AT);
    }
}

static void extended_bc1_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF800u, 0x001Fu, (1u << 2) | (2u << 4) | (3u << 6));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    put32(TEX_AT + 8, 0xD5A37C91u);

    static const struct { float u; uint32_t expected; } opaque[] = {
        {0.125f, 0xFFFF0000u}, {0.250f, 0xFF800080u},
        {0.375f, 0xFF0000FFu}, {0.625f, 0xFFAA0055u},
        {0.875f, 0xFF5500AAu}, {-2.0f, 0xFFFF0000u},
        {2.0f, 0xFF5500AAu}
    };
    for (unsigned i = 0; i < sizeof opaque / sizeof opaque[0]; i++) {
        set_triangle_uv(opaque[i].u, 0.125f);
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        CHECK(color_near(pixel(4, 3), opaque[i].expected, 1));
    }

    /* A one-level texture cannot select another mip even with mip filtering. */
    method(0x1B14, (2u << 24) | (2u << 16));
    set_triangle_uv(0.250f, 0.125f);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0xFF800080u, 1));

    /* Different solid blocks verify row stride and block ordering, not just
     * decoding within a single compressed block. */
    setup_dxt1_texture(0xF800u, 0, 0);
    method(0x1B04, (3u << 24) | (3u << 20) | (1u << 16) | (0x0Cu << 8) | (2u << 4));
    put32(TEX_AT + 8, 0x000007E0u);
    put32(TEX_AT + 12, 0);
    put32(TEX_AT + 16, 0x0000001Fu);
    put32(TEX_AT + 20, 0);
    put32(TEX_AT + 24, 0x0000FFFFu);
    put32(TEX_AT + 28, 0);
    static const struct { float u, v; uint32_t expected; } blocks[] = {
        {0.25f, 0.25f, 0xFFFF0000u}, {0.75f, 0.25f, 0xFF00FF00u},
        {0.25f, 0.75f, 0xFF0000FFu}, {0.75f, 0.75f, 0xFFFFFFFFu}
    };
    for (unsigned i = 0; i < sizeof blocks / sizeof blocks[0]; i++) {
        set_triangle_uv(blocks[i].u, blocks[i].v);
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        CHECK(color_near(pixel(4, 3), blocks[i].expected, 1));
    }

    setup_dxt1_texture(0x001Fu, 0xF800u, (1u << 2) | (2u << 4) | (3u << 6));
    put32(TEX_AT + 8, 0xD5A37C91u);
    static const struct { float u; uint32_t expected; } transparent[] = {
        {0.125f, 0xFF0000FFu}, {0.375f, 0xFFFF0000u},
        {0.625f, 0xFF800080u}, {0.875f, 0x00000000u}
    };
    for (unsigned i = 0; i < sizeof transparent / sizeof transparent[0]; i++) {
        set_triangle_uv(transparent[i].u, 0.125f);
        clear(0xFF102030u);
        draw(3);
        flip();
        expect_no_error();
        CHECK(color_near(pixel(4, 3), transparent[i].expected, 1));
    }
    uint32_t sentinel;
    memcpy(&sentinel, s_mem + TEX_AT + 8, sizeof sentinel);
    CHECK(sentinel == 0xD5A37C91u);
}

static void extended_projective_test(void)
{
    const float xy[3][2] = {{2, 2}, {14, 2}, {2, 10}};
    const float w[3] = {1, 2, 1}, q[3] = {1, 2, 1};
    const float u[3] = {0.125f, 0.375f, 0.125f};
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF800u, 0x001Fu, 1u << 2);
    setup_combiner(&rc);
    method(0x1760, 2 | (4 << 4) | (16 << 8));
    method(0x1784, 2 | (4 << 4) | (16 << 8));
    for (unsigned i = 0; i < 3; i++) {
        put_float(POS_AT + i * 16u, xy[i][0] * w[i]);
        put_float(POS_AT + i * 16u + 4u, xy[i][1] * w[i]);
        put_float(POS_AT + i * 16u + 8u, 0.5f * w[i]);
        put_float(POS_AT + i * 16u + 12u, w[i]);
        put32(DIFF_AT + i * 4u, 0xFFFFFFFFu);
        put_float(UV_AT + i * 16u, u[i] * q[i]);
        put_float(UV_AT + i * 16u + 4u, 0.125f * q[i]);
        put_float(UV_AT + i * 16u + 8u, 0.0f);
        put_float(UV_AT + i * 16u + 12u, q[i]);
    }
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    /* At pixel (4,3), the projected sample is 5/24 of the way from red to blue. */
    CHECK(color_near(pixel(4, 3), 0xFFCA0035u, 2));

    setup_dxt1_texture(0xFFFFu, 0, 0);
    put32(DIFF_AT, 0xFFFF0000u);
    put32(DIFF_AT + 4, 0xFF00FF00u);
    put32(DIFF_AT + 8, 0xFF0000FFu);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0xFFAC1E35u, 2));
}

static void extended_projective_divisor_test(unsigned kind)
{
    Nv2aCombiner rc = synthetic_combiner();
    float q = kind == 1u ? -1.0f : kind == 2u ? FLT_MIN / 2.0f : 0.0f;
    float u = kind == 1u ? -0.375f : kind == 2u ? q * 0.125f : 0.125f;
    float v = kind == 1u ? -0.125f : kind == 2u ? q * 0.125f : 0.125f;
    setup_dxt1_texture(0xF800u, 0x001Fu, (1u << 2) | (2u << 4) | (3u << 6));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    method(0x1784, 2 | (4 << 4) | (16 << 8));
    for (unsigned i = 0; i < 3; i++) {
        put_float(UV_AT + i * 16u, u);
        put_float(UV_AT + i * 16u + 4u, v);
        put_float(UV_AT + i * 16u + 8u, 0.0f);
        put_float(UV_AT + i * 16u + 12u, q);
    }
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), kind == 1u ? 0xFF0000FFu : 0xFFFF0000u, 2));
}

static void extended_nonfinite_texture_coordinate_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF800u, 0x001Fu, (1u << 2) | (2u << 4) | (3u << 6));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    method(0x1784, 2 | (4 << 4) | (16 << 8));
    for (unsigned i = 0; i < 3; i++) {
        put_float(UV_AT + i * 16u, 0.375f);
        put_float(UV_AT + i * 16u + 4u, NAN);
        put_float(UV_AT + i * 16u + 8u, 0.0f);
        put_float(UV_AT + i * 16u + 12u, 1.0f);
    }
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xFFFF0000u, 2, "non-finite texture coordinate", 0);
}

static void extended_blend_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(0x80C86432u);
    method(0x0304, 1);
    method(0x0344, 0x302);
    method(0x0348, 0x303);
    clear(0xFF204060u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0xBF742030u, 1));

    clear(0xFF204060u);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0xFF204060u);
    method(0x0358, 0x01010000u);
    draw(3);
    flip();
    expect_no_error();
    check_pixel_near(0xBF744060u, 1, "extended color mask", 0);

    method(0x0358, 0x01010101u);
    setup_xrgb_aa_surface();
    method(0x0344, 0x304);
    method(0x0348, 1);
    clear(0xFF204060u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(aa_pixel(8, 3) == 0x00204060u);

    method(0x0344, 0x305);
    method(0x0348, 0);
    clear(0xFF204060u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(aa_pixel(8, 3), 0x00C80000u, 1));
}

static void extended_alpha_pipeline_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    triangle(0x8064C832u);
    clear(0xFF102030u);
    draw(3); /* Populate a legacy untextured pipeline before the extended one. */
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0x8064C832u);

    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    method(0x0300, 1);
    method(0x033C, 0x203);
    method(0x0340, 0x80);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(color_near(pixel(4, 3), 0x80640000u, 1));

    method(0x033C, 0x204);
    clear(0xFF102030u);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(4, 3) == 0xFF102030u);
}

static void extended_rejection_test(const char *which)
{
    const uint32_t format = (2u << 24) | (2u << 20) | (1u << 16) | (0x0Cu << 8) | (2u << 4);
    Nv2aCombiner rc = synthetic_combiner();
    const char *expected = "register-combiner";
    reset_capture();
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    clear(0xFF102030u);

    if (!strcmp(which, "extended-reject-stage-count"))
        method(0x1E60, 9);
    else if (!strcmp(which, "extended-reject-late-stage")) {
        method(0x1E60, 2);
        method(0x0AC4, RC_WORD(6, 8, 0, 0));
    }
    else if (!strcmp(which, "extended-reject-control"))
        method(0x1E60, 0x201);
    else if (!strcmp(which, "extended-reject-rgb-mapping"))
        method(0x1E40, (12u << 4) | (0x28u << 12));
    else if (!strcmp(which, "extended-reject-alpha-mapping"))
        method(0x0AA0, (12u << 4) | (0x38u << 12));
    else if (!strcmp(which, "extended-reject-input"))
        method(0x0AC0, RC_WORD(6, 8, 0, 0));
    else if (!strcmp(which, "extended-reject-destination"))
        method(0x1E40, 4u << 4);
    else if (!strcmp(which, "extended-reject-duplicate"))
        method(0x1E40, (12u << 4) | 12u);
    else if (!strcmp(which, "extended-reject-rgb-flags"))
        method(0x1E40, (12u << 4) | (1u << 20));
    else if (!strcmp(which, "extended-reject-alpha-flags"))
        method(0x0AA0, (12u << 4) | (1u << 18));
    else if (!strcmp(which, "extended-reject-final-special"))
        method(0x0288, RC_WORD(0, 0, 0, 6));
    else if (!strcmp(which, "extended-reject-final-self-reference"))
        method(0x028C, RC_WORD(15, 0, 0x1C, 0x80));
    else if (!strcmp(which, "extended-reject-final-flags"))
        method(0x028C, rc.final1 | 1u);
    else if (!strcmp(which, "extended-reject-program"))
        method(0x1E70, 2);
    else if (!strcmp(which, "extended-reject-later-program"))
        method(0x1E70, 1u | (2u << 10));
    else {
        expected = "extended texture";
        if (!strncmp(which, "extended-reject-stage1-", 23)) {
            setup_dxt1_texture_stage(1, TEX_AT + 8u, 0x07E0u, 0, 0);
            method(0x1E70, 1u | (1u << 5));
            if (!strcmp(which, "extended-reject-stage1-format"))
                method(0x1B44, (format & ~(0xFFu << 8)) | (0x0Du << 8));
            else if (!strcmp(which, "extended-reject-stage1-alias")) {
                expected = "active colour surface";
                method(0x1B40, COLOR_AT);
            } else if (!strcmp(which, "extended-reject-stage1-projective")) {
                expected = "projective divisor";
                method(0x1748, UV_AT + 0x100u);
                method(0x1788, 2 | (4 << 4) | (16 << 8));
                for (unsigned i = 0; i < 3; i++) {
                    put_float(UV_AT + 0x100u + i * 16u, 0.25f);
                    put_float(UV_AT + 0x104u + i * 16u, 0.25f);
                    put_float(UV_AT + 0x108u + i * 16u, 0.0f);
                    put_float(UV_AT + 0x10Cu + i * 16u, INFINITY);
                }
            } else {
                CHECK(0 && "unknown stage-1 rejection test");
                return;
            }
        } else if (!strcmp(which, "extended-reject-format"))
            method(0x1B04, (format & ~(0xFFu << 8)) | (0x0Du << 8));
        else if (!strcmp(which, "extended-reject-dxt3-span") ||
                 !strcmp(which, "extended-reject-dxt5-span")) {
            uint32_t color = strstr(which, "dxt3") ? 0x0Eu : 0x0Fu;
            setup_dxt_alpha_texture_stage(0, TEX_AT, color);
            method(0x1B00, MEM_BYTES - 32u);
        }
        else if (!strcmp(which, "extended-reject-dxt5-stage3-alias")) {
            setup_dxt_alpha_texture_stage(3, TEX_AT, 0x0Fu);
            method(0x1E70, 1u << 15);
            method(0x1BC0, COLOR_AT - 32u);
            expected = "active colour surface";
        }
        else if (!strcmp(which, "extended-reject-cube-span") ||
                 !strcmp(which, "extended-reject-cube-layout")) {
            static const uint16_t faces[6] = {
                0xF800u, 0x07E0u, 0x001Fu, 0xFFFFu, 0xFFE0u, 0x07FFu
            };
            setup_dxt1_cube_texture_stage(2, TEX_AT + 0x1000u, faces);
            method(0x1E70, 1u | (0x11u << 5) | (0x0Bu << 10));
            if (strstr(which, "span")) {
                method(0x1B80, MEM_BYTES - 128u);
                expected = "texture guest-memory span";
            } else
                method(0x1B84, (2u << 24) | (3u << 20) | (1u << 16) |
                               (0x0Cu << 8) | (2u << 4) | 4u);
        }
        else if (!strcmp(which, "extended-reject-mips"))
            method(0x1B04, (format & ~(0xFu << 16)) | (4u << 16));
        else if (!strcmp(which, "extended-reject-mip-limit"))
            method(0x1B04, (2u << 24) | (12u << 20) | (13u << 16) |
                             (0x0Cu << 8) | (2u << 4));
        else if (!strcmp(which, "extended-reject-swizzled-span") ||
                 !strcmp(which, "extended-reject-swizzled-alias")) {
            unsigned stage = strstr(which, "alias") ? 3u : 0u;
            setup_swizzled_texture_stage(stage, TEX_AT, 0x06u, 8, 8, 4, 1);
            method(0x1E70, 1u << (stage * 5u));
            if (stage == 3u) {
                method(0x1BC0, COLOR_AT - 336u);
                expected = "active colour surface";
            } else
                method(0x1B00, MEM_BYTES - 336u);
        }
        else if (!strcmp(which, "extended-reject-swizzled-alignment")) {
            setup_swizzled_texture_stage(0, TEX_AT, 0x05u, 8, 8, 1, 0);
            method(0x1B00, TEX_AT + 1u);
        }
        else if (!strcmp(which, "extended-reject-mip-span") ||
                 !strcmp(which, "extended-reject-mip-stage3-alias")) {
            setup_dxt_mip_texture_stage(3, TEX_AT, 0x0Fu, 6u, 8u, 8u);
            method(0x1E70, 1u << 15);
            if (strstr(which, "alias")) {
                method(0x1BC0, COLOR_AT - 96u);
                expected = "active colour surface";
            } else
                method(0x1BC0, MEM_BYTES - 96u);
        }
        else if (!strcmp(which, "extended-reject-mip-lod-bias") ||
                 !strcmp(which, "extended-reject-mip-lod-min") ||
                 !strcmp(which, "extended-reject-mip-lod-max")) {
            setup_dxt_mip_texture_stage(0, TEX_AT, 0x0Cu, 6u, 8u, 8u);
            expected = "extended texture mip LOD state";
            if (strstr(which, "bias"))
                method(0x1B14, (2u << 24) | (6u << 16) | 1u);
            else if (strstr(which, "-min"))
                method(0x1B0C, (1u << 30) | (1u << 18) | (3u << 6));
            else
                method(0x1B0C, (1u << 30) | (2u << 6));
        }
        else if (!strcmp(which, "extended-reject-dimensions"))
            method(0x1B04, (format & ~(0xFu << 20)) | (1u << 20));
        else if (!strcmp(which, "extended-reject-address"))
            method(0x1B08, 0x00030300u);
        else if (!strcmp(which, "extended-reject-border"))
            method(0x1B08, 0x00030403u);
        else if (!strcmp(which, "extended-reject-filter"))
            method(0x1B14, (3u << 24) | (6u << 16));
        else if (!strncmp(which, "extended-reject-conv-", 21)) {
            uint32_t kernel = strstr(which, "quincunx") ? 1u
                            : strstr(which, "gaussian") ? 2u : 7u;
            uint32_t min = strstr(which, "-conv-mag-") ? 6u : 7u;
            uint32_t mag = strstr(which, "-conv-min-") ? 2u : 4u;
            expected = "unsupported extended texture convolution filter";
            method(0x1B14, (mag << 24) | (min << 16) | (kernel << 13));
        }
        else if (!strcmp(which, "extended-reject-signed"))
            method(0x1B14, (1u << 31) | (2u << 24) | (6u << 16));
        else if (!strcmp(which, "extended-reject-disabled"))
            method(0x1B0C, 0);
        else if (!strcmp(which, "extended-reject-alphakill"))
            method(0x1B0C, (1u << 30) | (1u << 2));
        else if (!strcmp(which, "extended-reject-colorkey"))
            method(0x1B0C, (1u << 30) | 1u);
        else if (!strcmp(which, "extended-reject-anisotropy"))
            method(0x1B0C, (1u << 30) | (1u << 4));
        else if (!strcmp(which, "extended-reject-span"))
            method(0x1B00, MEM_BYTES);
        else if (!strcmp(which, "extended-reject-alignment"))
            method(0x1B00, TEX_AT + 4u);
        else if (!strcmp(which, "extended-reject-linear-pitch") ||
                 !strcmp(which, "extended-reject-linear-span") ||
                 !strcmp(which, "extended-reject-linear-alignment")) {
            setup_linear_texture(TEX_AT, 0x1Eu, 4u, 4u, 24u, 0x01032000u);
            if (strstr(which, "pitch")) {
                method(0x1B10, 12u << 16);
                expected = "extended texture dimensions";
            } else {
                method(0x1B00, strstr(which, "span") ? MEM_BYTES - 16u : TEX_AT + 1u);
                expected = "texture guest-memory span";
            }
        }
        else if (!strncmp(which, "extended-reject-linear16-", 25)) {
            setup_linear_texture(TEX_AT, 0x10u, 4u, 4u, 12u, 0x01012000u);
            if (strstr(which, "pitch")) {
                method(0x1B10, 4u << 16);
                expected = "extended texture dimensions";
            } else {
                method(0x1B00, strstr(which, "span") ? MEM_BYTES - 40u : TEX_AT + 1u);
                expected = "texture guest-memory span";
            }
        }
        else if (!strcmp(which, "extended-reject-active-alias")) {
            expected = "active colour surface";
            method(0x1B00, COLOR_AT);
        } else if (!strcmp(which, "extended-reject-depth-alias")) {
            expected = "depth/stencil surface";
            setup_depth(ZETA_AT);
            depth_clear(3, 0xFFFFFF00u);
            method(0x1B00, ZETA_AT);
        } else if (!strncmp(which, "extended-reject-projective-", 27)) {
            float q = !strcmp(which, "extended-reject-projective-overflow")
                    ? FLT_MIN : INFINITY;
            expected = "projective divisor";
            method(0x1784, 2 | (4 << 4) | (16 << 8));
            for (unsigned i = 0; i < 3; i++) {
                put_float(UV_AT + i * 16u,
                          !strcmp(which, "extended-reject-projective-overflow") ? 16.0f : 0.25f);
                put_float(UV_AT + i * 16u + 4u, 0.25f);
                put_float(UV_AT + i * 16u + 8u, 0.0f);
                put_float(UV_AT + i * 16u + 12u, q);
            }
        } else {
            CHECK(0 && "unknown extended rejection test");
            return;
        }
    }

    draw(3);
    flip();
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), expected));
    CHECK(s_present_count == 0 && s_framebuffer_info_count == 0 && s_ab_frame == 0);
    CHECK(pixel(4, 3) == 0xA5A5A5A5u);
}

static void framebuffer_info_test(int immediate, int passthrough)
{
    uint32_t selected_va = COLOR_AT;
    reset_capture();
    setup_xrgb_aa_surface();
    put32(COLOR_AT, 0xA1745230u);
    if (passthrough == 1) {
        set_clear_rect(WIDTH, HEIGHT, WIDTH + 1, HEIGHT + 1);
        clear(0xFF214365u);
    } else if (passthrough == 2) {
        method(0x0214, ZETA_AT);
        depth_clear(3, 0x456789A7u);
    } else {
        clear(0xFF214365u);
    }
    if (passthrough == 2) {
        selected_va = COLOR_AT + AA_PITCH * HEIGHT;
        put32(selected_va, 0xA1745230u);
        method(0x0210, selected_va);
    } else {
        method(0x0208, 0x0008);
        method(0x0210, COLOR_AT + AA_PITCH * HEIGHT);
        method(0x020C, 0);
    }
    if (immediate)
        method(0x0100, 0x300);
    else
        flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 1 && s_present_count == 1);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_DESCRIPTOR &&
          s_events[1] == EVENT_PRESENT);
    CHECK(s_framebuffer_info.guest_va == selected_va && s_framebuffer_info.pitch == AA_PITCH);
    CHECK(s_framebuffer_info.width == AA_WIDTH && s_framebuffer_info.height == HEIGHT);
    CHECK(s_framebuffer_info.pixel_format == BW_METAL_PIXEL_BGRX8_ZERO);
    CHECK(s_framebuffer_info.aa_sx == 2 && s_framebuffer_info.aa_sy == 1);
    CHECK(s_present_va == s_framebuffer_info.guest_va && s_present_pitch == s_framebuffer_info.pitch);
    CHECK(s_framebuffer_info_pixel == (passthrough ? 0xA1745230u : 0x00214365u));
    CHECK(s_present_pixel == s_framebuffer_info_pixel);
}

enum { SURFACE_XRGB_SINGLE, SURFACE_XRGB_AA, SURFACE_ARGB_SINGLE };

static void setup_color_mode(unsigned mode, uint32_t address)
{
    if (mode == SURFACE_XRGB_AA) {
        setup_xrgb_aa_surface();
        method(0x0210, address);
    } else if (mode == SURFACE_XRGB_SINGLE) {
        setup_xrgb_single_surface(address);
    } else {
        method(0x0208, 0x0108);
        method(0x020C, PITCH);
        method(0x0210, address);
    }
}

static void flip_mode(int immediate)
{
    if (immediate)
        method(0x0100, 0x300);
    else
        flip();
}

static float reference_xrgb_channel(const uint8_t *source, int x, int y, unsigned shift)
{
    uint32_t color;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= (int)AA_WIDTH) x = AA_WIDTH - 1;
    if (y >= (int)HEIGHT) y = HEIGHT - 1;
    memcpy(&color, source + (size_t)y * AA_PITCH + (size_t)x * 4u, sizeof color);
    return (float)((color >> shift) & 255u) / 255.0f;
}

static uint32_t reference_legacy_gaussian(const uint8_t *source, float u, float v)
{
    uint32_t result = 0;
    for (unsigned shift = 0; shift <= 16; shift += 8) {
        float sum = 0.0f;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                float x = u + (float)dx - 0.5f, y = v + (float)dy - 0.5f;
                int ix = (int)floorf(x), iy = (int)floorf(y);
                float fx = x - (float)ix, fy = y - (float)iy;
                float a = reference_xrgb_channel(source, ix, iy, shift);
                float b = reference_xrgb_channel(source, ix + 1, iy, shift);
                float c = reference_xrgb_channel(source, ix, iy + 1, shift);
                float d = reference_xrgb_channel(source, ix + 1, iy + 1, shift);
                float sample = (a * (1.0f - fx) + b * fx) * (1.0f - fy) +
                               (c * (1.0f - fx) + d * fx) * fy;
                sum += sample * (float)((2 - abs(dx)) * (2 - abs(dy))) / 16.0f;
            }
        }
        result |= (uint32_t)lroundf(sum * 255.0f) << shift;
    }
    return result;
}

static void framebuffer_xrgb_convolution_approx_test(int immediate)
{
    const uint32_t destination = COLOR_AT + 0x2000u;
    const uint32_t other_at = COLOR_AT + 0x4000u;
    uint8_t source[AA_PITCH * HEIGHT], other[PITCH * HEIGHT];
    Nv2aCombiner rc = synthetic_combiner();
    static const struct { float u, v; uint32_t expected; } cases[] = {
        {6.5f, 3.5f, 0x00705888u}, {8.5f, 4.5f, 0x0060645Cu},
        {0.5f, 0.5f, 0x00303018u}, {-3.0f, 5.5f, 0x00404040u},
        {AA_WIDTH - 0.5f, HEIGHT - 0.5f, 0x00505018u},
        {AA_WIDTH + 3.0f, HEIGHT + 3.0f, 0x00404000u},
        {7.0f, 4.0f, 0x00576984u}, {15.0f, 6.0f, 0x00606060u},
    };

    reset_capture();
    memset(s_mem + COLOR_AT, 0x79, AA_PITCH * HEIGHT);
    memset(s_mem + destination, 0x6B, PITCH * HEIGHT);
    memset(s_mem + other_at, 0x37, PITCH * HEIGHT);
    memcpy(other, s_mem + other_at, sizeof other);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++)
            put32(COLOR_AT + y * AA_PITCH + x * 4u,
                  ((0x41u + x + y) << 24) | (((x + 2u * y) & 3u) * 64u << 16) |
                  (((2u * x + y) & 3u) * 64u << 8) | (((x ^ y) & 3u) * 64u));
    memcpy(source, s_mem + COLOR_AT, sizeof source);
    setup_xrgb_aa_surface();
    set_clear_rect(3, 3, 3, 3);
    clear(0xFF4080C0u);
    CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
    setup_xrgb_single_surface(destination);
    flip_mode(immediate);
    expect_no_error();
    CHECK(s_present_count == 1 && s_framebuffer_info_count == 1 && s_ab_frame == 1);
    CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_framebuffer_info.aa_sx == 2);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_DESCRIPTOR && s_events[1] == EVENT_PRESENT);
    CHECK(aa_pixel(6, 3) == 0x004080C0u && aa_pixel(7, 3) == 0x004080C0u);
    CHECK(memcmp(other, s_mem + other_at, sizeof other) == 0);
    memcpy(source, s_mem + COLOR_AT, sizeof source);
    s_probe_x = 4;
    s_probe_y = 3;
    s_capture_probe = 1;
    set_clear_rect(0, 0, WIDTH - 1u, HEIGHT - 1u);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);

    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (i == 6u) {
            put32(COLOR_AT + 4u * AA_PITCH + 7u * 4u, 0x5540C080u);
            memcpy(source, s_mem + COLOR_AT, sizeof source);
        }
        uint32_t expected = reference_legacy_gaussian(source, cases[i].u, cases[i].v);
        CHECK(expected == cases[i].expected);
        uint32_t before = surface_pixel(destination, PITCH, 4, 3);
        setup_xrgb_single_surface(destination);
        triangle(0xFFFFFFFFu);
        if (i == 7u) {
            method(0x1784, 2 | (4 << 4) | (16 << 8));
            for (unsigned j = 0; j < 3; j++) {
                put_float(UV_AT + j * 16u, 2.0f * cases[i].u);
                put_float(UV_AT + j * 16u + 4u, 2.0f * cases[i].v);
                put_float(UV_AT + j * 16u + 8u, 0.0f);
                put_float(UV_AT + j * 16u + 12u, 2.0f);
            }
        } else {
            set_triangle_uv(cases[i].u, cases[i].v);
        }
        clear(0xFF010203u);
        draw(3);
        CHECK(surface_pixel(destination, PITCH, 4, 3) == before);
        CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
        setup_xrgb_single_surface(other_at);
        flip_mode(immediate);
        expect_no_error();
        CHECK(surface_pixel(destination, PITCH, 4, 3) == expected);
        CHECK(surface_pixel(destination, PITCH, 0, 0) == 0x00010203u);
        CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
        CHECK(memcmp(other, s_mem + other_at, sizeof other) == 0);
        CHECK(s_framebuffer_info_count == i + 2u && s_present_count == (int)i + 2);
        CHECK(s_framebuffer_info.guest_va == destination && s_present_va == destination);
        CHECK(s_framebuffer_info.pitch == PITCH && s_present_pitch == PITCH);
        CHECK(s_framebuffer_info.pixel_format == BW_METAL_PIXEL_BGRX8_ZERO);
        CHECK(s_framebuffer_info.aa_sx == 1 && s_framebuffer_info.aa_sy == 1);
        CHECK(s_framebuffer_info_pixel == 0x00010203u && s_present_pixel == 0x00010203u);
        CHECK(s_framebuffer_probe_pixel == expected && s_present_probe_pixel == expected);
        CHECK(s_event_count == (int)(2u * (i + 2u)) &&
              s_events[2u * (i + 1u)] == EVENT_DESCRIPTOR &&
              s_events[2u * (i + 1u) + 1u] == EVENT_PRESENT);
        int padding_ok = 1;
        for (unsigned y = 0; y < HEIGHT; y++)
            for (unsigned x = WIDTH * 4u; x < PITCH; x++)
                padding_ok &= s_mem[destination + y * PITCH + x] == 0x6B;
        CHECK(padding_ok);
    }

    rc.color_icw[0] = RC_WORD(4, 0x18, 0, 0);
    setup_combiner(&rc);
    setup_xrgb_single_surface(destination);
    method(0x1784, 2 | (2 << 4) | (8 << 8));
    triangle(0xFFFFFFFFu);
    set_triangle_uv(7.0f, 4.0f);
    clear(0xFF010203u);
    draw(3);
    flip_mode(immediate);
    expect_no_error();
    CHECK(surface_pixel(destination, PITCH, 4, 3) == 0x00FFFFFFu);
    CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
}

static void framebuffer_xrgb_transition_test(unsigned from, unsigned to, int immediate)
{
    const uint32_t next_at = COLOR_AT + 0x2000u;
    const uint32_t source = 0x8064C832u;
    uint32_t from_pitch = from == SURFACE_XRGB_AA ? AA_PITCH : PITCH;
    uint32_t to_pitch = to == SURFACE_XRGB_AA ? AA_PITCH : PITCH;
    uint32_t from_aa = from == SURFACE_XRGB_AA ? 2u : 1u;
    uint32_t to_aa = to == SURFACE_XRGB_AA ? 2u : 1u;
    uint32_t from_format = from == SURFACE_ARGB_SINGLE
                         ? BW_METAL_PIXEL_BGRA8 : BW_METAL_PIXEL_BGRX8_ZERO;
    uint32_t to_format = to == SURFACE_ARGB_SINGLE
                       ? BW_METAL_PIXEL_BGRA8 : BW_METAL_PIXEL_BGRX8_ZERO;
    uint32_t from_clear = from == SURFACE_ARGB_SINGLE ? 0xFF214365u : 0x00214365u;
    uint32_t from_draw = from == SURFACE_ARGB_SINGLE ? source : source & 0x00FFFFFFu;
    uint32_t to_draw = to == SURFACE_ARGB_SINGLE ? source : source & 0x00FFFFFFu;

    reset_capture();
    memset(s_mem + COLOR_AT, 0xA5, from_pitch * HEIGHT);
    memset(s_mem + next_at, 0x6B, to_pitch * HEIGHT);
    setup_color_mode(from, COLOR_AT);
    clear(0xFF214365u);
    triangle(source);
    draw(3);
    setup_color_mode(to, next_at);
    CHECK(surface_pixel(COLOR_AT, from_pitch, 0, 0) == 0xA5A5A5A5u);
    CHECK(surface_pixel(COLOR_AT, from_pitch, 4u * from_aa, 3) == 0xA5A5A5A5u);
    CHECK(surface_pixel(next_at, to_pitch, 0, 0) == 0x6B6B6B6Bu);

    flip_mode(immediate);
    expect_no_error();
    CHECK(s_framebuffer_info_count == 1 && s_present_count == 1);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_DESCRIPTOR && s_events[1] == EVENT_PRESENT);
    CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_framebuffer_info.pitch == from_pitch);
    CHECK(s_framebuffer_info.width == WIDTH * from_aa && s_framebuffer_info.height == HEIGHT);
    CHECK(s_framebuffer_info.pixel_format == from_format);
    CHECK(s_framebuffer_info.aa_sx == from_aa && s_framebuffer_info.aa_sy == 1);
    CHECK(s_framebuffer_info_pixel == from_clear && s_present_pixel == from_clear);
    CHECK(s_present_va == COLOR_AT && s_present_pitch == from_pitch);
    CHECK(surface_pixel(COLOR_AT, from_pitch, 4u * from_aa, 3) == from_draw);
    CHECK(surface_pixel(next_at, to_pitch, 0, 0) == 0x6B6B6B6Bu);

    triangle(source);
    draw(3);
    flip_mode(immediate);
    expect_no_error();
    CHECK(s_framebuffer_info_count == 2 && s_present_count == 2 && s_ab_frame == 2);
    CHECK(s_event_count == 4 && s_events[2] == EVENT_DESCRIPTOR && s_events[3] == EVENT_PRESENT);
    CHECK(s_framebuffer_info.guest_va == next_at && s_framebuffer_info.pitch == to_pitch);
    CHECK(s_framebuffer_info.width == WIDTH * to_aa && s_framebuffer_info.height == HEIGHT);
    CHECK(s_framebuffer_info.pixel_format == to_format);
    CHECK(s_framebuffer_info.aa_sx == to_aa && s_framebuffer_info.aa_sy == 1);
    CHECK(s_framebuffer_info_pixel == 0x6B6B6B6Bu && s_present_pixel == 0x6B6B6B6Bu);
    CHECK(s_present_va == next_at && s_present_pitch == to_pitch);
    CHECK(surface_pixel(next_at, to_pitch, 4u * to_aa, 3) == to_draw);
    CHECK(surface_pixel(COLOR_AT, from_pitch, 0, 0) == from_clear);
    CHECK(surface_pixel(COLOR_AT, from_pitch, 4u * from_aa, 3) == from_draw);
}

static void framebuffer_xrgb_single_passthrough_test(int scenario)
{
    reset_capture();
    setup_xrgb_single_surface(COLOR_AT);
    put32(COLOR_AT, 0xA1745230u);
    if (scenario == 1) {
        set_clear_rect(WIDTH, HEIGHT, WIDTH + 1, HEIGHT + 1);
        clear(0xFF214365u);
        method(0x0208, 0x0108);
        method(0x0210, COLOR_AT + PITCH * HEIGHT);
        method(0x020C, 0);
    } else if (scenario == 2) {
        method(0x0208, 0x0124u);
        method(0x020C, (PITCH << 16) | PITCH);
        method(0x0214, ZETA_AT);
        depth_clear(3, 0x456789A7u);
    }
    flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 1 && s_present_count == 1 && s_ab_frame == 1);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_DESCRIPTOR && s_events[1] == EVENT_PRESENT);
    CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_framebuffer_info.pitch == PITCH);
    CHECK(s_framebuffer_info.width == WIDTH && s_framebuffer_info.height == HEIGHT);
    CHECK(s_framebuffer_info.pixel_format == BW_METAL_PIXEL_BGRX8_ZERO);
    CHECK(s_framebuffer_info.aa_sx == 1 && s_framebuffer_info.aa_sy == 1);
    CHECK(s_framebuffer_info_pixel == 0xA1745230u && s_present_pixel == 0xA1745230u);
}

static void framebuffer_xrgb_convolution_reject_test(unsigned min, unsigned mag, int immediate)
{
    const uint32_t next_at = COLOR_AT + 0x2000u;
    uint8_t source[AA_PITCH * HEIGHT], destination[PITCH * HEIGHT];
    BwMetalFramebuffer descriptor;
    Nv2aCombiner rc = synthetic_combiner();
    reset_capture();
    s_probe_x = 8;
    s_probe_y = 3;
    s_capture_probe = 1;
    memset(s_mem + next_at, 0x6B, PITCH * HEIGHT);
    setup_xrgb_aa_surface();
    clear(0xFF214365u);
    triangle(0x8064C832u);
    draw(3);
    setup_xrgb_single_surface(next_at);
    flip_mode(immediate);
    expect_no_error();
    CHECK(s_present_count == 1 && s_framebuffer_info_count == 1 && s_ab_frame == 1);
    CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_framebuffer_info.aa_sx == 2);
    CHECK(aa_pixel(8, 3) == 0x0064C832u);
    CHECK(s_framebuffer_probe_pixel == 0x0064C832u && s_present_probe_pixel == 0x0064C832u);

    memcpy(source, s_mem + COLOR_AT, sizeof source);
    memcpy(destination, s_mem + next_at, sizeof destination);
    descriptor = s_framebuffer_info;
    setup_xrgb_convolution_texture(COLOR_AT, (mag << 24) | (min << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    draw(3);
    CHECK(bw_metal_backend_error() &&
          strstr(bw_metal_backend_error(), "unsupported extended texture convolution filter (quincunx)"));
    flip_mode(immediate);
    CHECK(s_present_count == 1 && s_framebuffer_info_count == 1 && s_ab_frame == 1);
    CHECK(s_event_count == 2 && s_events[0] == EVENT_DESCRIPTOR && s_events[1] == EVENT_PRESENT);
    CHECK(memcmp(&descriptor, &s_framebuffer_info, sizeof descriptor) == 0);
    CHECK(s_framebuffer_probe_pixel == 0x0064C832u && s_present_probe_pixel == 0x0064C832u);
    CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
    CHECK(memcmp(destination, s_mem + next_at, sizeof destination) == 0);
    CHECK(surface_pixel(next_at, PITCH, 4, 3) == 0x6B6B6B6Bu);
    CHECK(aa_pixel(8, 3) == 0x0064C832u);
}

static void quincunx_approx_rejection_test(const char *which)
{
    const uint32_t destination = COLOR_AT + 0x2000u;
    const uint32_t format = (1u << 16) | (0x1Eu << 8) | (2u << 4);
    uint8_t source[AA_PITCH * HEIGHT], target[PITCH * HEIGHT];
    Nv2aCombiner rc = synthetic_combiner();
    const char *expected = "unsupported quincunx approximation";
    reset_capture();
    memset(s_mem + destination, 0x6B, sizeof target);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);

    if (!strcmp(which, "quincunx-approx-reject-format"))
        method(0x1B04, (format & ~(0xFFu << 8)) | (0x12u << 8));
    else if (!strcmp(which, "quincunx-approx-reject-cube"))
        method(0x1B04, format | 4u);
    else if (!strcmp(which, "quincunx-approx-reject-mips"))
        method(0x1B04, (format & ~(15u << 16)) | (2u << 16));
    else if (!strcmp(which, "quincunx-approx-reject-wrap"))
        method(0x1B08, 0x00030301u);
    else if (!strcmp(which, "quincunx-approx-reject-signed"))
        method(0x1B14, (1u << 31) | (4u << 24) | (7u << 16) | (1u << 13));
    else if (!strcmp(which, "quincunx-approx-reject-disabled"))
        method(0x1B0C, 0);
    else if (!strcmp(which, "quincunx-approx-reject-target-argb"))
        setup_color_mode(SURFACE_ARGB_SINGLE, destination);
    else if (!strcmp(which, "quincunx-approx-reject-target-aa"))
        setup_color_mode(SURFACE_XRGB_AA, destination);
    else if (!strcmp(which, "quincunx-approx-reject-blend")) {
        expected = "blending with quincunx approximation is unsupported";
        blend_state(1, 0, 0x8006u, 0);
    }
    else if (!strcmp(which, "quincunx-approx-reject-width"))
        method(0x1B1C, ((AA_WIDTH - 1u) << 16) | HEIGHT);
    else if (!strcmp(which, "quincunx-approx-reject-height"))
        method(0x1B1C, (AA_WIDTH << 16) | (HEIGHT - 1u));
    else if (!strcmp(which, "quincunx-approx-reject-pitch")) {
        expected = "invalid quincunx approximation texture guest-memory span";
        method(0x1B10, (AA_WIDTH * 4u - 4u) << 16);
    } else if (!strcmp(which, "quincunx-approx-reject-unaligned")) {
        expected = "invalid quincunx approximation texture guest-memory span";
        method(0x1B00, COLOR_AT + 1u);
    } else if (!strcmp(which, "quincunx-approx-reject-span")) {
        expected = "invalid quincunx approximation texture guest-memory span";
        method(0x1B00, MEM_BYTES - 4u);
    } else if (!strcmp(which, "quincunx-approx-reject-active-alias")) {
        expected = "active colour surface";
        method(0x1B00, destination);
    } else if (!strcmp(which, "quincunx-approx-reject-depth-alias")) {
        expected = "depth/stencil surface";
        setup_depth(ZETA_AT);
        depth_clear(3, 0xFFFFFF00u);
        setup_xrgb_single_surface(destination);
        method(0x1B00, ZETA_AT);
    } else {
        CHECK(0 && "unknown quincunx approximation rejection test");
        return;
    }

    memcpy(source, s_mem + COLOR_AT, sizeof source);
    memcpy(target, s_mem + destination, sizeof target);
    draw(3);
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), expected));
    flip();
    CHECK(s_present_count == 0 && s_framebuffer_info_count == 0 && s_ab_frame == 0);
    CHECK(s_event_count == 0);
    CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
    CHECK(memcmp(target, s_mem + destination, sizeof target) == 0);
}

static void quincunx_approx_lifecycle_test(void)
{
    const uint32_t destination = COLOR_AT + 0x2000u;
    Nv2aCombiner rc = synthetic_combiner();

    CHECK(setenv("BW_METAL_QUINCUNX_APPROX", "0", 1) == 0);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    draw(3);
    flip();
    expect_no_error();

    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    setup_surface(1);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    CHECK(setenv("BW_METAL_QUINCUNX_APPROX", "1", 1) == 0);
    draw(3);
    CHECK(bw_metal_backend_error() &&
          strstr(bw_metal_backend_error(), "unsupported extended texture convolution filter (quincunx)"));

    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    setup_surface(1);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    draw(3);
    flip();
    expect_no_error();
}

static void quincunx_approx_reference_sweep_test(void)
{
    const uint32_t destination = COLOR_AT + 0x2000u;
    uint8_t source[AA_PITCH * HEIGHT];
    Nv2aCombiner rc = synthetic_combiner();
    unsigned mismatches = 0;
    memset(source, 0x79, sizeof source);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++) {
            uint32_t value = ((x * 19u + y * 31u) & 255u) << 24 |
                             ((x * 37u + y * 17u) & 255u) << 16 |
                             ((x * 13u + y * 43u) & 255u) << 8 |
                             ((x * 53u + y * 7u) & 255u);
            memcpy(source + y * AA_PITCH + x * 4u, &value, sizeof value);
        }
    memcpy(s_mem + COLOR_AT, source, sizeof source);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    for (unsigned i = 0; i < 4096; i++) {
        float u = (float)((i * 193u + 37u) % 3700u) / 100.0f - 2.0f;
        float v = (float)((i * 97u + 11u) % 1700u) / 100.0f - 2.0f;
        uint32_t expected = reference_legacy_gaussian(source, u, v);
        triangle(0xFFFFFFFFu);
        set_triangle_uv(u, v);
        draw(3);
        flip();
        expect_no_error();
        uint32_t actual = surface_pixel(destination, PITCH, 4, 3);
        if (actual != expected) {
            if (mismatches < 4)
                fprintf(stderr, "Synthetic sample %u: expected %08X, got %08X\n",
                        i, expected, actual);
            mismatches++;
        }
    }
    if (mismatches)
        fprintf(stderr, "Legacy Gaussian sweep mismatched %u synthetic samples\n", mismatches);
    CHECK(mismatches == 0);
    CHECK(memcmp(source, s_mem + COLOR_AT, sizeof source) == 0);
}

static void framebuffer_info_stale_test(void)
{
    reset_capture();
    setup_xrgb_aa_surface();
    clear(0xFF214365u);
    flip();
    expect_no_error();
    put32(COLOR_AT, 0xA1765432u);
    method(0x0208, 0x0128);
    method(0x020C, (PITCH << 16) | PITCH);
    method(0x0210, COLOR_AT + AA_PITCH * HEIGHT);
    method(0x0214, ZETA_AT);
    depth_clear(3, 0x456789A7u);
    flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 2 && s_present_count == 2);
    CHECK(s_framebuffer_info.guest_va == COLOR_AT && s_framebuffer_info.pitch == AA_PITCH);
    CHECK(s_framebuffer_info.width == AA_WIDTH && s_framebuffer_info.height == HEIGHT);
    CHECK(s_framebuffer_info.pixel_format == BW_METAL_PIXEL_BGRX8_ZERO &&
          s_framebuffer_info.aa_sx == 2 && s_framebuffer_info.aa_sy == 1);
    CHECK(s_framebuffer_info_pixel == 0xA1765432u && s_present_pixel == 0xA1765432u);
}

static void framebuffer_info_reject_test(void)
{
    reset_capture();
    setup_xrgb_aa_surface();
    s_framebuffer_info_accept = 0;
    clear(0xFF214365u);
    flip();
    CHECK(bw_metal_backend_error() &&
          strstr(bw_metal_backend_error(), "presenter rejected framebuffer descriptor"));
    CHECK(s_framebuffer_info_count == 1 && s_present_count == 0 && s_ab_frame == 0);
    CHECK(s_event_count == 1 && s_events[0] == EVENT_DESCRIPTOR);
    CHECK(s_framebuffer_info_pixel == 0x00214365u);
}

static void framebuffer_info_lifecycle_test(void)
{
    reset_capture();
    clear(0xFF214365u);
    flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 1);
    CHECK(s_framebuffer_info.pixel_format == BW_METAL_PIXEL_BGRA8 &&
          s_framebuffer_info.width == WIDTH && s_framebuffer_info.aa_sx == 1);
    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    clear(0xFF123456u);
    flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 1);
    bw_metal_backend_stop();
    bw_metal_backend_set_framebuffer_callback(capture_framebuffer_info);
    CHECK(bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
    clear(0xFF789ABCu);
    flip();
    expect_no_error();
    CHECK(s_framebuffer_info_count == 2);
}

static atomic_int s_error_poll_started, s_error_poll_done, s_error_poll_seen;

static void *poll_error(void *unused)
{
    (void)unused;
    for (;;) {
        int done = atomic_load(&s_error_poll_done);
        const char *error = bw_metal_backend_error();
        if (error && strstr(error, "unsupported depth"))
            atomic_store(&s_error_poll_seen, 1);
        atomic_store(&s_error_poll_started, 1);
        if (done)
            break;
    }
    return NULL;
}

static void error_thread_test(void)
{
    pthread_t reader;
    if (pthread_create(&reader, NULL, poll_error, NULL)) {
        CHECK(0 && "could not start error reader");
        return;
    }
    while (!atomic_load(&s_error_poll_started))
        sched_yield();
    clear(0xFF123456u);
    triangle(0xFFFFFFFFu);
    method(0x030C, 1);
    draw(3);
    reset_capture();
    flip();
    atomic_store(&s_error_poll_done, 1);
    pthread_join(reader, NULL);
    CHECK(atomic_load(&s_error_poll_seen));
    CHECK(s_present_count == 0 && pixel(0, 0) == 0xA5A5A5A5u);
}

static int s_mock_sync_fails;
static int s_mock_remap;
static uint32_t s_mock_sync_va, s_mock_sync_pitch;
static const uint32_t s_sync_pixel = 0xFF123456u;
static const uint32_t s_flip_pixel = 0xFFC0783Au;

static void mock_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                       uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    (void)s; (void)rs; (void)flags; (void)argb; (void)zstencil;
}

static void mock_flip(void)
{
    event(EVENT_FLIP);
    put32(COLOR_AT, s_flip_pixel);
}

static int mock_sync(uint32_t color_va, uint32_t pitch)
{
    event(EVENT_SYNC);
    s_mock_sync_va = color_va;
    s_mock_sync_pitch = pitch;
    if (s_mock_sync_fails)
        return 0;
    if (color_va != COLOR_AT || pitch != PITCH)
        return 0;
    put32(color_va, s_sync_pixel);
    if (s_mock_remap)
        s_contig_high = COLOR_AT + 1;
    return 1;
}

static int mock_prepare(uint32_t color_va, uint32_t pitch)
{
    event(EVENT_SYNC);
    s_mock_sync_va = color_va;
    s_mock_sync_pitch = pitch;
    return color_va == COLOR_AT && pitch == PITCH;
}

static int mock_publish(uint32_t color_va, uint32_t pitch)
{
    event(EVENT_PUBLISH);
    if (color_va != COLOR_AT || pitch != PITCH)
        return 0;
    put32(color_va, s_sync_pixel);
    return 1;
}

static const Nv2aBackend s_mock_backend = {mock_clear, NULL, mock_flip};
static const Nv2aBackend s_other_backend = {mock_clear, NULL, mock_flip};

static uint32_t dumped_first_pixel(const char *path)
{
    unsigned char bgr[3] = {0};
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return 0;
    CHECK(fseek(f, 54 + (HEIGHT - 1) * ((WIDTH * 3 + 3) & ~3u), SEEK_SET) == 0);
    CHECK(fread(bgr, 1, sizeof bgr, f) == sizeof bgr);
    fclose(f);
    return ((uint32_t)bgr[2] << 16) | ((uint32_t)bgr[1] << 8) | bgr[0];
}

static void mock_order_test(const char *which)
{
    char prefix[128], path[144];
    int checked = strstr(which, "checked") != NULL;
    int immediate = strstr(which, "immediate") != NULL;
    int legacy_pre = strstr(which, "legacy-pre") != NULL;
    int failure = strstr(which, "failure") != NULL;
    const uint32_t old_pixel = 0xFFA0B0C0u;

    snprintf(prefix, sizeof prefix, "metal-%s-", which);
    snprintf(path, sizeof path, "%s00000.bmp", prefix);
    remove(path);
    setenv("RECOMP_FB_DUMP", prefix, 1);
    setenv("RECOMP_FB_DUMP_FLIPS", "1", 1);
    setenv("BW_DUMP_AFTER_FLIP", legacy_pre ? "0" : "1", 1);
    put32(COLOR_AT, old_pixel);
    s_mock_sync_fails = failure;
    s_mock_remap = strstr(which, "remap") != NULL;
    if (checked)
        bw_backend_register_with_present_ops(&s_mock_backend, mock_sync, NULL);
    else {
        bw_backend_register_with_present_ops(&s_mock_backend, mock_sync, NULL);
        nv2a_backend_register(&s_mock_backend);
    }
    clear(0);
    if (strstr(which, "rebind-aa")) {
        if (!checked) {
            method(0x0200, (WIDTH / 2) << 16);
            method(0x0204, (HEIGHT / 2) << 16);
        }
        method(0x0208, 0x2008);
    }
    if (checked) {
        if (strstr(which, "preflip"))
            s_contig_high = COLOR_AT + 1;
        method(0x0210, COLOR_AT + PITCH * HEIGHT);
        method(0x020C, 0);
    }
    reset_capture();
    if (immediate)
        method(0x0100, 0x300);
    else
        flip();

    if (checked) {
        CHECK(s_mock_sync_va == COLOR_AT && s_mock_sync_pitch == PITCH);
        CHECK(s_event_count == (failure ? 2 : 3));
        CHECK(s_events[0] == EVENT_SYNC);
        CHECK(s_events[failure ? 1 : 2] == EVENT_FLIP);
        if (failure) {
            FILE *f = fopen(path, "rb");
            CHECK(s_present_count == 0 && f == NULL);
            if (f)
                fclose(f);
        } else {
            CHECK(s_events[1] == EVENT_PRESENT);
            CHECK(s_present_count == 1 && s_present_va == COLOR_AT);
            CHECK(s_present_aa == 1);
            CHECK(s_present_pixel == s_sync_pixel);
            CHECK(dumped_first_pixel(path) == (s_sync_pixel & 0xFFFFFFu));
        }
    } else {
        CHECK(s_event_count == 2 && s_events[0] == EVENT_PRESENT && s_events[1] == EVENT_FLIP);
        CHECK(s_present_count == 1 && s_present_pixel == old_pixel);
        CHECK(s_present_aa == (strstr(which, "rebind-aa") ? 2 : 1));
        CHECK(dumped_first_pixel(path) ==
              ((immediate || legacy_pre ? old_pixel : s_flip_pixel) & 0xFFFFFFu));
    }
    remove(path);
}

static void split_publication_order_test(void)
{
    const char *prefix = "metal-split-publication-";
    const char *path = "metal-split-publication-00000.bmp";
    const uint32_t old_pixel = 0xFFA0B0C0u;

    remove(path);
    setenv("RECOMP_FB_DUMP", prefix, 1);
    setenv("RECOMP_FB_DUMP_FLIPS", "1", 1);
    put32(COLOR_AT, old_pixel);
    bw_backend_register_with_present_ops(&s_mock_backend,
                                         mock_prepare, mock_publish);
    clear(0);
    reset_capture();
    flip();

    CHECK(s_event_count == 4);
    CHECK(s_events[0] == EVENT_SYNC);
    CHECK(s_events[1] == EVENT_PRESENT);
    CHECK(s_events[2] == EVENT_PUBLISH);
    CHECK(s_events[3] == EVENT_FLIP);
    CHECK(s_present_count == 1 && s_present_pixel == old_pixel);
    CHECK(dumped_first_pixel(path) == (s_sync_pixel & 0xFFFFFFu));
    CHECK(pixel(0, 0) == s_flip_pixel);
    remove(path);
}

static void registration_test(void)
{
    bw_backend_register_with_present_ops(&s_mock_backend, mock_sync, NULL);
    clear(0);
    bw_metal_backend_stop();
    reset_capture();
    flip();
    CHECK(s_event_count == 3 && s_events[0] == EVENT_SYNC &&
          s_events[1] == EVENT_PRESENT && s_events[2] == EVENT_FLIP);

    bw_backend_unregister_if_current(&s_other_backend);
    reset_capture();
    flip();
    CHECK(s_event_count == 3 && s_events[0] == EVENT_SYNC && s_events[2] == EVENT_FLIP);

    nv2a_backend_register(&s_other_backend);
    bw_backend_unregister_if_current(&s_mock_backend);
    reset_capture();
    flip();
    CHECK(s_event_count == 2 && s_events[0] == EVENT_PRESENT && s_events[1] == EVENT_FLIP);

    bw_backend_unregister_if_current(&s_other_backend);
    reset_capture();
    flip();
    CHECK(s_event_count == 1 && s_events[0] == EVENT_PRESENT);

    bw_backend_register_with_present_ops(NULL, mock_sync, NULL);
    reset_capture();
    flip();
    CHECK(s_event_count == 1 && s_events[0] == EVENT_PRESENT);

    bw_backend_register_with_present_ops(&s_mock_backend, NULL, NULL);
    reset_capture();
    flip();
    CHECK(s_event_count == 2 && s_events[0] == EVENT_PRESENT && s_events[1] == EVENT_FLIP);

    bw_backend_register_with_present_ops(&s_mock_backend, mock_sync, NULL);
    nv2a_backend_register(NULL);
    reset_capture();
    flip();
    CHECK(s_event_count == 1 && s_events[0] == EVENT_PRESENT);
}

static uint32_t read_guest32(uint32_t address)
{
    uint32_t value;
    memcpy(&value, (void *)((uintptr_t)s_guest_base + address), sizeof value);
    return value;
}

static void production_memory_test(void)
{
    const uint32_t contig_va = 0x80000000u;
    const size_t mapping_size = (size_t)contig_va + MEM_BYTES;
    uint8_t *mapping;

    CHECK(!bw_metal_backend_start());
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "guest memory"));
    s_runtime_base = s_mem;
    s_runtime_low_size = sizeof s_mem;
    CHECK(!bw_metal_backend_start());
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "contiguous window"));

    mapping = mmap(NULL, mapping_size, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(mapping != MAP_FAILED);
    if (mapping == MAP_FAILED)
        return;
    CHECK(mprotect(mapping, MEM_BYTES, PROT_READ | PROT_WRITE) == 0);
    CHECK(mprotect(mapping + contig_va, MEM_BYTES, PROT_READ | PROT_WRITE) == 0);
    if (s_failed) {
        munmap(mapping, mapping_size);
        return;
    }
    s_guest_base = mapping;
    s_runtime_base = mapping;
    s_runtime_low_size = MEM_BYTES;
    s_runtime_contig_va = contig_va;
    s_runtime_contig_size = MEM_BYTES;
    s_runtime_contig = mapping + contig_va + 1;
    CHECK(!bw_metal_backend_start());
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "contiguous window"));
    s_runtime_contig = mapping + contig_va;
    s_runtime_contig_size = SIZE_MAX;
    CHECK(!bw_metal_backend_start());
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "guest memory regions"));
    s_runtime_contig_size = MEM_BYTES;
    CHECK(bw_metal_backend_start());
    expect_no_error();

    setup_surface(1);
    reset_capture();
    clear(0xFF123456u);
    flip();
    expect_no_error();
    CHECK(s_present_count == 1 && s_present_va == COLOR_AT &&
          s_present_pixel == 0xFF123456u && read_guest32(COLOR_AT) == 0xFF123456u);

    method(0x0210, contig_va + COLOR_AT);
    clear(0xFFABCDEFu);
    flip();
    expect_no_error();
    CHECK(s_present_count == 2 && s_present_va == contig_va + COLOR_AT &&
          s_present_pixel == 0xFFABCDEFu && read_guest32(contig_va + COLOR_AT) == 0xFFABCDEFu);

    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start());
    method(0x0210, 0x40000000u);
    clear(0xFF010203u);
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "surface guest-memory span"));
    reset_capture();
    flip();
    CHECK(s_present_count == 0);

    bw_metal_backend_stop();
    CHECK(bw_metal_backend_start());
    method(0x0210, contig_va + MEM_BYTES - 4u);
    clear(0xFF010203u);
    CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "surface guest-memory span"));
    reset_capture();
    flip();
    CHECK(s_present_count == 0);
    bw_metal_backend_stop();
    CHECK(munmap(mapping, mapping_size) == 0);
    s_guest_base = s_mem;
}

static void failure_test(const char *which)
{
    uint8_t before[PITCH * HEIGHT];
    memcpy(before, s_mem + COLOR_AT, sizeof before);
    triangle(0xFFFFFFFFu);

    if (!strcmp(which, "invalid-surface")) {
        method(0x020C, WIDTH * 4u - 4u);
        clear(0xFF000000u);
        expect_error("surface guest-memory span", before);
    } else if (!strcmp(which, "surface-extent")) {
        method(0x0200, 1u << 16);
        method(0x0204, 16385u << 16);
        method(0x020C, 4u);
        clear(0xFF000000u);
        expect_error("surface dimensions exceed", before);
    } else if (!strcmp(which, "unsupported-surface")) {
        method(0x0208, 0x0007);
        clear(0xFF000000u);
        expect_error("unsupported colour surface", before);
    } else if (!strcmp(which, "argb-with-aa") ||
               !strcmp(which, "xrgb-other-aa") || !strcmp(which, "aa-other-format") ||
               !strcmp(which, "xrgb-reserved-layout")) {
        uint32_t format = !strcmp(which, "argb-with-aa") ? 0x1108u
                        : !strcmp(which, "xrgb-other-aa") ? 0x2104u
                        : !strcmp(which, "xrgb-reserved-layout") ? 0x1024u : 0x1105u;
        method(0x0208, format);
        method(0x020C, AA_PITCH);
        clear(0xFF000000u);
        expect_error("unsupported colour surface", before);
    } else if (!strcmp(which, "unsupported-origin")) {
        method(0x0200, (WIDTH << 16) | 1u);
        clear(0xFF000000u);
        expect_error("surface clip origin", before);
    } else if (!strcmp(which, "invalid-address")) {
        method(0x0210, MEM_BYTES - 4u);
        clear(0xFF000000u);
        expect_error("surface guest-memory span", before);
    } else if (!strcmp(which, "unsupported-clear")) {
        method(0x1D94, 0x04);
        expect_error("clear flags", before);
    } else if (!strcmp(which, "incomplete-rect")) {
        method(0x1D98, 0);
        clear(0xFF000000u);
        expect_error("incomplete clear", before);
    } else {
        clear(0xFF102030u);
        if (!strcmp(which, "unsupported-state")) {
            setup_depth(ZETA_AT);
            method(0x030C, 1);
            method(0x0354, 0xFFFFu);
        } else if (!strcmp(which, "invalid-blend-src") || !strcmp(which, "invalid-blend-dst") ||
                 !strcmp(which, "invalid-blend-equation")) {
            blend_state(!strcmp(which, "invalid-blend-src") ? 0xFFFFu : 1,
                        !strcmp(which, "invalid-blend-dst") ? 0x308u : 0,
                        !strcmp(which, "invalid-blend-equation") ? 0xFFFFu : 0x8006u, 0);
        } else if (!strcmp(which, "invalid-alpha-func")) {
            method(0x0300, 1);
            method(0x033C, 0xFFFFu);
        } else if (!strcmp(which, "invalid-cull-face") || !strcmp(which, "invalid-cull-winding")) {
            method(0x0308, 1);
            method(0x039C, !strcmp(which, "invalid-cull-face") ? 0xFFFFu : 0x405u);
            method(0x03A0, !strcmp(which, "invalid-cull-winding") ? 0xFFFFu : 0x900u);
        } else if (!strcmp(which, "unsupported-fog"))
            method(0x02A4, 1);
        else if (!strcmp(which, "invalid-polygon-offset-factor")) {
            method(0x0338, 1);
            method_float(0x0384, NAN);
            method_float(0x0388, -1.0f);
        } else if (!strcmp(which, "invalid-polygon-offset-units")) {
            method(0x0338, 1);
            method_float(0x0384, -0.25f);
            method_float(0x0388, INFINITY);
        }
        else if (!strcmp(which, "unsupported-stage"))
            method(0x1B40, TEX_AT);
        else if (!strcmp(which, "unsupported-combiner"))
            method(0x1E60, 9);
        else if (!strcmp(which, "screen-combiner"))
            method(0x1E60, 0);
        else if (!strcmp(which, "unsupported-texture") || !strcmp(which, "cube-texture") ||
                 !strcmp(which, "texture-extent") ||
                 !strcmp(which, "invalid-texture") ||
                 !strcmp(which, "unaligned-texture") || !strcmp(which, "feedback")) {
            uint32_t address = !strcmp(which, "invalid-texture") ? MEM_BYTES - 4u
                             : !strcmp(which, "unaligned-texture") ? TEX_AT + 1u
                             : !strcmp(which, "feedback") ? COLOR_AT : TEX_AT;
            setup_texture(address, !strcmp(which, "unsupported-texture") ? 0x02020000u : 0x01010000u);
            if (!strcmp(which, "cube-texture"))
                method(0x1B04, 0x00101204u);
            if (!strcmp(which, "texture-extent")) {
                method(0x1B10, 4u << 16);
                method(0x1B1C, (1u << 16) | 16385u);
            }
            quad();
        }
        draw((!strcmp(which, "unsupported-texture") || !strcmp(which, "cube-texture") ||
              !strcmp(which, "texture-extent") ||
              !strcmp(which, "invalid-texture") || !strcmp(which, "unaligned-texture") ||
              !strcmp(which, "feedback")) ? 6 : 3);
        const char *expected = !strcmp(which, "unsupported-state") ? "unsupported depth comparison"
                             : !strcmp(which, "invalid-blend-src") ? "unsupported blend factor"
                             : !strcmp(which, "invalid-blend-dst") ? "unsupported destination blend factor"
                             : !strcmp(which, "invalid-blend-equation") ? "unsupported blend equation"
                             : !strcmp(which, "invalid-alpha-func") ? "unsupported alpha comparison"
                             : (!strcmp(which, "invalid-cull-face") ||
                                !strcmp(which, "invalid-cull-winding")) ? "unsupported cull"
                             : !strcmp(which, "unsupported-fog") ? "unsupported fog"
                             : (!strcmp(which, "invalid-polygon-offset-factor") ||
                                !strcmp(which, "invalid-polygon-offset-units")) ? "invalid polygon offset"
                             : !strcmp(which, "unsupported-stage") ? "texture stages"
                             : !strcmp(which, "unsupported-combiner") ? "register-combiner"
                             : !strcmp(which, "screen-combiner") ? "combiner state"
                             : (!strcmp(which, "unsupported-texture") ||
                                !strcmp(which, "cube-texture")) ? "unsupported stage-0"
                             : !strcmp(which, "texture-extent") ? "texture dimensions exceed"
                             : (!strcmp(which, "invalid-texture") ||
                                !strcmp(which, "unaligned-texture")) ? "texture guest-memory span"
                             : "pending render target";
        expect_error(expected, before);
    }
}

static void surface_switch_test(void)
{
    const uint32_t next_at = COLOR_AT + 0x2000u;
    const Nv2aSurface next_surface = {next_at, WIDTH, HEIGHT, AA_PITCH, 4, 2, 1};
    const uint32_t first = 0xFF214365u;
    const uint32_t second = 0xFF102030u;
    const uint32_t cpu_seed = 0xFFABCDEFu;
    const uint32_t draw_color = 0xFF804020u;

    memset(s_mem + next_at, 0x6B, AA_PITCH * HEIGHT);
    clear(first);
    setup_color_mode(SURFACE_XRGB_AA, next_at);
    clear(second);
    expect_no_error();
    CHECK(pixel(0, 0) == 0xA5A5A5A5u);
    CHECK(surface_pixel(next_at, AA_PITCH, 0, 0) == 0x6B6B6B6Bu);
    CHECK(bw_metal_test_color_surface_count() == 2u);

    put32(COLOR_AT, cpu_seed);
    setup_surface(1);
    triangle(draw_color);
    draw(3);
    expect_no_error();
    CHECK(surface_pixel(next_at, AA_PITCH, 0, 0) == 0x6B6B6B6Bu);
    CHECK(bw_metal_test_color_surface_count() == 2u);

    setup_color_mode(SURFACE_XRGB_AA, next_at);
    CHECK(bw_metal_test_publish_snapshot(next_surface.color_va, next_surface.pitch));
    CHECK(surface_pixel(next_at, AA_PITCH, 0, 0) == (second & 0x00FFFFFFu));
    setup_surface(1);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == cpu_seed);
    CHECK(pixel(4, 3) == draw_color);
}

static void present_surface_reuse_test(void)
{
    const uint32_t next_at = COLOR_AT + 0x2000u;
    const Nv2aSurface first_surface = {COLOR_AT, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const Nv2aSurface next_surface = {next_at, WIDTH, HEIGHT, PITCH, 4, 1, 1};
    const uint32_t cpu_color = 0xFFABCDEFu;

    clear(0xFF214365u);
    CHECK(bw_metal_test_prepare_surface(&next_surface));
    uint64_t submissions = bw_metal_test_command_submission_count();
    uint64_t seeds = bw_metal_test_surface_seed_count();

    CHECK(bw_metal_test_prepare_present_surface(&first_surface, 8u));
    CHECK(bw_metal_test_command_submission_count() == submissions + 1u);
    CHECK(bw_metal_test_surface_seed_count() == seeds);

    put32(COLOR_AT, cpu_color);
    CHECK(bw_metal_test_prepare_present_surface(&first_surface, 8u));
    CHECK(bw_metal_test_command_submission_count() == submissions + 3u);
    CHECK(bw_metal_test_surface_seed_count() == seeds + 1u);
    CHECK(pixel(0, 0) == cpu_color);

    CHECK(bw_metal_test_prepare_present_surface(&first_surface, 8u));
    CHECK(bw_metal_test_command_submission_count() == submissions + 3u);
    CHECK(bw_metal_test_surface_seed_count() == seeds + 1u);

    CHECK(bw_metal_test_prepare_surface(&first_surface));
    CHECK(bw_metal_test_surface_seed_count() == seeds + 1u);
    put32(next_at, 0xFF102030u);
    CHECK(bw_metal_test_prepare_surface(&next_surface));
    CHECK(bw_metal_test_surface_seed_count() == seeds + 2u);
}

static void extended_render_target_texture_test(void)
{
    Nv2aCombiner rc = synthetic_combiner();
    const uint32_t destination = ZETA3_AT;

    memset(s_mem + destination, 0x6B, PITCH * HEIGHT);
    setup_dxt1_texture(0xF800u, 0x001Fu, 0);
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    clear(0xFF102030u);
    method(0x1B00, COLOR_AT);
    method(0x0210, destination);
    draw(3);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF102030u);
    CHECK(surface_pixel(destination, PITCH, 0, 0) == 0x6B6B6B6Bu);
    CHECK(surface_pixel(destination, PITCH, 4, 3) != 0x6B6B6B6Bu);
}

static void quincunx_approx_render_target_resolve_test(void)
{
    const uint32_t destination = COLOR_AT + 0x2000u;
    Nv2aCombiner rc = synthetic_combiner();
    uint64_t checks, gpu_private, fallbacks, publications, preparations, bytes;

    memset(s_mem + destination, 0x6B, PITCH * HEIGHT);
    uint32_t source_guest_before = aa_pixel(0, 0);
    bw_metal_test_feedback_counts(&checks, &gpu_private, &fallbacks,
                                  &publications, &preparations, &bytes);
    setup_xrgb_aa_surface();
    clear(0xFF214365u);
    setup_xrgb_single_surface(destination);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < WIDTH; x++)
            put32(ZETA_AT + y * PITCH + x * 4u, 0xFFFFFF00u);
    method(0x0208, 0x0124u);
    method(0x020C, (PITCH << 16) | PITCH);
    method(0x0214, ZETA_AT);
    method(0x030C, 1);
    method(0x0354, 0x201u);
    method(0x035C, 1);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    set_triangle_uv(6.5f, 3.5f);
    draw(3);
    flip();
    expect_no_error();
    CHECK(aa_pixel(0, 0) == source_guest_before);
    CHECK(surface_pixel(destination, PITCH, 0, 0) == 0x6B6B6B6Bu);
    CHECK(surface_pixel(destination, PITCH, 4, 3) == 0x00214365u);
    uint64_t checks_after, gpu_private_after, fallbacks_after;
    uint64_t publications_after, preparations_after, bytes_after;
    bw_metal_test_feedback_counts(&checks_after, &gpu_private_after,
                                  &fallbacks_after, &publications_after,
                                  &preparations_after, &bytes_after);
    CHECK(checks_after == checks + 1u);
    CHECK(gpu_private_after == gpu_private + 1u);
    CHECK(fallbacks_after == fallbacks);
    CHECK(publications_after == publications);
    CHECK(preparations_after == preparations);
    CHECK(bytes_after == bytes);
    float z;
    uint8_t stencil;
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 3, &z, &stencil));
    CHECK(fabsf(z - 0.5f) < 0.000001f && stencil == 0);

    const uint32_t cpu_color = 0x00123456u;
    method(0x0214, 0);
    method(0x030C, 0);
    setup_xrgb_aa_surface();
    clear(0xFFABCDEFu);
    for (unsigned y = 0; y < HEIGHT; y++)
        for (unsigned x = 0; x < AA_WIDTH; x++)
            put32(COLOR_AT + y * AA_PITCH + x * 4u, cpu_color);
    setup_xrgb_single_surface(destination);
    setup_xrgb_convolution_texture(COLOR_AT, (4u << 24) | (7u << 16) | (1u << 13));
    setup_combiner(&rc);
    triangle(0xFFFFFFFFu);
    set_triangle_uv(6.5f, 3.5f);
    draw(3);
    flip();
    expect_no_error();
    CHECK(surface_pixel(destination, PITCH, 4, 3) == cpu_color);

    uint64_t checks_fallback, gpu_private_fallback, fallbacks_fallback;
    uint64_t publications_fallback, preparations_fallback, bytes_fallback;
    bw_metal_test_feedback_counts(&checks_fallback, &gpu_private_fallback,
                                  &fallbacks_fallback, &publications_fallback,
                                  &preparations_fallback, &bytes_fallback);
    CHECK(checks_fallback == checks_after + 1u);
    CHECK(gpu_private_fallback == gpu_private_after);
    CHECK(fallbacks_fallback == fallbacks_after + 1u);
    CHECK(publications_fallback == publications_after + 1u);
    CHECK(preparations_fallback == preparations_after + 1u);
    CHECK(bytes_fallback ==
          bytes_after + (uint64_t)AA_WIDTH * HEIGHT * 4u);
}

static void basic_feedback_test(const char *which)
{
    uint8_t before[PITCH * HEIGHT];
    uint32_t end = COLOR_AT + (HEIGHT - 1u) * PITCH + WIDTH * 4u;
    uint32_t address = !strcmp(which, "basic-feedback-leading") ? COLOR_AT - 4u
                     : !strcmp(which, "basic-feedback-trailing") ? end - 4u
                     : !strcmp(which, "basic-feedback-adjacent") ? end
                     : COLOR_AT;

    if (!strcmp(which, "basic-feedback-adjacent"))
        for (unsigned i = 0; i < 4; i++)
            put32(address + i * 4u, 0xFF00FF00u);
    memcpy(before, s_mem + COLOR_AT, sizeof before);
    setup_texture(address, 0x01010000u);
    quad();
    draw(6);
    if (!strcmp(which, "basic-feedback-adjacent")) {
        flip();
        expect_no_error();
        CHECK(pixel(4, 4) == 0xFF00FF00u);
    } else {
        expect_error("sampling the active colour surface", before);
    }
}

static void cpu_write_counterexample_test(void)
{
    const uint32_t cpu_color = 0xFFABCDEFu;
    const uint32_t gpu_color = 0xFF102030u;
    const uint32_t address = COLOR_AT + 4u * PITCH + 4u * 4u;

    clear(gpu_color);
    expect_no_error();
    put32(address, cpu_color);
    CHECK(pixel(4, 4) == cpu_color);
    flip();
    expect_no_error();
    CHECK(pixel(4, 4) == gpu_color);
}

static void render_scale_test(void)
{
    uint32_t width = 0, height = 0;
    int private_storage = 0;
    clear(0xFF214365u);
    CHECK(bw_metal_test_current_surface(&width, &height, &private_storage));
    CHECK(width == WIDTH * 2u && height == HEIGHT * 2u);
    CHECK(private_storage);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF214365u);
    CHECK(pixel(WIDTH - 1u, HEIGHT - 1u) == 0xFF214365u);
}

static void render_scale_aa_test(void)
{
    uint32_t width = 0, height = 0;
    int private_storage = 0;
    setup_xrgb_aa_surface();
    clear(0xFF123456u);
    CHECK(bw_metal_test_current_surface(&width, &height, &private_storage));
    CHECK(width == WIDTH * 2u && height == HEIGHT * 2u);
    CHECK(private_storage);
    flip();
    expect_no_error();
    CHECK(aa_pixel(0, 0) == 0x00123456u);
    CHECK(aa_pixel(AA_WIDTH - 1u, HEIGHT - 1u) == 0x00123456u);
}

static void render_scale_box_test(void)
{
    clear(0xFF000000u);
    CHECK(bw_metal_test_write_surface_pixel(0, 0, 0xFFFFFFFFu));
    flip();
    expect_no_error();
    uint32_t filtered = pixel(0, 0);
    CHECK(((filtered >> 24) & 0xFFu) == 0xFFu);
    CHECK(abs((int)((filtered >> 16) & 0xFFu) - 0x40) <= 1);
    CHECK(abs((int)((filtered >> 8) & 0xFFu) - 0x40) <= 1);
    CHECK(abs((int)(filtered & 0xFFu) - 0x40) <= 1);
    CHECK(pixel(1, 0) == 0xFF000000u);
}

static void render_scale_depth_test(void)
{
    uint32_t width = 0, height = 0;
    int private_storage = 0;
    float z = 0.0f;
    uint8_t stencil = 0;
    setup_depth(ZETA_AT);
    depth_clear(3, 0x2000003Cu);
    CHECK(bw_metal_test_current_depth(ZETA_AT, &width, &height, &private_storage));
    CHECK(width == WIDTH * 2u && height == HEIGHT * 2u);
    CHECK(private_storage);
    set_clear_rect(2, 3, 4, 5);
    depth_clear(1, 0x60000000u);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 3, 6, &z, &stencil));
    CHECK(fabsf(z - (float)0x200000u / 16777215.0f) < 0.000001f);
    CHECK(stencil == 0x3Cu);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 6, &z, &stencil));
    CHECK(fabsf(z - (float)0x600000u / 16777215.0f) < 0.000001f);
    CHECK(stencil == 0x3Cu);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 9, 11, &z, &stencil));
    CHECK(fabsf(z - (float)0x600000u / 16777215.0f) < 0.000001f);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 10, 11, &z, &stencil));
    CHECK(fabsf(z - (float)0x200000u / 16777215.0f) < 0.000001f);
}

static void render_scale_auto_test(void)
{
    uint32_t width = 0, height = 0;
    int private_storage = 0;
    float z = 0.0f;
    uint8_t stencil = 0;
    setup_depth(ZETA_AT);
    depth_clear(3, 0x60000042u);
    bw_metal_test_set_present_size(1280, 960);
    clear(0xFF102030u);
    CHECK(bw_metal_test_current_surface(&width, &height, &private_storage));
    CHECK(width == WIDTH && height == HEIGHT);
    flip();
    expect_no_error();
    CHECK(surface_pixel(ZETA_AT, PITCH, 0, 0) == 0x60000042u);
    set_clear_rect(0, 0, 0, 0);
    depth_clear(2, 0x11111137u);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 0, 0, &z, &stencil));
    CHECK(fabsf(z - (float)0x600000u / 16777215.0f) < 0.000001f);
    CHECK(stencil == 0x37u);
    CHECK(bw_metal_test_read_depth(ZETA_AT, 4, 4, &z, &stencil));
    CHECK(fabsf(z - (float)0x600000u / 16777215.0f) < 0.000001f);
    CHECK(stencil == 0x42u);
    set_clear_rect(0, 0, WIDTH - 1u, HEIGHT - 1u);
    clear(0xFF405060u);
    CHECK(bw_metal_test_current_surface(&width, &height, &private_storage));
    CHECK(width == WIDTH * 2u && height == HEIGHT * 2u);
    CHECK(private_storage);
    flip();
    expect_no_error();
    CHECK(pixel(0, 0) == 0xFF405060u);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Expected one test case name\n");
        return 2;
    }
    unsetenv("RECOMP_NO_COMBINERS");
    unsetenv("RECOMP_FB_DUMP");
    unsetenv("RECOMP_FB_DUMP_FLIPS");
    unsetenv("BW_METAL_RENDER_SCALE");
    unsetenv("BW_VFX_NATIVE_RES");
    unsetenv("BW_VFX_SSAA");
    unsetenv("BW_VFX");
    unsetenv("BW_VFX_AF");
    unsetenv("BW_METAL_WATER");
    unsetenv("BW_METAL_WATER_BENCHMARK");
    unsetenv("BW_METAL_WATER_CAPTURE_TRIGGER");
    unsetenv("BW_NATIVE_DIAGNOSTIC");
    unsetenv("BW_GPU_AUDIT");
    unsetenv("BW_METAL_PIPELINE_TIMING");
    unsetenv("RECOMP_WINDOW_SCALE");
    if (!strcmp(argv[1], "render-scale-auto")) {
        setenv("BW_METAL_RENDER_SCALE", "auto", 1);
        setenv("RECOMP_WINDOW_SCALE", "1", 1);
    } else if (!strcmp(argv[1], "render-scale-invalid")) {
        setenv("BW_METAL_RENDER_SCALE", "0.25", 1);
    } else if (!strcmp(argv[1], "render-scale-ssaa-min")) {
        s_edition = BW_ED_REMASTERED;
        setenv("BW_VFX_NATIVE_RES", "1", 1);
        setenv("BW_VFX_SSAA", "0.5", 1);
        setenv("RECOMP_WINDOW_SCALE", "2", 1);
    } else if (!strncmp(argv[1], "render-scale", sizeof("render-scale") - 1u)) {
        setenv("BW_METAL_RENDER_SCALE", "2", 1);
    } else if (!strcmp(argv[1], "anisotropy")) {
        s_edition = BW_ED_REMASTERED;
        g_bw_fix_on[BW_FIX_VFX_ANISO] = 1;
        setenv("BW_VFX_AF", "8", 1);
    } else if (!strcmp(argv[1], "anisotropy-original")) {
        setenv("BW_VFX_AF", "16", 1);
    } else if (!strcmp(argv[1], "anisotropy-invalid")) {
        s_edition = BW_ED_REMASTERED;
        g_bw_fix_on[BW_FIX_VFX_ANISO] = 1;
        setenv("BW_VFX_AF", "3", 1);
    } else if (!strcmp(argv[1], "water-benchmark")) {
        s_edition = BW_ED_REMASTERED;
        setenv("BW_METAL_WATER_BENCHMARK", "1", 1);
        setenv("BW_NATIVE_DIAGNOSTIC", "1", 1);
        setenv("BW_GPU_AUDIT", "1", 1);
    } else if (!strcmp(argv[1], "water-capture")) {
        char path[PATH_MAX];
        s_edition = BW_ED_REMASTERED;
        snprintf(s_water_capture_prefix, sizeof s_water_capture_prefix,
                 "/tmp/bw-metal-water-capture-%ld-", (long)getpid());
        snprintf(s_water_capture_trigger, sizeof s_water_capture_trigger,
                 "/tmp/bw-metal-water-capture-%ld.trigger", (long)getpid());
        unlink(s_water_capture_trigger);
        for (unsigned image = 0; image < 4u; image++) {
            snprintf(path, sizeof path, "%s%05u.bmp",
                     s_water_capture_prefix, image);
            remove(path);
        }
        setenv("BW_METAL_WATER_CAPTURE_TRIGGER",
               s_water_capture_trigger, 1);
        setenv("RECOMP_FB_DUMP", s_water_capture_prefix, 1);
        setenv("RECOMP_FB_DUMP_FLIPS", s_water_capture_trigger, 1);
        setenv("BW_NATIVE_DIAGNOSTIC", "1", 1);
        setenv("BW_GPU_AUDIT", "1", 1);
    } else if (!strcmp(argv[1], "water-preset") ||
               !strncmp(argv[1], "ocean-realistic", sizeof("ocean-realistic") - 1u)) {
        s_edition = BW_ED_REMASTERED;
        setenv("BW_METAL_WATER", "realistic", 1);
    } else if (!strcmp(argv[1], "ocean-reflect-single-original")) {
        g_bw_fix_on[BW_FIX_OCEAN_REFLECT_SINGLE] = 1;
    } else if (!strcmp(argv[1], "ocean-reflect-single-disabled")) {
        s_edition = BW_ED_REMASTERED;
    } else if (!strncmp(argv[1], "ocean-reflect-single",
                        sizeof("ocean-reflect-single") - 1u)) {
        s_edition = BW_ED_REMASTERED;
        g_bw_fix_on[BW_FIX_OCEAN_REFLECT_SINGLE] = 1;
        if (!strcmp(argv[1], "ocean-reflect-single-scale"))
            setenv("BW_METAL_RENDER_SCALE", "2", 1);
        else if (!strcmp(argv[1], "ocean-reflect-single-resize")) {
            setenv("BW_METAL_RENDER_SCALE", "auto", 1);
            setenv("RECOMP_WINDOW_SCALE", "1", 1);
        }
    } else if (!strcmp(argv[1], "water-preset-invalid")) {
        s_edition = BW_ED_REMASTERED;
        setenv("BW_METAL_WATER", "cinematic", 1);
    } else if (!strcmp(argv[1], "water-preset-original-env")) {
        setenv("BW_METAL_WATER", "realistic", 1);
    } else if (!strcmp(argv[1], "pipeline-diagnostic-invalid")) {
        setenv("BW_METAL_PIPELINE_TIMING", "true", 1);
    } else if (strncmp(argv[1], "pipeline-diagnostic-",
                       sizeof("pipeline-diagnostic-") - 1u) ||
               !strcmp(argv[1], "pipeline-diagnostic-disabled")) {
        /* No pipeline diagnostic setup. */
    } else {
        setenv("BW_METAL_PIPELINE_TIMING", "1", 1);
        if (strcmp(argv[1], "pipeline-diagnostic-failure")) {
            s_host_now_ns = UINT64_C(1000000000);
            s_host_now_step = 1000;
        }
    }
    if (!strncmp(argv[1], "pipeline-warmup-",
                 sizeof("pipeline-warmup-") - 1u)) {
        setenv("BW_METAL_PIPELINE_TIMING", "1", 1);
        s_host_now_ns = UINT64_C(1000000000);
        s_host_now_step = 1000;
        if (!strcmp(argv[1], "pipeline-warmup-invalid"))
            setenv("BW_METAL_PIPELINE_WARMUP", "relative.bwmpa", 1);
        if (!strcmp(argv[1], "pipeline-warmup-pipeline-failure"))
            bw_metal_test_fail_warmup_pipeline();
    }
    if (!strncmp(argv[1], "pipeline-async-",
                 sizeof("pipeline-async-") - 1u)) {
        setenv("BW_METAL_PIPELINE_TIMING", "1", 1);
        s_host_now_ns = UINT64_C(1000000000);
        s_host_now_step = 1000;
    }
    if (!strncmp(argv[1], "presentation-timing-",
                 sizeof("presentation-timing-") - 1u) &&
        strcmp(argv[1], "presentation-timing-disabled")) {
        setenv("BW_METAL_FRAME_TIMING", "1", 1);
        s_host_now_ns = UINT64_C(1000000000);
        s_host_now_step = 1000;
        if (!strcmp(argv[1], "presentation-timing-paced-release"))
            setenv("RECOMP_FLIP_PACING", "1", 1);
    }
    if (!strcmp(argv[1], "pipeline-diagnostic-library-fallback") ||
        !strcmp(argv[1], "pipeline-diagnostic-library-failure"))
        bw_metal_test_shader_library_failures(
            1, !strcmp(argv[1], "pipeline-diagnostic-library-failure"));
    setenv("BW_IMMEDIATE_PRESENT", "1", 1);
    memset(s_mem, 0, sizeof s_mem);
    memset(s_mem + COLOR_AT, 0xA5, PITCH * HEIGHT);
    if (!strcmp(argv[1], "semaphore-release")) {
        semaphore_release_test();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "semaphore-concurrent")) {
        semaphore_concurrent_test();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "production-memory")) {
        production_memory_test();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "water-benchmark-validation")) {
        water_benchmark_validation_test();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "water-capture-validation")) {
        water_capture_validation_test();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "invalid-base")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem + 1, sizeof s_mem - 1));
        CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "guest memory"));
        bw_metal_backend_stop();
    }
    if (!strcmp(argv[1], "render-scale-invalid")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(), "BW_METAL_RENDER_SCALE"));
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "anisotropy-invalid")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() && strstr(bw_metal_backend_error(), "BW_VFX_AF"));
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "water-preset-invalid") ||
        !strcmp(argv[1], "water-preset-original-env")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(),
                     !strcmp(argv[1], "water-preset-invalid")
                         ? "BW_METAL_WATER must be" : "requires Remastered"));
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "pipeline-diagnostic-invalid")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(),
                     "BW_METAL_PIPELINE_TIMING must be 1 when set"));
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "pipeline-warmup-invalid")) {
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(),
                     "BW_METAL_PIPELINE_WARMUP must be"));
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strcmp(argv[1], "pipeline-diagnostic-library-failure")) {
        BwMetalPipelineDiagnosticSnapshot snapshot;
        CHECK(!bw_metal_backend_start_for_test(s_mem, sizeof s_mem));
        CHECK(bw_metal_backend_error() &&
              strstr(bw_metal_backend_error(), "shader compilation failed"));
        bw_metal_test_pipeline_diagnostic_snapshot(&snapshot);
        CHECK(snapshot.library_load_attempts == 1);
        CHECK(snapshot.library_fallbacks == 1);
        CHECK(snapshot.library_rejections == 1);
        CHECK(snapshot.library_attempts == 1);
        CHECK(snapshot.metal_failures == 1);
        bw_metal_backend_stop();
        return s_failed ? 1 : 0;
    }
    if (!strncmp(argv[1], "framebuffer-info-", 17) ||
        !strncmp(argv[1], "extended-reject-", 16) ||
        !strncmp(argv[1], "extended-bc1-inactive-kernel-",
                 sizeof("extended-bc1-inactive-kernel-") - 1u) ||
        !strncmp(argv[1], "quincunx-approx-", sizeof("quincunx-approx-") - 1u) ||
        !strncmp(argv[1], "xrgb-single-reject-", 19))
        bw_metal_backend_set_framebuffer_callback(capture_framebuffer_info);
    if (!bw_metal_backend_start_for_test(s_mem, sizeof s_mem)) {
        fprintf(stderr, "Metal setup failed: %s\n", bw_metal_backend_error());
        bw_metal_backend_stop();
        return 1;
    }
    setup_surface(strcmp(argv[1], "screen-combiner") != 0);
    if (!strcmp(argv[1], "visual"))
        visual_test();
    else if (!strcmp(argv[1], "anisotropy"))
        anisotropy_test(8);
    else if (!strcmp(argv[1], "anisotropy-original"))
        anisotropy_test(1);
    else if (!strcmp(argv[1], "water-benchmark"))
        water_benchmark_test();
    else if (!strcmp(argv[1], "water-capture"))
        water_capture_test();
    else if (!strcmp(argv[1], "water-preset"))
        water_preset_test();
    else if (!strcmp(argv[1], "water-preset-original"))
        water_preset_original_test();
    else if (!strcmp(argv[1], "render-scale"))
        render_scale_test();
    else if (!strcmp(argv[1], "render-scale-aa"))
        render_scale_aa_test();
    else if (!strcmp(argv[1], "render-scale-partial"))
        partial_color_test();
    else if (!strcmp(argv[1], "render-scale-box"))
        render_scale_box_test();
    else if (!strcmp(argv[1], "render-scale-depth"))
        render_scale_depth_test();
    else if (!strcmp(argv[1], "render-scale-auto"))
        render_scale_auto_test();
    else if (!strcmp(argv[1], "render-scale-ssaa-min"))
        render_scale_test();
    else if (!strcmp(argv[1], "seed-order"))
        seed_order_test();
    else if (!strcmp(argv[1], "command-batching"))
        command_batching_test();
    else if (!strcmp(argv[1], "async-submission-ownership"))
        async_submission_ownership_test();
    else if (!strcmp(argv[1], "async-cpu-write-merge"))
        async_cpu_write_merge_test();
    else if (!strcmp(argv[1], "async-command-failure"))
        async_command_failure_test();
    else if (!strcmp(argv[1], "present-surface-reuse"))
        present_surface_reuse_test();
    else if (!strcmp(argv[1], "perspective"))
        perspective_test();
    else if (!strcmp(argv[1], "blend"))
        blend_test();
    else if (!strcmp(argv[1], "color-mask"))
        color_mask_test();
    else if (!strcmp(argv[1], "alpha-test"))
        alpha_test();
    else if (!strcmp(argv[1], "pipeline-cache"))
        pipeline_cache_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-disabled"))
        pipeline_diagnostic_disabled_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-lifecycle"))
        pipeline_diagnostic_lifecycle_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-cache"))
        pipeline_diagnostic_cache_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-report"))
        pipeline_diagnostic_report_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-failure"))
        pipeline_diagnostic_failure_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-library-selection") ||
             !strcmp(argv[1], "pipeline-diagnostic-library-precise"))
        pipeline_diagnostic_library_selection_test();
    else if (!strcmp(argv[1], "pipeline-diagnostic-library-fallback"))
        pipeline_diagnostic_library_fallback_test();
    else if (!strcmp(argv[1], "pipeline-warmup-disabled"))
        pipeline_warmup_disabled_test();
    else if (!strcmp(argv[1], "pipeline-async-disabled"))
        pipeline_warmup_disabled_test();
    else if (!strcmp(argv[1], "pipeline-warmup-capture"))
        pipeline_warmup_capture_test(0);
    else if (!strcmp(argv[1], "pipeline-warmup-capture-failure"))
        pipeline_warmup_capture_test(1);
    else if (!strcmp(argv[1], "pipeline-warmup-capture-bounded"))
        pipeline_warmup_capture_bounded_test();
    else if (!strcmp(argv[1], "pipeline-warmup-load"))
        pipeline_warmup_load_test();
    else if (!strcmp(argv[1], "pipeline-warmup-missing"))
        pipeline_warmup_fallback_test(
            BW_METAL_PIPELINE_ARTIFACT_MISSING, 0);
    else if (!strcmp(argv[1], "pipeline-warmup-corrupt"))
        pipeline_warmup_fallback_test(
            BW_METAL_PIPELINE_ARTIFACT_CORRUPT, 0);
    else if (!strcmp(argv[1], "pipeline-warmup-stale"))
        pipeline_warmup_fallback_test(
            BW_METAL_PIPELINE_ARTIFACT_STALE, 0);
    else if (!strcmp(argv[1], "pipeline-warmup-invalid-key") ||
             !strcmp(argv[1], "pipeline-warmup-pipeline-failure"))
        pipeline_warmup_fallback_test(
            BW_METAL_PIPELINE_ARTIFACT_OK, 1);
    else if (!strcmp(argv[1], "pipeline-async-success"))
        pipeline_async_success_test();
    else if (!strcmp(argv[1], "pipeline-async-coalescing"))
        pipeline_async_coalescing_test();
    else if (!strcmp(argv[1], "pipeline-async-allocation-failure"))
        pipeline_async_failure_test(0);
    else if (!strcmp(argv[1], "pipeline-async-function-failure"))
        pipeline_async_failure_test(1);
    else if (!strcmp(argv[1], "pipeline-async-pipeline-failure"))
        pipeline_async_failure_test(2);
    else if (!strcmp(argv[1], "pipeline-async-report"))
        pipeline_async_report_test();
    else if (!strcmp(argv[1], "pipeline-async-bounded"))
        pipeline_async_bounded_test();
    else if (!strcmp(argv[1], "pipeline-async-stop"))
        pipeline_async_stop_test();
    else if (!strcmp(argv[1], "pipeline-async-restart"))
        pipeline_async_restart_test();
    else if (!strcmp(argv[1], "presentation-timing-disabled"))
        presentation_timing_disabled_test();
    else if (!strcmp(argv[1], "presentation-timing-lifecycle"))
        presentation_timing_lifecycle_test();
    else if (!strcmp(argv[1], "presentation-timing-stream"))
        presentation_timing_stream_test();
    else if (!strcmp(argv[1], "presentation-timing-paced-release"))
        presentation_timing_paced_release_test();
    else if (!strcmp(argv[1], "presentation-timing-report"))
        presentation_timing_report_test();
    else if (!strcmp(argv[1], "presentation-timing-fractional"))
        presentation_timing_fractional_test();
    else if (!strcmp(argv[1], "presentation-timing-failure"))
        presentation_timing_failure_test();
    else if (!strcmp(argv[1], "presentation-timing-bounded"))
        presentation_timing_bounded_test();
    else if (!strcmp(argv[1], "timing-percentile-report"))
        timing_percentile_report_test();
    else if (!strcmp(argv[1], "presentation-timing-allocation-failure"))
        presentation_timing_allocation_failure_test();
    else if (!strcmp(argv[1], "presentation-timing-stop"))
        presentation_timing_stop_test();
    else if (!strcmp(argv[1], "presentation-timing-restart"))
        presentation_timing_restart_test();
    else if (!strcmp(argv[1], "cull"))
        cull_test();
    else if (!strcmp(argv[1], "cull-disabled-after-culled-draw"))
        cull_disabled_after_culled_draw_test(0);
    else if (!strcmp(argv[1], "extended-cull-disabled-after-culled-draw"))
        cull_disabled_after_culled_draw_test(1);
    else if (!strcmp(argv[1], "full-rect"))
        full_rect_test();
    else if (!strcmp(argv[1], "depth-clear"))
        depth_clear_test();
    else if (!strcmp(argv[1], "depth-draw"))
        depth_draw_test();
    else if (!strcmp(argv[1], "polygon-offset"))
        polygon_offset_test(1);
    else if (!strcmp(argv[1], "polygon-offset-disabled"))
        polygon_offset_test(0);
    else if (!strcmp(argv[1], "polygon-offset-zero"))
        polygon_offset_test(2);
    else if (!strcmp(argv[1], "stencil-draw"))
        stencil_draw_test();
    else if (!strcmp(argv[1], "partial-color"))
        partial_color_test();
    else if (!strcmp(argv[1], "partial-color-masks"))
        partial_color_masks_test();
    else if (!strcmp(argv[1], "partial-color-default-rect"))
        partial_color_default_rect_test();
    else if (!strcmp(argv[1], "partial-clip"))
        partial_clip_test();
    else if (!strcmp(argv[1], "partial-empty"))
        partial_empty_test();
    else if (!strcmp(argv[1], "partial-depth"))
        partial_depth_test();
    else if (!strcmp(argv[1], "partial-depth-seed"))
        partial_depth_seed_test();
    else if (!strcmp(argv[1], "partial-depth-empty"))
        partial_depth_empty_test();
    else if (!strcmp(argv[1], "partial-depth-unbound"))
        partial_depth_unbound_test();
    else if (!strcmp(argv[1], "partial-depth-flip-only"))
        partial_depth_flip_only_test();
    else if (!strcmp(argv[1], "partial-depth-unbound-flip-only"))
        partial_depth_unbound_flip_only_test();
    else if (!strcmp(argv[1], "partial-depth-rebind"))
        partial_depth_rebind_test();
    else if (!strcmp(argv[1], "partial-mask-full-depth"))
        partial_mask_full_depth_test();
    else if (!strcmp(argv[1], "partial-restart"))
        partial_restart_test();
    else if (!strcmp(argv[1], "depth-unbound"))
        depth_unbound_test();
    else if (!strncmp(argv[1], "depth-", 6))
        depth_failure_test(argv[1]);
    else if (!strcmp(argv[1], "extent-boundary"))
        extent_boundary_test();
    else if (!strcmp(argv[1], "texture-boundary"))
        texture_boundary_test();
    else if (!strcmp(argv[1], "lifecycle") || !strcmp(argv[1], "invalid-base"))
        lifecycle_test();
    else if (!strcmp(argv[1], "snapshot-normal"))
        snapshot_test(0, 0, 0);
    else if (!strcmp(argv[1], "snapshot-immediate"))
        snapshot_test(1, 0, 0);
    else if (!strcmp(argv[1], "snapshot-preflip-normal"))
        snapshot_test(0, 1, 0);
    else if (!strcmp(argv[1], "snapshot-preflip-immediate"))
        snapshot_test(1, 1, 0);
    else if (!strcmp(argv[1], "snapshot-rebind-aa-normal"))
        snapshot_test(0, 0, 1);
    else if (!strcmp(argv[1], "snapshot-rebind-aa-immediate"))
        snapshot_test(1, 0, 1);
    else if (!strcmp(argv[1], "xrgb-aa-clear"))
        xrgb_aa_clear_test();
    else if (!strcmp(argv[1], "xrgb-aa-depth"))
        xrgb_aa_depth_test();
    else if (!strcmp(argv[1], "xrgb-aa-draw"))
        xrgb_aa_draw_test();
    else if (!strcmp(argv[1], "xrgb-single-clear"))
        xrgb_single_clear_test();
    else if (!strcmp(argv[1], "xrgb-single-depth-clear"))
        xrgb_single_depth_clear_test();
    else if (!strcmp(argv[1], "xrgb-single-draw"))
        xrgb_single_draw_test();
    else if (!strcmp(argv[1], "xrgb-single-extended"))
        xrgb_single_extended_test();
    else if (!strncmp(argv[1], "xrgb-single-reject-", 19))
        xrgb_single_rejection_test(argv[1]);
    else if (!strcmp(argv[1], "extended-basic"))
        extended_basic_test();
    else if (!strcmp(argv[1], "ocean-marker-batches"))
        ocean_marker_batches_test();
    else if (!strcmp(argv[1], "ocean-fingerprint"))
        ocean_fingerprint_test();
    else if (!strcmp(argv[1], "ocean-marker-retail"))
        ocean_marker_retail_test();
    else if (!strcmp(argv[1], "ocean-realistic"))
        realistic_water_test();
    else if (!strcmp(argv[1], "ocean-realistic-fallback"))
        realistic_water_fallback_test();
    else if (!strcmp(argv[1], "ocean-realistic-views"))
        realistic_water_views_test();
    else if (!strcmp(argv[1], "ocean-realistic-cover"))
        realistic_water_cover_test();
    else if (!strcmp(argv[1], "ocean-realistic-stray"))
        realistic_water_stray_test();
    else if (!strcmp(argv[1], "ocean-realistic-no-lit-pipeline"))
        realistic_water_pipeline_test(BW_X_WATER_PASS_LIT);
    else if (!strcmp(argv[1], "ocean-realistic-no-reflection-pipeline"))
        realistic_water_pipeline_test(BW_X_WATER_PASS_REFLECTION);
    else if (!strcmp(argv[1], "ocean-realistic-no-foam-pipeline"))
        realistic_water_pipeline_test(BW_X_WATER_PASS_FOAM);
    else if (!strcmp(argv[1], "ocean-reflect-single-target-switch"))
        ocean_reflect_single_target_switch_test();
    else if (!strcmp(argv[1], "ocean-reflect-single-groups"))
        ocean_reflect_single_groups_test();
    else if (!strcmp(argv[1], "ocean-reflect-single-resize"))
        ocean_reflect_single_resize_test();
    else if (!strncmp(argv[1], "ocean-reflect-single",
                      sizeof("ocean-reflect-single") - 1u))
        ocean_reflect_single_test(
            strcmp(argv[1], "ocean-reflect-single-disabled") &&
            strcmp(argv[1], "ocean-reflect-single-original"),
            !strcmp(argv[1], "ocean-reflect-single-fallback"));
    else if (!strcmp(argv[1], "extended-texture-cache"))
        extended_texture_cache_test();
    else if (!strcmp(argv[1], "extended-combiner"))
        extended_combiner_test();
    else if (!strcmp(argv[1], "extended-multistage"))
        extended_multistage_combiner_test();
    else if (!strcmp(argv[1], "extended-combiner-mappings"))
        extended_combiner_mappings_test();
    else if (!strcmp(argv[1], "extended-combiner-operations"))
        extended_combiner_operations_test();
    else if (!strcmp(argv[1], "extended-combiner-constants"))
        extended_combiner_constants_test();
    else if (!strcmp(argv[1], "extended-combiner-secondary"))
        extended_combiner_secondary_test();
    else if (!strcmp(argv[1], "extended-fog"))
        extended_fog_test();
    else if (!strcmp(argv[1], "extended-passthrough-stage"))
        extended_passthrough_stage_test();
    else if (!strcmp(argv[1], "extended-texture-stages"))
        extended_texture_stages_test();
    else if (!strcmp(argv[1], "extended-dot-reflection"))
        extended_dot_reflection_test();
    else if (!strcmp(argv[1], "extended-dxt-alpha"))
        extended_dxt_alpha_test();
    else if (!strcmp(argv[1], "extended-swizzled"))
        extended_swizzled_test();
    else if (!strcmp(argv[1], "extended-swizzled-mips"))
        extended_swizzled_mips_test();
    else if (!strcmp(argv[1], "extended-linear"))
        extended_linear_texture_test();
    else if (!strcmp(argv[1], "extended-linear-a1r5g5b5"))
        extended_linear_a1r5g5b5_test();
    else if (!strcmp(argv[1], "extended-texture-address"))
        extended_texture_address_test();
    else if (!strcmp(argv[1], "extended-dxt-mips"))
        extended_dxt_mips_test();
    else if (!strcmp(argv[1], "extended-dxt-nearest-mip"))
        extended_dxt_nearest_mip_test();
    else if (!strcmp(argv[1], "extended-dxt-mip-limit"))
        extended_dxt_mip_limit_test();
    else if (!strcmp(argv[1], "extended-bc1"))
        extended_bc1_test();
    else if (!strncmp(argv[1], "extended-bc1-inactive-kernel-",
                      sizeof("extended-bc1-inactive-kernel-") - 1u))
        extended_bc1_inactive_kernel_test(strstr(argv[1], "-immediate") != NULL);
    else if (!strcmp(argv[1], "extended-projective"))
        extended_projective_test();
    else if (!strcmp(argv[1], "extended-projective-zero"))
        extended_projective_divisor_test(0);
    else if (!strcmp(argv[1], "extended-projective-negative"))
        extended_projective_divisor_test(1);
    else if (!strcmp(argv[1], "extended-projective-subnormal"))
        extended_projective_divisor_test(2);
    else if (!strcmp(argv[1], "extended-nonfinite-texture-coordinate"))
        extended_nonfinite_texture_coordinate_test();
    else if (!strcmp(argv[1], "extended-blend"))
        extended_blend_test();
    else if (!strcmp(argv[1], "extended-alpha-pipeline"))
        extended_alpha_pipeline_test();
    else if (!strcmp(argv[1], "extended-render-target-texture"))
        extended_render_target_texture_test();
    else if (!strncmp(argv[1], "extended-reject-", 16))
        extended_rejection_test(argv[1]);
    else if (!strcmp(argv[1], "framebuffer-info-normal"))
        framebuffer_info_test(0, 0);
    else if (!strcmp(argv[1], "framebuffer-info-immediate"))
        framebuffer_info_test(1, 0);
    else if (!strcmp(argv[1], "framebuffer-info-passthrough"))
        framebuffer_info_test(0, 1);
    else if (!strcmp(argv[1], "framebuffer-info-depth-only"))
        framebuffer_info_test(0, 2);
    else if (!strcmp(argv[1], "framebuffer-info-stale"))
        framebuffer_info_stale_test();
    else if (!strcmp(argv[1], "framebuffer-info-reject"))
        framebuffer_info_reject_test();
    else if (!strcmp(argv[1], "framebuffer-info-lifecycle"))
        framebuffer_info_lifecycle_test();
    else if (!strcmp(argv[1], "framebuffer-info-xrgb-single-passthrough"))
        framebuffer_xrgb_single_passthrough_test(0);
    else if (!strcmp(argv[1], "framebuffer-info-xrgb-single-empty-rect"))
        framebuffer_xrgb_single_passthrough_test(1);
    else if (!strcmp(argv[1], "framebuffer-info-xrgb-single-depth-only"))
        framebuffer_xrgb_single_passthrough_test(2);
    else if (!strncmp(argv[1], "framebuffer-info-xrgb-convolution-reject",
                      sizeof("framebuffer-info-xrgb-convolution-reject") - 1u))
        framebuffer_xrgb_convolution_reject_test(
            strstr(argv[1], "-mag-") ? 6u : 7u,
            strstr(argv[1], "-min-") ? 2u : 4u,
            strstr(argv[1], "-immediate") != NULL);
    else if (!strncmp(argv[1], "framebuffer-info-xrgb-convolution-approx-",
                      sizeof("framebuffer-info-xrgb-convolution-approx-") - 1u))
        framebuffer_xrgb_convolution_approx_test(strstr(argv[1], "-immediate") != NULL);
    else if (!strncmp(argv[1], "quincunx-approx-reject-",
                      sizeof("quincunx-approx-reject-") - 1u))
        quincunx_approx_rejection_test(argv[1]);
    else if (!strcmp(argv[1], "quincunx-approx-lifecycle"))
        quincunx_approx_lifecycle_test();
    else if (!strcmp(argv[1], "quincunx-approx-reference-sweep"))
        quincunx_approx_reference_sweep_test();
    else if (!strcmp(argv[1], "quincunx-approx-render-target-resolve"))
        quincunx_approx_render_target_resolve_test();
    else if (!strncmp(argv[1], "framebuffer-info-xrgb-from-", 27)) {
        unsigned from = strstr(argv[1], "-from-aa-") ? SURFACE_XRGB_AA
                      : strstr(argv[1], "-from-argb-") ? SURFACE_ARGB_SINGLE
                      : SURFACE_XRGB_SINGLE;
        unsigned to = strstr(argv[1], "-to-aa-") ? SURFACE_XRGB_AA
                    : strstr(argv[1], "-to-argb-") ? SURFACE_ARGB_SINGLE
                    : SURFACE_XRGB_SINGLE;
        framebuffer_xrgb_transition_test(from, to, strstr(argv[1], "-immediate") != NULL);
    }
    else if (!strcmp(argv[1], "error-thread"))
        error_thread_test();
    else if (!strcmp(argv[1], "registration"))
        registration_test();
    else if (!strncmp(argv[1], "mock-", 5))
        mock_order_test(argv[1]);
    else if (!strcmp(argv[1], "split-publication-order"))
        split_publication_order_test();
    else if (!strncmp(argv[1], "basic-feedback-", 15))
        basic_feedback_test(argv[1]);
    else if (!strcmp(argv[1], "cpu-write-counterexample"))
        cpu_write_counterexample_test();
    else if (!strcmp(argv[1], "surface-switch"))
        surface_switch_test();
    else
        failure_test(argv[1]);
    bw_metal_backend_stop();
    if (!s_failed)
        printf("Metal backend %s: passed\n", argv[1]);
    return s_failed ? 1 : 0;
}
