/* Vertex programs run many vertices at a time (bw_vsh_batch.h) against the
 * field() loop, which reads every instruction from the packed words and owns
 * the meaning of each. Results must match bit for bit; the one thing allowed
 * to differ is which NaN a NaN is.
 *
 *   bw_vertex_programs_test <case>     one case
 *   bw_vertex_programs_test time       prints both speeds; checks nothing */
/* By path: the toolkit's own copy, without the batches, has the same name. */
#include "../../src/toolkit_patches/kernel/nv2a_vsh_interp.c"

#include <time.h>

#define LANES BW_VSH_LANES

static int s_failed;
#define CHECK(cond) do { if (!(cond)) { s_failed++; \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static uint32_t s_rng = 12345u;

static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 17;
    s_rng ^= s_rng << 5;
    return s_rng;
}

static float rndf(void)
{
    return ((float)(rnd() & 0xFFFF) / 65535.0f - 0.5f) * 8.0f;
}

/* Values where a rewritten expression is most likely to part company with the
 * original: signed zeros, denormals, infinities, NaN, the rcc limits, the lit
 * exponent limits, and numbers whose products overflow or underflow. */
static float rnd_special(void)
{
    static const float v[] = {
        0.0f, -0.0f, 1.0f, -1.0f, 0.5f, -0.5f, 0.999f, -0.001f, 1e-42f, -1e-42f,
        1.17549435e-38f, 3.4e38f, -3.4e38f, 1e20f, -1e20f, 1e-20f, -1e-20f,
        5.42101e-20f, 1.884467e19f, 127.9961f, -127.9961f, 128.5f, -200.0f,
        16777216.0f, 191.0f, 95.5f,
    };
    uint32_t n = (uint32_t)(sizeof v / sizeof v[0]), i = rnd() % (n + 3);
    if (i < n)
        return v[i];
    return i == n ? INFINITY : i == n + 1 ? -INFINITY : NAN;
}

/* One random instruction, any op and any source. Its writes to c[] are dropped
 * while CXT_WRITE is off, as it is in every case but `refused`. */
static void random_ins(uint32_t w[4], int final)
{
    w[0] = 0;
    w[1] = rnd() & 0x0FFFFFFFu;
    w[2] = rnd();
    w[3] = rnd() & ~1u;
    /* Keep most a0-relative reads inside c[], and let some leave it. */
    w[1] = (w[1] & ~(0xFFu << 13)) | ((rnd() % (rnd() % 8 ? 96u : 256u)) << 13);
    if (final)
        w[3] |= 1u;
}

static void load_random_program(uint32_t start, uint32_t len)
{
    uint32_t i, w[4];
    for (i = 0; i < len; i++) {
        random_ins(w, i + 1 == len);
        nv2a_vsh_set_instruction(start + i, w);
    }
    nv2a_vsh_set_start_slot(start);
}

static void load_constants(float (*value)(void))
{
    uint32_t i, k;
    float v[4];
    for (i = 0; i < NV2A_VSH_CONSTANTS; i++) {
        for (k = 0; k < 4; k++)
            v[k] = value();
        nv2a_vsh_set_constant(i, v);
    }
}

static int same_float(float a, float b)
{
    uint32_t x, y;
    if (a != a && b != b)
        return 1;
    memcpy(&x, &a, 4);
    memcpy(&y, &b, 4);
    return x == y;
}

static int same_output(const Nv2aVshOutput *a, const Nv2aVshOutput *b)
{
    const float *x = (const float *)a, *y = (const float *)b;
    size_t i;
    for (i = 0; i < sizeof *a / sizeof *x; i++)
        if (!same_float(x[i], y[i]))
            return 0;
    return 1;
}

static BwVshReg s_in[NV2A_VSH_INPUTS];
static float    s_vin[LANES][NV2A_VSH_INPUTS][4];

static void fill_inputs(float (*value)(void))
{
    uint32_t l, i, k;
    for (l = 0; l < LANES; l++)
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            for (k = 0; k < 4; k++)
                s_in[i][k][l] = s_vin[l][i][k] = value();
}

