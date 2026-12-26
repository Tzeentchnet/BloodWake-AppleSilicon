/* HIFPS_EYE: the camera position a blended frame reads. The real hooks run
 * against synthetic guest memory; no generated game code is used. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/bw_hifps_hooks.c"

#define GUEST_BYTES  0x00300000u
#define STACK        0x00200000u
#define OCEAN        0x001C6990u
#define RA_CULL      0x000390C0u

ptrdiff_t g_xbox_mem_offset;
BW_HOOK_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebp, g_seh_ebp;
unsigned char g_bw_fix_on[BW_FIX_COUNT];
int g_bw_fl_on, g_bw_kickoff_async;

static float eye_in_rain[3], eye_in_bolt[3], eye_in_cull[3];
static int rain_calls, bolt_calls, cull_calls;

bw_edition_t bw_edition(void) { return BW_ED_REMASTERED; }
const char *bw_edition_name(bw_edition_t e) { (void)e; return "remastered"; }
const char *bw_edition_title(bw_edition_t e) { (void)e; return "Remastered"; }
void bw_fix_note_hit(bw_fix_id_t id) { (void)id; }
void bw_edition_add_summary(void (*fn)(void)) { (void)fn; }
void bw_set_host_flip_pace(unsigned hz) { (void)hz; }
void bw_segwalk_default(int on) { (void)on; }
unsigned long long bw_fl_ticks(void) { return 0; }
unsigned bw_fl_us_since(unsigned long long t) { (void)t; return 0; }
void bw_fl_event_(unsigned a, unsigned b, unsigned c, unsigned d)
{
    (void)a; (void)b; (void)c; (void)d;
}
void bw_fl_thread(int role) { (void)role; }
void bw_ocean_eval(void) { assert(!"no ocean vertices here"); }
void sub_000E3804(void) { assert(!"no dice here"); }
void sub_00084AE0_gen(void) { assert(!"unexpected call"); }
void sub_00085850_gen(void) { assert(!"unexpected call"); }
void sub_00091380_gen(void) { assert(!"unexpected call"); }
void sub_00083EF0_gen(void) { assert(!"unexpected call"); }
void sub_00028600_gen(void) { assert(!"unexpected call"); }
void sub_00098130_gen(void) { assert(!"unexpected call"); }
void sub_00026040_gen(void) { assert(!"unexpected call"); }
void sub_00026090_gen(void) { assert(!"unexpected call"); }
void sub_00038210_gen(void) { assert(!"unexpected call"); }

void sub_00038720(void);

static uint32_t eye_va(unsigned view) { return CAM_VA + view * CAM_STRIDE + CAM_EYE; }
static void get3(float *out, uint32_t va) { memcpy(out, HP(va), 12); }
static void set3(uint32_t va, float x, float y, float z)
{
    float v[3] = { x, y, z };
    memcpy(HP(va), v, 12);
}
static int is3(const float *v, float x, float y, float z)
{
    return v[0] == x && v[1] == y && v[2] == z;
}
static int at3(uint32_t va, float x, float y, float z)
{
    float v[3];
    get3(v, va);
    return is3(v, x, y, z);
}

void sub_0002E530_gen(void) { rain_calls++; get3(eye_in_rain, eye_va(0)); g_esp += 8; }
void sub_00030250_gen(void) { bolt_calls++; get3(eye_in_bolt, eye_va(0)); g_esp += 4; }
void sub_00038720_gen(void) { cull_calls++; get3(eye_in_cull, OCEAN + 0x30u); g_esp += 24; }

/* Two game steps: every view moves 8 units along x and looks the same way. */
static void steps(unsigned views)
{
    unsigned n;
    s_nviews = s_nviews_prev = views;
    for (n = 0; n < views; n++) {
        CamKey *a = &s_cam_prev[n], *b = &s_cam_cur[n];
        memset(a, 0, sizeof *a);
        a->eye[0] = 16.0f * (float)n; a->eye[2] = 4.0f;
        a->at[0] = a->eye[0]; a->at[1] = 32.0f; a->at[2] = 4.0f;
        a->up[2] = 1.0f;
        *b = *a;
        b->eye[0] += 8.0f; b->at[0] += 8.0f;
        memcpy(HP(eye_va(n)), b->eye, 12);
    }
}

static void test_blend_and_restore(void)
{
    static uint8_t before[MAX_VIEWS * CAM_STRIDE + 0x1000];
    unsigned n;
    steps(2);
    memcpy(before, HP(CAM_VA), sizeof before);
    apply_interp(0.25f);
    assert(at3(eye_va(0), 2.0f, 0.0f, 4.0f) && at3(eye_va(1), 18.0f, 0.0f, 4.0f));
    for (n = 0; n < 2; n++) {
        /* the same eye the view matrix was built from: it maps to the origin */
        const float *m = HP(RCAM_VA(n + 1)), *e = HP(eye_va(n));
        int k;
        for (k = 0; k < 3; k++)
            assert(fabsf(e[0]*m[k] + e[1]*m[4+k] + e[2]*m[8+k] + m[12+k]) < 1e-4f);
    }
    restore_interp();
    assert(!memcmp(before, HP(CAM_VA), sizeof before) && s_eye_written == 0);
    assert(s_st_eye == 2 && s_st_eyeover == 0);

    /* an eye the frame itself wrote is the game's: left alone and counted */
    apply_interp(0.25f);
    set3(eye_va(1), 100.0f, 101.0f, 102.0f);
    restore_interp();
    assert(at3(eye_va(0), 8.0f, 0.0f, 4.0f) && at3(eye_va(1), 100.0f, 101.0f, 102.0f));
    assert(s_st_eyeover == 1);

    /* a cut shows the step, so its eye stays the step's */
    steps(1);
    s_cam_cur[0].mode = s_cam_prev[0].mode + 1;
    apply_interp(0.25f);
    assert(s_eye_written == 0 && at3(eye_va(0), 8.0f, 0.0f, 4.0f));
    restore_interp();
}

static void test_state_keepers(void)
{
    steps(1);
    apply_interp(0.25f);
    s_on = s_rain = 1;
    HU32(STACK + 4) = 0;
    g_ecx = 0x00010000u; g_esp = STACK;
    sub_0002E530();
    assert(rain_calls == 1 && is3(eye_in_rain, 8.0f, 0.0f, 4.0f));
    assert(at3(eye_va(0), 2.0f, 0.0f, 4.0f));
    s_rain = 0;
    g_ecx = 0x00010000u; g_esp = STACK;
    sub_0002E530();
    assert(rain_calls == 2 && is3(eye_in_rain, 8.0f, 0.0f, 4.0f));
    assert(at3(eye_va(0), 2.0f, 0.0f, 4.0f));
    s_on = 0;
    g_ecx = 0x00010000u; g_esp = STACK;
    sub_00030250();
    assert(bolt_calls == 1 && is3(eye_in_bolt, 8.0f, 0.0f, 4.0f));
    assert(at3(eye_va(0), 2.0f, 0.0f, 4.0f));
    restore_interp();
    assert(at3(eye_va(0), 8.0f, 0.0f, 4.0f));
}

static void cull(uint32_t return_address)
{
    g_ecx = OCEAN; g_esp = STACK;
    HU32(STACK) = return_address;
    HF32(STACK + 0x14) = 1.0f;
    sub_00038720();
    assert(g_esp == STACK + 24);
}

static void test_ocean(void)
{
    unsigned long picked = s_st_eyeocean;
    steps(2);
    apply_interp(0.25f);
    memcpy(HP(OCEAN + 0x30u), HP(eye_va(1)), 12);         /* as Ocean_Render copies it */
    cull(RA_CULL);
    assert(cull_calls == 1 && is3(eye_in_cull, 24.0f, 0.0f, 4.0f));
    assert(at3(OCEAN + 0x30u, 18.0f, 0.0f, 4.0f) && s_st_eyeocean == picked + 1);

    /* a recursive call, and an eye that is not one of ours, pass through */
    cull(0x00038800u);
    assert(is3(eye_in_cull, 18.0f, 0.0f, 4.0f));
    set3(OCEAN + 0x30u, 1.0f, 2.0f, 3.0f);
    cull(RA_CULL);
    assert(is3(eye_in_cull, 1.0f, 2.0f, 3.0f) && at3(OCEAN + 0x30u, 1.0f, 2.0f, 3.0f));
    restore_interp();

    /* outside a blended frame nothing is swapped */
    memcpy(HP(OCEAN + 0x30u), HP(eye_va(0)), 12);
    cull(RA_CULL);
    assert(is3(eye_in_cull, 8.0f, 0.0f, 4.0f) && s_st_eyeocean == picked + 1);
}

static void test_off(void)
{
    unsigned long blended = s_st_eye;
    s_eye = 0;
    steps(1);
    apply_interp(0.25f);
    assert(s_cam_written == 1 && s_eye_written == 0);
    assert(at3(eye_va(0), 8.0f, 0.0f, 4.0f) && s_st_eye == blended);
    memcpy(HP(OCEAN + 0x30u), HP(eye_va(0)), 12);
    cull(RA_CULL);
    assert(is3(eye_in_cull, 8.0f, 0.0f, 4.0f));
    restore_interp();
    assert(at3(eye_va(0), 8.0f, 0.0f, 4.0f));
}

/* The switch: on by default in Remastered, off with the fix or BW_HIFPS_EYE=0. */
static void test_switch(void)
{
    setenv("BW_HIFPS", "120", 1);
    g_bw_fix_on[BW_FIX_HIFPS] = 1;
    unsetenv("BW_HIFPS_EYE");
    g_bw_fix_on[BW_FIX_HIFPS_EYE] = 1;
    assert(bw_hifps_boot(1) == 120 && s_eye == 1);
    setenv("BW_HIFPS_EYE", "0", 1);
    assert(bw_hifps_boot(1) == 120 && s_eye == 0);
    unsetenv("BW_HIFPS_EYE");
    g_bw_fix_on[BW_FIX_HIFPS_EYE] = 0;
    assert(bw_hifps_boot(1) == 120 && s_eye == 0);
}

int main(void)
{
    void *memory = calloc(1, GUEST_BYTES);
    assert(memory);
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)memory;
    s_cam_ok = 1;
    test_blend_and_restore();
    test_state_keepers();
    test_ocean();
    test_off();
    test_switch();
    free(memory);
    puts("high-frame-rate eye: OK");
    return 0;
}