/* Run the loaded program both ways on n vertices. Returns how many differ. */
static unsigned compare(uint32_t n)
{
    Nv2aVshOutput got[LANES], want;
    uint32_t slot[LANES], used, l;
    unsigned bad = 0;

    memset(got, 0xA5, sizeof got);
    if (!bw_vsh_batch_begin(&used))
        return n;
    for (l = 0; l < n; l++)
        slot[l] = l;
    bw_vsh_batch_run((const BwVshReg *)s_in, n, got, slot);
    for (l = 0; l < n; l++) {
        if (!vsh_run_fields((const float (*)[4])s_vin[l], &want)
         || !same_output(&got[l], &want))
            bad++;
    }
    return bad;
}

/* Programs of every length up to 40, partly filled groups included. */
static void test_random(void)
{
    unsigned p, bad = 0;
    for (p = 0; p < 20000; p++) {
        load_random_program(rnd() % 64, 1 + rnd() % 40);
        if (p % 4 == 0)
            load_constants(rndf);
        fill_inputs(rndf);
        bad += compare(1 + rnd() % LANES);
    }
    CHECK(bad == 0);
}

/* Each MAC op with each ILU op, straight from inputs and constants to an
 * output, so one wrong expression cannot hide behind the next instruction. */
static void run_single_ops(float (*value)(void), unsigned rounds)
{
    uint32_t mac, ilu, w[4];
    unsigned r;
    for (mac = 0; mac < 16; mac++) {
        for (ilu = 0; ilu < 8; ilu++) {
            unsigned bad = 0;
            for (r = 0; r < rounds; r++) {
                random_ins(w, 1);
                w[1] = (w[1] & ~(0x7Fu << 21)) | ilu << 25 | mac << 21;
                w[3] = (w[3] & ~(0xFFu << 3 | 0xFu << 12)) | 1u << 11
                     | (3u + rnd() % 10u) << 3 | 0xFu << 12;
                nv2a_vsh_set_instruction(0, w);
                nv2a_vsh_set_start_slot(0);
                load_constants(value);
                fill_inputs(value);
                bad += compare(LANES);
            }
            if (bad)
                fprintf(stderr, "mac %u ilu %u: %u differ\n", mac, ilu, bad);
            CHECK(bad == 0);
        }
    }
}

static void test_single_ops(void) { run_single_ops(rndf, 60); }

static void test_special_values(void)
{
    unsigned p, bad = 0;
    run_single_ops(rnd_special, 120);
    for (p = 0; p < 4000; p++) {
        load_random_program(0, 1 + rnd() % 8);
        load_constants(rnd_special);
        fill_inputs(rnd_special);
        bad += compare(LANES);
    }
    CHECK(bad == 0);
}

/* The repeated constants and the decoded program are kept between batches:
 * every kind of upload has to be noticed. */
static void test_upload_changes(void)
{
    unsigned p, bad = 0;
    uint32_t w[4];
    float v[4];
    int k;

    load_constants(rndf);
    load_random_program(0, 40);
    load_random_program(60, 40);
    for (p = 0; p < 20000; p++) {
        switch (rnd() % 7) {
        case 0:                                        /* one instruction */
            random_ins(w, 0);
            nv2a_vsh_set_instruction(rnd() % 39, w);
            break;
        case 1: nv2a_vsh_set_start_slot(rnd() % 2 ? 0 : 60 + rnd() % 30); break;
        case 2:                                        /* a word of c[], as the FIFO */
            nv2a_vsh_set_constant_load(rnd() % NV2A_VSH_CONSTANTS);
            v[0] = rndf();
            memcpy(&w[0], &v[0], 4);
            nv2a_vsh_constant_word(w[0]);
            break;
        case 3:
            v[0] = rndf();
            memcpy(&w[0], &v[0], 4);
            nv2a_vsh_constant_component(rnd() % NV2A_VSH_CONSTANTS, rnd() % 4, w[0]);
            break;
        case 4:
            for (k = 0; k < 4; k++)
                v[k] = rndf();
            nv2a_vsh_set_constant(rnd() % NV2A_VSH_CONSTANTS, v);
            break;
        case 5: load_random_program(60, 40); break;
        default: break;                                /* nothing changed */
        }
        fill_inputs(rndf);
        bad += compare(1 + rnd() % LANES);
    }
    CHECK(bad == 0);
}

static void test_refused(void)
{
    uint32_t used, i, w[4];

    load_random_program(0, 4);
    CHECK(bw_vsh_batch_begin(&used) == 1);
    nv2a_vsh_set_cxt_write(1);
    CHECK(bw_vsh_batch_begin(&used) == 0);             /* could write c[] */
    nv2a_vsh_set_cxt_write(0);
    CHECK(bw_vsh_batch_begin(&used) == 1);
    for (i = 0; i < NV2A_VSH_SLOTS; i++) {
        random_ins(w, 0);
        nv2a_vsh_set_instruction(i, w);
    }
    CHECK(bw_vsh_batch_begin(&used) == 0);             /* no FINAL */
    nv2a_vsh_set_start_slot(NV2A_VSH_SLOTS);
    CHECK(bw_vsh_batch_begin(&used) == 0);             /* no program */
    nv2a_vsh_set_start_slot(0);
}

/* The caller fetches only the inputs it is told of, so whatever lies in the
 * others must not matter -- and the ones named must not be too many. */
static void test_inputs_named(void)
{
    unsigned p, bad = 0, missed = 0;
    load_constants(rndf);
    for (p = 0; p < 5000; p++) {
        uint32_t used = 0, i, k, l;
        load_random_program(0, 1 + rnd() % 6);
        fill_inputs(rndf);
        CHECK(bw_vsh_batch_begin(&used) == 1);
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            if (!(used & (1u << i))) {
                missed++;
                for (k = 0; k < 4; k++)
                    for (l = 0; l < LANES; l++)
                        s_in[i][k][l] = NAN;
            }
        bad += compare(LANES);
    }
    CHECK(bad == 0);
    CHECK(missed > 0);
}

/* Results go where they are sent, and nowhere else. */
static void test_output_slots(void)
{
    Nv2aVshOutput got[64], want, untouched;
    uint32_t slot[LANES], used, l, i;
    unsigned p;

    memset(&untouched, 0x5A, sizeof untouched);
    load_constants(rndf);
    for (p = 0; p < 500; p++) {
        uint32_t n = 1 + rnd() % LANES, at = 0;
        load_random_program(0, 1 + rnd() % 20);
        fill_inputs(rndf);
        for (i = 0; i < 64; i++)
            got[i] = untouched;
        for (l = 0; l < LANES; l++) {
            at += 1 + rnd() % 3;                       /* gaps, as repeats leave */
            slot[l] = l < n ? at : 63;
        }
        CHECK(bw_vsh_batch_begin(&used) == 1);
        bw_vsh_batch_run((const BwVshReg *)s_in, n, got, slot);
        for (i = 0; i < 64; i++) {
            for (l = 0; l < n && slot[l] != i; l++)
                ;
            if (l == n) {
                CHECK(memcmp(&got[i], &untouched, sizeof untouched) == 0);
            } else {
                vsh_run_fields((const float (*)[4])s_vin[l], &want);
                CHECK(same_output(&got[i], &want));
            }
        }
    }
}

/* Point sprites take their size from the last vertex run. */
static void test_point_size(void)
{
    uint32_t w[4] = {0}, used, n, l, slot[LANES];
    Nv2aVshOutput out[LANES], ref;

    w[1] = 1u << 21 | 3u << 9 | 0x1Bu;                 /* mov oPts, v3 */
    w[2] = 2u << 26;
    w[3] = 0xFu << 12 | 1u << 11 | 6u << 3 | 1u;
    nv2a_vsh_set_instruction(0, w);
    nv2a_vsh_set_start_slot(0);
    fill_inputs(rndf);
    for (l = 0; l < LANES; l++)
        slot[l] = l;
    for (n = 1; n <= LANES; n++) {
        float want;
        vsh_run_fields((const float (*)[4])s_vin[n - 1], &ref);
        want = bw_vsh_last_point_size();
        CHECK(want == s_vin[n - 1][3][0]);
        s_bw_last_pts = -1.0f;
        CHECK(bw_vsh_batch_begin(&used) == 1 && used == 1u << 3);
        bw_vsh_batch_run((const BwVshReg *)s_in, n, out, slot);
        CHECK(same_float(bw_vsh_last_point_size(), want));
    }
}

static double now_ns(void)
{
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

/* A program shaped like the title's: matrix DP4s, some lighting, the D3D
 * epilogue's reciprocal. Vertices per batch as a fight has them. */
static void time_both(void)
{
    static const uint32_t sizes[] = {3, 4, 8, 16, 64, 256};
    uint32_t i, s, w[4], used, slot[LANES];
    Nv2aVshOutput out[LANES];
    for (i = 0; i < 36; i++) {
        uint32_t mac = i % 9 == 8 ? 0 : i % 3 == 0 ? 7 : i % 3 == 1 ? 4 : 2;
        uint32_t ilu = i % 9 == 8 ? 2 + i / 9 % 3 : 0;
        w[0] = 0;
        w[1] = ilu << 25 | mac << 21 | (96 + i) << 13 | (i % 4) << 9 | 0x1Bu;
        w[2] = (i % 2 ? 2u : 1u) << 26 | (i % 6) << 28 | 0x1Bu << 17 | 3u << 11 | 0x1Bu << 2;
        w[3] = 1u << 28 | (i % 6) << 30 | 0xFu << 24 | (i % 7) << 20 | (ilu ? 8u << 16 : 0)
             | (i % 5 == 0 ? 0xFu << 12 | 1u << 11 | (3 + i / 5) << 3 : 0) | (i == 35);
        nv2a_vsh_set_instruction(i, w);
    }
    nv2a_vsh_set_start_slot(0);
    load_constants(rndf);
    fill_inputs(rndf);
    for (i = 0; i < LANES; i++)
        slot[i] = i;
    for (s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        double t0, one = 1e30, many = 1e30;
        uint32_t rep, r, v, N = sizes[s], reps = 200000 / N;
        for (rep = 0; rep < 5; rep++) {
            t0 = now_ns();
            for (r = 0; r < reps; r++) {
                s_const_gen++;
                for (v = 0; v < N; v++)
                    vsh_run_decoded((const float (*)[4])s_vin[v % LANES], &out[v % LANES]);
            }
            t0 = (now_ns() - t0) / ((double)reps * N);
            if (t0 < one) one = t0;
            t0 = now_ns();
            for (r = 0; r < reps; r++) {
                s_const_gen++;
                bw_vsh_batch_begin(&used);
                for (v = 0; v < N; v += LANES)
                    bw_vsh_batch_run((const BwVshReg *)s_in, N - v < LANES ? N - v : LANES,
                                     out, slot);
            }
            t0 = (now_ns() - t0) / ((double)reps * N);
            if (t0 < many) many = t0;
        }
        printf("%4u vertices a batch: %6.1f ns each one at a time, %6.1f ns together (%.1fx)\n",
               N, one, many, one / many);
    }
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } cases[] = {
        {"random", test_random}, {"single-ops", test_single_ops},
        {"special-values", test_special_values},
        {"upload-changes", test_upload_changes}, {"refused", test_refused},
        {"inputs-named", test_inputs_named}, {"output-slots", test_output_slots},
        {"point-size", test_point_size},
    };
    size_t i;
    if (argc == 2 && !strcmp(argv[1], "time")) {
        time_both();
        return 0;
    }
    for (i = 0; argc == 2 && i < sizeof cases / sizeof cases[0]; i++)
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].run();
            if (s_failed)
                fprintf(stderr, "%s: %d checks failed\n", argv[1], s_failed);
            return s_failed != 0;
        }
    fprintf(stderr, "usage: bw_vertex_programs_test <case>|time\n");
    return 2;
}
