/*
 * PC port: VIF1 and VU1 (micro mode) interpreter.
 *
 * VIF1 decodes the word stream DMA channel 1 delivers: unpacks into VU1 data
 * memory (every format, CL/WL cycles, masks, offset/difference modes, the
 * TOPS double buffer), loads microprograms (MPG), passes DIRECT/DIRECTHL
 * data to the GIF and starts VU1 (MSCAL/MSCNT/MSCALF), which runs to its
 * E-bit before VIF1 continues -- the ordering the FLUSH* codes guarantee.
 *
 * VU1 executes upper/lower instruction pairs with the branch delay slot, the
 * E-bit delay slot and the I-bit LOI. Each pair is decoded once (the decode
 * cache is invalidated by MPG uploads) and the four-lane arithmetic runs as
 * SSE vectors. Timing is modelled only as far as microcode can observe it:
 * each pair is one cycle, reads of an FMAC result still in flight stall until
 * it is ready (4 cycles), DIV/SQRT/RSQRT deliver Q after 7/7/13 cycles, EFU
 * results reach P after their latency, and MAC/status/clip flags become
 * visible 4 cycles after the instruction that set them. These pipelines are
 * evaluated lazily, when Q, P or a flag is read; MAC flags are computed at
 * all only while the resident microcode contains an instruction that reads
 * them, and the translated code skips the ones no read can see (vu1gen's
 * mac_live) and stall checks that cannot stall (stall_free). VU floats never produce Inf/NaN: results clamp to +-FLT_MAX, and the
 * VU1 thread runs with denormals flushed to zero, as the VU does.
 */
#include <float.h>
#include <math.h>
#include <xmmintrin.h>
#include <emmintrin.h>
#include <pthread.h>

#include "pc_platform.h"
#include "pc_gs.h"

typedef float v4f __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));

typedef union {
    v4f v;
    v4i vi;
    float f[4];
    uint32_t u[4];
    int32_t i[4];
} Vec;

#define HIST 8
#define AFTER(a, b) ((int32_t)((a) - (b)) > 0)      /* a later than b */

typedef struct {
    Vec vf[32];
    Vec acc;
    uint16_t vi[16];
    float i, r;
    uint32_t pc;
    uint32_t cycle;         /* 32-bit, compared with wrap-safe differences */
    uint32_t vf_ready[32];
    /* Q and P: value visible now and the one in flight */
    float q, q_pending, p, p_pending;
    uint32_t q_ready, p_ready;
    int q_busy, p_busy;
    /* flag histories: entry k becomes visible at at[k] */
    uint32_t mac_at[HIST], clip_at[HIST];
    uint32_t mac_val[HIST], clip_val[HIST];
    unsigned int mac_n, clip_n;
    uint32_t clip_base, mac_base, sticky, mac_or;   /* mac_or: every MAC since FSSET */
} VuState;

/* The code below works on a state it is handed (V): the interpreter on vu
 * itself, translated programs on a local copy, which the compiler can keep
 * in registers. The flag histories are always vu's own. */
static VuState vu;

static uint8_t vu1_mem[0x4000] __attribute__((aligned(16)));
static uint8_t vu1_code[0x4000] __attribute__((aligned(8)));
uint32_t vu1_top, vu1_itop;
unsigned int pc_stat_vu1, pc_stat_xgkick;
unsigned long long pc_tsc_vu1, pc_tsc_kick, pc_stat_pairs;
unsigned long long pc_prog_pairs[2048], pc_prog_calls[2048];

unsigned long long pc_stat_aot_calls, pc_stat_interp_calls;

void pc_vu1_prog_report(void)
{
    int k, j;

    pc_log("  vu1 calls: translated %llu, interpreted %llu", pc_stat_aot_calls, pc_stat_interp_calls);
    pc_stat_aot_calls = pc_stat_interp_calls = 0;

    for (j = 0; j < 5; j++) {
        int best = -1;
        for (k = 0; k < 2048; k++)
            if (pc_prog_pairs[k] && (best < 0 || pc_prog_pairs[k] > pc_prog_pairs[best]))
                best = k;
        if (best < 0)
            break;
        pc_log("  vu1 prog @%d: %llu calls, %.1fM pairs (%.0f/call)", best, pc_prog_calls[best],
               pc_prog_pairs[best] / 1e6, (double)pc_prog_pairs[best] / pc_prog_calls[best]);
        pc_prog_pairs[best] = 0;
    }
    memset(pc_prog_pairs, 0, sizeof(pc_prog_pairs));
    memset(pc_prog_calls, 0, sizeof(pc_prog_calls));
}

uint8_t *vu1_data_mem(void) { return vu1_mem; }
uint8_t *vu1_code_mem(void) { return vu1_code; }

static inline Vec *mem_qw(uint32_t a) { return (Vec *)(vu1_mem + (a & 0x3FF) * 16); }

/* ------------------------------------------------------------------ */
/* lane masks, clamping                                                 */

/* dest field (x = bit 3) -> lane mask; constant, so translated code with a
 * known dest folds the masking away */
#define DM(d) { (d) & 8 ? -1 : 0, (d) & 4 ? -1 : 0, (d) & 2 ? -1 : 0, (d) & 1 ? -1 : 0 }
static const v4i dest_mask[16] = {
    DM(0), DM(1), DM(2), DM(3), DM(4), DM(5), DM(6), DM(7),
    DM(8), DM(9), DM(10), DM(11), DM(12), DM(13), DM(14), DM(15),
};
#undef DM
static const v4f vmax = { FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX };
static const v4f vmin = { -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX };

static inline v4f clampv(v4f r)
{
    return (v4f)_mm_min_ps(_mm_max_ps((__m128)r, (__m128)vmin), (__m128)vmax);
}

static inline v4f bcast(float f) { return (v4f){ f, f, f, f }; }

static inline void store_masked(Vec *d, v4f r, unsigned dest)
{
    v4i m = dest_mask[dest];
    d->vi = (d->vi & ~m) | ((v4i)r & m);
}

/* ------------------------------------------------------------------ */
/* lazy pipelines                                                       */

static inline __attribute__((always_inline)) float q_now(VuState *const V)
{
    if (V->q_busy && !AFTER(V->q_ready, V->cycle)) {
        V->q = V->q_pending;
        V->q_busy = 0;
    }
    return V->q;
}

static inline __attribute__((always_inline)) float p_now(VuState *const V)
{
    if (V->p_busy && !AFTER(V->p_ready, V->cycle)) {
        V->p = V->p_pending;
        V->p_busy = 0;
    }
    return V->p;
}

static int uses_mac;        /* resident code reads MAC/status flags */

static inline __attribute__((always_inline)) void mac_push(VuState *const V, int st, uint32_t m)
{
    if (st) {               /* newest first */
        V->mac_val[4] = V->mac_val[3];
        V->mac_val[3] = V->mac_val[2];
        V->mac_val[2] = V->mac_val[1];
        V->mac_val[1] = V->mac_val[0];
        V->mac_val[0] = m;
        return;
    }
    unsigned k = vu.mac_n++ & (HIST - 1);

    vu.mac_at[k] = V->cycle + 4;
    vu.mac_val[k] = m;
    vu.mac_or |= m;
}

static uint32_t mac_now(uint32_t cycle)
{
    uint32_t v = vu.mac_base;
    unsigned k, n = vu.mac_n < HIST ? vu.mac_n : HIST;

    /* newest entry that is already visible: walk back from the newest */
    for (k = 0; k < n; k++) {
        unsigned e = (vu.mac_n - 1 - k) & (HIST - 1);
        if (!AFTER(vu.mac_at[e], cycle))
            return vu.mac_val[e];
    }
    return n == HIST ? vu.mac_val[vu.mac_n & (HIST - 1)] : v;
}

static uint32_t status_of(uint32_t m)
{
    uint32_t st = 0;

    uint32_t sticky = vu.sticky;

    if (m & 0x000F) st |= 1;
    if (m & 0x00F0) st |= 2;
    if (vu.mac_or & 0x000F) sticky |= 1 << 6;
    if (vu.mac_or & 0x00F0) sticky |= 2 << 6;
    return st | (sticky & 0xFC0);
}

static inline __attribute__((always_inline)) void clip_push(VuState *const V, int st, uint32_t c)
{
    if (st) {
        V->clip_val[4] = V->clip_val[3];
        V->clip_val[3] = V->clip_val[2];
        V->clip_val[2] = V->clip_val[1];
        V->clip_val[1] = V->clip_val[0];
        V->clip_val[0] = c & 0xFFFFFF;
        return;
    }
    unsigned k = vu.clip_n++ & (HIST - 1);

    vu.clip_at[k] = V->cycle + 4;
    vu.clip_val[k] = c & 0xFFFFFF;
}

/* clip visible at the current cycle */
static uint32_t clip_now(uint32_t cycle)
{
    uint32_t v = vu.clip_base;
    unsigned k, n = vu.clip_n < HIST ? vu.clip_n : HIST;

    /* newest entry that is already visible: walk back from the newest */
    for (k = 0; k < n; k++) {
        unsigned e = (vu.clip_n - 1 - k) & (HIST - 1);
        if (!AFTER(vu.clip_at[e], cycle))
            return vu.clip_val[e];
    }
    return n == HIST ? vu.clip_val[vu.clip_n & (HIST - 1)] : v;
}

/* newest clip value including in-flight ones (CLIP shifts the latest) */
static inline uint32_t clip_latest(void)
{
    return vu.clip_n ? vu.clip_val[(vu.clip_n - 1) & (HIST - 1)] : vu.clip_base;
}

static inline __attribute__((always_inline)) void need_vf(VuState *const V, int r)
{
    if (AFTER(V->vf_ready[r], V->cycle))
        V->cycle = V->vf_ready[r];
}

/* ------------------------------------------------------------------ */
/* decoding                                                             */

enum {      /* upper operations */
    U_NOP, U_ADD, U_SUB, U_MADD, U_MSUB, U_MUL, U_MAX, U_MINI,
    U_ITOF, U_FTOI, U_ABS, U_CLIP, U_OPMULA, U_OPMSUB,
};
enum { OPK_REG, OPK_BC, OPK_Q, OPK_I };     /* second operand */

enum {      /* lower operations */
    L_NOP, L_LQ, L_SQ, L_ILW, L_ISW, L_IADDIU, L_ISUBIU,
    L_FCEQ, L_FCSET, L_FCAND, L_FCOR, L_FSEQ, L_FSSET, L_FSAND, L_FSOR,
    L_FMEQ, L_FMAND, L_FMOR, L_FCGET,
    L_B, L_BAL, L_JR, L_JALR, L_IBEQ, L_IBNE, L_IBLTZ, L_IBGTZ, L_IBLEZ, L_IBGEZ,
    L_IADD, L_ISUB, L_IADDI, L_IAND, L_IOR,
    L_MOVE, L_MR32, L_LQI, L_SQI, L_LQD, L_SQD, L_DIV, L_SQRT, L_RSQRT, L_WAITQ,
    L_MTIR, L_MFIR, L_ILWR, L_ISWR, L_RNEXT, L_RGET, L_RINIT, L_RXOR,
    L_MFP, L_XTOP, L_XITOP, L_XGKICK,
    L_ESADD, L_ERSADD, L_ELENG, L_ERLENG, L_EATANXY, L_EATANXZ, L_ESUM,
    L_ESQRT, L_ERSQRT, L_ERCPR, L_WAITP, L_ESIN, L_EATAN, L_EEXP,
};

typedef struct {
    uint8_t uop, opk, bc, dest, fd, fs, ft, to_acc, setmac, scale;
    uint8_t lop, ldest, it, is, id, fsf, ftf;
    uint8_t ibit, ebit;
    /* translated code (st = 1): no clock; what each read sees was worked out
     * in advance (vu1gen, "timing worked out in advance") */
    uint8_t st;
    uint8_t qv, pv;         /* Q/P read: 1 the pending result, 0 the one before */
    uint8_t cv, mv;         /* CLIP/MAC flag read: how many results back */
    int32_t imm;            /* immediate, or absolute branch target */
    float loi;
} Dec;

#define NEED(r) do { if (!d->st) need_vf(V, r); } while (0)

/* what is still in flight at some point of a program */
typedef struct {
    uint8_t vf[32];             /* cycles until the register is ready */
    uint8_t q, p;               /* cycles until the pending Q/P shows, 0: it has */
    uint8_t clip[4], mac[4];    /* same for the newest CLIP/MAC results, newest first */
} Tim;

static Dec dec[2048];
static uint8_t dec_ok[2048];

static int lower_reads_mac(uint32_t lo)
{
    uint32_t o = lo >> 25;

    return o == 0x14 || o == 0x16 || o == 0x17 || o == 0x18 || o == 0x1A || o == 0x1B;
}

/* called after an MPG upload of n instructions at instruction address at */
void vu1_code_changed(uint32_t at, uint32_t n)
{
    uint32_t k;

    for (k = 0; k < n; k++)
        dec_ok[(at + k) & 2047] = 0;
    uses_mac = 0;
    for (k = 0; k < 2048 && !uses_mac; k++) {
        uint32_t lo, hi;

        memcpy(&lo, vu1_code + k * 8, 4);
        memcpy(&hi, vu1_code + k * 8 + 4, 4);
        if (!(hi & 0x80000000u) && lower_reads_mac(lo))
            uses_mac = 1;
    }
}

static int16_t imm11(uint32_t op) { return (int16_t)((op & 0x400) ? (op & 0x7FF) | 0xF800 : (op & 0x7FF)); }

static void decode_upper(Dec *d, uint32_t op)
{
    uint32_t opc = op & 0x3F;

    d->dest = (op >> 21) & 15;
    d->ft = (op >> 16) & 31;
    d->fs = (op >> 11) & 31;
    d->fd = (op >> 6) & 31;
    d->to_acc = 0;
    d->setmac = 1;
    d->opk = OPK_REG;
    d->bc = 0;
    d->uop = U_NOP;
    if (opc >= 0x3C) {
        uint32_t sp = (((op >> 6) & 31) << 2) | (op & 3);
        static const uint8_t acc_bc_op[8] = { U_ADD, U_SUB, U_MADD, U_MSUB, 0, 0, U_MUL, 0 };

        d->to_acc = 1;
        if (sp < 0x10 || (sp >= 0x18 && sp < 0x1C)) {
            d->uop = acc_bc_op[sp >> 2];
            d->opk = OPK_BC;
            d->bc = sp & 3;
            return;
        }
        switch (sp) {
        case 0x10: case 0x11: case 0x12: case 0x13:
            d->uop = U_ITOF; d->scale = sp & 3; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x14: case 0x15: case 0x16: case 0x17:
            d->uop = U_FTOI; d->scale = sp & 3; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x1C: d->uop = U_MUL; d->opk = OPK_Q; return;
        case 0x1D: d->uop = U_ABS; d->to_acc = 0; d->setmac = 0; d->fd = d->ft; return;
        case 0x1E: d->uop = U_MUL; d->opk = OPK_I; return;
        case 0x1F: d->uop = U_CLIP; d->to_acc = 0; d->setmac = 0; return;
        case 0x20: d->uop = U_ADD; d->opk = OPK_Q; return;
        case 0x21: d->uop = U_MADD; d->opk = OPK_Q; return;
        case 0x22: d->uop = U_ADD; d->opk = OPK_I; return;
        case 0x23: d->uop = U_MADD; d->opk = OPK_I; return;
        case 0x24: d->uop = U_SUB; d->opk = OPK_Q; return;
        case 0x25: d->uop = U_MSUB; d->opk = OPK_Q; return;
        case 0x26: d->uop = U_SUB; d->opk = OPK_I; return;
        case 0x27: d->uop = U_MSUB; d->opk = OPK_I; return;
        case 0x28: d->uop = U_ADD; return;
        case 0x29: d->uop = U_MADD; return;
        case 0x2A: d->uop = U_MUL; return;
        case 0x2C: d->uop = U_SUB; return;
        case 0x2D: d->uop = U_MSUB; return;
        case 0x2E: d->uop = U_OPMULA; d->dest = 0xE; return;
        default: d->uop = U_NOP; d->to_acc = 0; return;
        }
    }
    if (opc < 0x1C) {
        static const uint8_t bc_op[7] = { U_ADD, U_SUB, U_MADD, U_MSUB, U_MAX, U_MINI, U_MUL };

        d->uop = bc_op[opc >> 2];
        d->opk = OPK_BC;
        d->bc = opc & 3;
        if (d->uop == U_MAX || d->uop == U_MINI)
            d->setmac = 0;
        return;
    }
    switch (opc) {
    case 0x1C: d->uop = U_MUL; d->opk = OPK_Q; return;
    case 0x1D: d->uop = U_MAX; d->opk = OPK_I; d->setmac = 0; return;
    case 0x1E: d->uop = U_MUL; d->opk = OPK_I; return;
    case 0x1F: d->uop = U_MINI; d->opk = OPK_I; d->setmac = 0; return;
    case 0x20: d->uop = U_ADD; d->opk = OPK_Q; return;
    case 0x21: d->uop = U_MADD; d->opk = OPK_Q; return;
    case 0x22: d->uop = U_ADD; d->opk = OPK_I; return;
    case 0x23: d->uop = U_MADD; d->opk = OPK_I; return;
    case 0x24: d->uop = U_SUB; d->opk = OPK_Q; return;
    case 0x25: d->uop = U_MSUB; d->opk = OPK_Q; return;
    case 0x26: d->uop = U_SUB; d->opk = OPK_I; return;
    case 0x27: d->uop = U_MSUB; d->opk = OPK_I; return;
    case 0x28: d->uop = U_ADD; return;
    case 0x29: d->uop = U_MADD; return;
    case 0x2A: d->uop = U_MUL; return;
    case 0x2B: d->uop = U_MAX; d->setmac = 0; return;
    case 0x2C: d->uop = U_SUB; return;
    case 0x2D: d->uop = U_MSUB; return;
    case 0x2E: d->uop = U_OPMSUB; d->dest = 0xE; return;
    case 0x2F: d->uop = U_MINI; d->setmac = 0; return;
    default: d->uop = U_NOP; return;
    }
}

static void decode_lower(Dec *d, uint32_t op, uint32_t pc)
{
    uint32_t opc = op >> 25;

    d->ldest = (op >> 21) & 15;
    d->it = (op >> 16) & 31;
    d->is = (op >> 11) & 31;
    d->id = (op >> 6) & 31;
    d->fsf = (op >> 21) & 3;
    d->ftf = (op >> 23) & 3;
    d->imm = imm11(op);
    d->lop = L_NOP;
    if (opc == 0x40) {
        uint32_t low = op & 0x3F;

        if (low < 0x3C) {
            switch (low) {
            case 0x30: d->lop = L_IADD; break;
            case 0x31: d->lop = L_ISUB; break;
            case 0x32: {
                int imm = (op >> 6) & 31;
                d->lop = L_IADDI;
                d->imm = (imm & 16) ? imm - 32 : imm;
                break;
            }
            case 0x34: d->lop = L_IAND; break;
            case 0x35: d->lop = L_IOR; break;
            }
            return;
        }
        switch ((((op >> 6) & 31) << 2) | (op & 3)) {
        case 0x30: d->lop = L_MOVE; break;
        case 0x31: d->lop = L_MR32; break;
        case 0x34: d->lop = L_LQI; break;
        case 0x35: d->lop = L_SQI; break;
        case 0x36: d->lop = L_LQD; break;
        case 0x37: d->lop = L_SQD; break;
        case 0x38: d->lop = L_DIV; break;
        case 0x39: d->lop = L_SQRT; break;
        case 0x3A: d->lop = L_RSQRT; break;
        case 0x3B: d->lop = L_WAITQ; break;
        case 0x3C: d->lop = L_MTIR; break;
        case 0x3D: d->lop = L_MFIR; break;
        case 0x3E: d->lop = L_ILWR; break;
        case 0x3F: d->lop = L_ISWR; break;
        case 0x40: d->lop = L_RNEXT; break;
        case 0x41: d->lop = L_RGET; break;
        case 0x42: d->lop = L_RINIT; break;
        case 0x43: d->lop = L_RXOR; break;
        case 0x64: d->lop = L_MFP; break;
        case 0x68: d->lop = L_XTOP; break;
        case 0x69: d->lop = L_XITOP; break;
        case 0x6C: d->lop = L_XGKICK; break;
        case 0x70: d->lop = L_ESADD; break;
        case 0x71: d->lop = L_ERSADD; break;
        case 0x72: d->lop = L_ELENG; break;
        case 0x73: d->lop = L_ERLENG; break;
        case 0x74: d->lop = L_EATANXY; break;
        case 0x75: d->lop = L_EATANXZ; break;
        case 0x76: d->lop = L_ESUM; break;
        case 0x78: d->lop = L_ESQRT; break;
        case 0x79: d->lop = L_ERSQRT; break;
        case 0x7A: d->lop = L_ERCPR; break;
        case 0x7B: d->lop = L_WAITP; break;
        case 0x7C: d->lop = L_ESIN; break;
        case 0x7D: d->lop = L_EATAN; break;
        case 0x7E: d->lop = L_EEXP; break;
        }
        return;
    }
    switch (opc) {
    case 0x00: d->lop = L_LQ; break;
    case 0x01: d->lop = L_SQ; break;
    case 0x04: d->lop = L_ILW; break;
    case 0x05: d->lop = L_ISW; break;
    case 0x08: d->lop = L_IADDIU; d->imm = ((op >> 10) & 0x7800) | (op & 0x7FF); break;
    case 0x09: d->lop = L_ISUBIU; d->imm = ((op >> 10) & 0x7800) | (op & 0x7FF); break;
    case 0x10: d->lop = L_FCEQ; d->imm = op & 0xFFFFFF; break;
    case 0x11: d->lop = L_FCSET; d->imm = op & 0xFFFFFF; break;
    case 0x12: d->lop = L_FCAND; d->imm = op & 0xFFFFFF; break;
    case 0x13: d->lop = L_FCOR; d->imm = op & 0xFFFFFF; break;
    case 0x14: d->lop = L_FSEQ; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x15: d->lop = L_FSSET; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x16: d->lop = L_FSAND; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x17: d->lop = L_FSOR; d->imm = ((op >> 10) & 0x800) | (op & 0x7FF); break;
    case 0x18: d->lop = L_FMEQ; break;
    case 0x1A: d->lop = L_FMAND; break;
    case 0x1B: d->lop = L_FMOR; break;
    case 0x1C: d->lop = L_FCGET; break;
    case 0x20: d->lop = L_B; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x21: d->lop = L_BAL; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x24: d->lop = L_JR; break;
    case 0x25: d->lop = L_JALR; break;
    case 0x28: d->lop = L_IBEQ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x29: d->lop = L_IBNE; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2C: d->lop = L_IBLTZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2D: d->lop = L_IBGTZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2E: d->lop = L_IBLEZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    case 0x2F: d->lop = L_IBGEZ; d->imm = (pc + 1 + imm11(op)) & 0x7FF; break;
    }
}

static const Dec *decode(uint32_t pc)
{
    Dec *d = &dec[pc];

    if (!dec_ok[pc]) {
        uint32_t lo, hi;

        memcpy(&lo, vu1_code + pc * 8, 4);
        memcpy(&hi, vu1_code + pc * 8 + 4, 4);
        memset(d, 0, sizeof(*d));
        decode_upper(d, hi);
        d->ibit = (hi >> 31) & 1;
        d->ebit = (hi >> 30) & 1;
        if (d->ibit) {
            memcpy(&d->loi, &lo, 4);
            d->lop = L_NOP;
        } else {
            decode_lower(d, lo, pc);
        }
        dec_ok[pc] = 1;
    }
    return d;
}

/* ------------------------------------------------------------------ */
/* upper execution: result held until the lower op has read its sources */

typedef struct { int valid, to_acc, reg, setmac, st; unsigned dest; v4f v; } UpRes;   /* a local of pair_body */

static inline uint32_t mac_flags(v4f r, unsigned dest)
{
    /* movmskps gives x in bit 0; the MAC flag has x in bit 3 */
    __m128 t = _mm_shuffle_ps((__m128)r, (__m128)r, 0x1B);
    unsigned s = _mm_movemask_ps(t), z = _mm_movemask_ps(_mm_cmpeq_ps(t, _mm_setzero_ps()));

    return (z | s << 4) & (dest | dest << 4);
}

static inline __attribute__((always_inline)) void exec_upper(VuState *const V, const Dec *d, UpRes *upp)
{
    v4f a, b, r;

    upp->valid = 0;
    upp->st = d->st;
    switch (d->uop) {
    case U_NOP:
        return;
    case U_CLIP: {
        static const uint8_t spread[8] = { 0, 1, 4, 5, 16, 17, 20, 21 };
        __m128 s, w, t;
        unsigned over, under;

        NEED(d->fs);
        NEED(d->ft);
        s = (__m128)V->vf[d->fs].v;
        t = (__m128)V->vf[d->ft].v;
        w = _mm_and_ps(_mm_shuffle_ps(t, t, 0xFF), (__m128)_mm_set1_epi32(0x7FFFFFFF));
        /* x, y, z above w: bits 0, 2, 4; below -w: bits 1, 3, 5 */
        over = _mm_movemask_ps(_mm_cmpgt_ps(s, w)) & 7;
        under = _mm_movemask_ps(_mm_cmplt_ps(s, _mm_xor_ps(w, _mm_set1_ps(-0.0f)))) & 7;
        clip_push(V, d->st, (d->st ? V->clip_val[0] : clip_latest()) << 6 | spread[over] | spread[under] << 1);
        return;
    }
    case U_ITOF: {
        static const float sc[4] = { 1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768 };
        NEED(d->fs);
        r = __builtin_convertvector(V->vf[d->fs].vi, v4f) * bcast(sc[d->scale]);
        break;
    }
    case U_FTOI: {
        static const float sc[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
        __m128 f;
        __m128i t;
        NEED(d->fs);
        /* cvttps2dq gives 0x80000000 out of range (and for NaN): flip it to
         * 0x7FFFFFFF where the value is >= 2^31, saturating like the VU */
        f = _mm_mul_ps((__m128)V->vf[d->fs].v, _mm_set1_ps(sc[d->scale]));
        t = _mm_cvttps_epi32(f);
        t = _mm_xor_si128(t, _mm_castps_si128(_mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f))));
        r = (v4f)t;
        break;
    }
    case U_ABS:
        NEED(d->fs);
        r = (v4f)(V->vf[d->fs].vi & (v4i){ 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF });
        break;
    case U_OPMULA: case U_OPMSUB: {
        Vec s = V->vf[d->fs], t = V->vf[d->ft];
        v4f x = { s.f[1], s.f[2], s.f[0], 0 }, y = { t.f[2], t.f[0], t.f[1], 0 };
        NEED(d->fs);
        NEED(d->ft);
        r = d->uop == U_OPMULA ? x * y : clampv(V->acc.v - x * y);
        upp->valid = 1;
        upp->to_acc = d->uop == U_OPMULA;
        upp->reg = d->fd;
        upp->dest = 0xE;
        upp->setmac = d->setmac;
        upp->v = r;
        return;
    }
    default:
        NEED(d->fs);
        a = V->vf[d->fs].v;
        switch (d->opk) {
        case OPK_REG: NEED(d->ft); b = V->vf[d->ft].v; break;
        case OPK_BC: NEED(d->ft); b = bcast(V->vf[d->ft].f[d->bc]); break;
        case OPK_Q: b = bcast(d->st ? (d->qv ? V->q_pending : V->q) : q_now(V)); break;
        default: b = bcast(V->i); break;
        }
        switch (d->uop) {
        case U_ADD: r = a + b; goto sum;
        case U_SUB: r = a - b; goto sum;
        case U_MUL: r = a * b; goto sum;
        case U_MADD: r = V->acc.v + a * b; goto sum;
        case U_MSUB: r = V->acc.v - a * b;
        sum:
            /* ACC may hold an infinity: whatever is made from it is clamped
             * on its way to a register, which gives what clamping at every
             * step gives (an overflow stays one) */
            if (!d->to_acc)
                r = clampv(r);
            break;
        case U_MAX: r = (v4f)_mm_max_ps((__m128)a, (__m128)b); break;
        default: r = (v4f)_mm_min_ps((__m128)a, (__m128)b); break;
        }
        break;
    }
    upp->valid = 1;
    upp->to_acc = d->to_acc;
    upp->reg = d->fd;
    upp->dest = d->dest;
    upp->setmac = d->setmac;
    upp->v = r;
}

static inline __attribute__((always_inline)) void upper_commit(VuState *const V, UpRes *upp)
{
    if (!upp->valid)
        return;
    upp->valid = 0;
    if (upp->to_acc) {
        store_masked(&V->acc, upp->v, upp->dest);
    } else if (upp->reg) {
        store_masked(&V->vf[upp->reg], upp->v, upp->dest);
        if (!upp->st)
            V->vf_ready[upp->reg] = V->cycle + 4;
    }
    if (upp->setmac && (upp->st || uses_mac))
        mac_push(V, upp->st, mac_flags(upp->v, upp->dest));
}

/* ------------------------------------------------------------------ */
/* lower execution                                                      */

static int branch_pending, branch_target;

static inline __attribute__((always_inline)) void set_vi_(VuState *const V, int r, uint32_t v)
{
    if (r)
        V->vi[r] = (uint16_t)v;
}

static inline __attribute__((always_inline)) void write_vf_(VuState *const V, const Dec *d, int r, unsigned dest, v4f v)
{
    if (!r)
        return;
    store_masked(&V->vf[r], v, dest);
    if (!d->st)
        V->vf_ready[r] = V->cycle + 4;
}

#define write_vf(...) write_vf_(V, d, __VA_ARGS__)
#define set_vi(...) set_vi_(V, __VA_ARGS__)

static inline float vfin(float f)
{
    return f > FLT_MAX ? FLT_MAX : f < -FLT_MAX ? -FLT_MAX : f != f ? FLT_MAX : f;
}

static inline __attribute__((always_inline)) void p_set_(VuState *const V, int st, float v, int lat)
{
    if (st) {               /* (waits for the one before, which shows now) */
        V->p = V->p_pending;
        V->p_pending = vfin(v);
        return;
    }
    if (V->p_busy && AFTER(V->p_ready, V->cycle))
        V->cycle = V->p_ready;
    p_now(V);
    V->p_pending = vfin(v);
    V->p_ready = V->cycle + lat;
    V->p_busy = 1;
}

static inline __attribute__((always_inline)) void q_set_(VuState *const V, int st, float v, int lat)
{
    if (st) {               /* (waits for the one before, which shows now) */
        V->q = V->q_pending;
        V->q_pending = vfin(v);
        return;
    }
    if (V->q_busy && AFTER(V->q_ready, V->cycle))
        V->cycle = V->q_ready;
    q_now(V);
    V->q_pending = vfin(v);
    V->q_ready = V->cycle + lat;
    V->q_busy = 1;
}

#define q_set(...) q_set_(V, d->st, __VA_ARGS__)
#define p_set(...) p_set_(V, d->st, __VA_ARGS__)
#define CLIP_SEEN (d->st ? V->clip_val[d->cv] : clip_now(V->cycle))
#define MAC_SEEN (d->st ? V->mac_val[d->mv] : mac_now(V->cycle))
#define take_branch(t) (*bpend = 1, *btgt = (t))

static inline __attribute__((always_inline)) void store_fields(Vec *m, const Vec *s, unsigned dest)
{
    store_masked(m, s->v, dest);
}

/* differential check (XENO_PC_VU1_CHECK): kicks are recorded, not sent */
#define KCAP_MAX 64
static int kcap_on, kcap_n;
static struct { uint32_t addr; uint8_t mem[0x4000]; } *kcap;

static int vu1_timing(void)
{
    static int v = -1;

    if (__builtin_expect(v < 0, 0))
        v = getenv("XENO_PC_GSSTAT") != NULL;
    return v;
}

static void xgkick(uint32_t addr)
{
    if (kcap_on) {
        if (kcap_n < KCAP_MAX) {
            kcap[kcap_n].addr = addr;
            memcpy(kcap[kcap_n].mem, vu1_mem, sizeof(vu1_mem));
        }
        kcap_n++;
        return;
    }

    pc_stat_xgkick++;
    if (vu1_timing()) {
        unsigned long long t0 = __builtin_ia32_rdtsc();

        gif_xgkick(vu1_mem, addr);
        pc_tsc_kick += __builtin_ia32_rdtsc() - t0;
        return;
    }
    gif_xgkick(vu1_mem, addr);
}

static inline __attribute__((always_inline)) void exec_lower(VuState *const V, const Dec *d, uint32_t pc, int *bpend, int *btgt)
{
    int it = d->it, is = d->is;
    Vec *s;

    switch (d->lop) {
    case L_NOP: return;
    case L_LQ: write_vf(it, d->ldest, mem_qw(V->vi[is] + d->imm)->v); return;
    case L_SQ: NEED(is); store_fields(mem_qw(V->vi[it] + d->imm), &V->vf[is], d->ldest); return;
    case L_ILW: case L_ILWR: {
        Vec *m = mem_qw(V->vi[is] + (d->lop == L_ILW ? d->imm : 0));
        int k;
        for (k = 0; k < 4; k++)
            if (d->ldest & (8 >> k)) { set_vi(it, m->u[k] & 0xFFFF); break; }
        return;
    }
    case L_ISW: case L_ISWR: {
        Vec *m = mem_qw(V->vi[is] + (d->lop == L_ISW ? d->imm : 0));
        int k;
        for (k = 0; k < 4; k++)
            if (d->ldest & (8 >> k)) m->u[k] = V->vi[it];
        return;
    }
    case L_IADDIU: set_vi(it, V->vi[is] + d->imm); return;
    case L_ISUBIU: set_vi(it, V->vi[is] - d->imm); return;
    case L_IADD: set_vi(d->id, V->vi[is] + V->vi[it]); return;
    case L_ISUB: set_vi(d->id, V->vi[is] - V->vi[it]); return;
    case L_IADDI: set_vi(it, V->vi[is] + d->imm); return;
    case L_IAND: set_vi(d->id, V->vi[is] & V->vi[it]); return;
    case L_IOR: set_vi(d->id, V->vi[is] | V->vi[it]); return;
    case L_FCEQ: set_vi(1, CLIP_SEEN == (uint32_t)d->imm); return;
    case L_FCSET: clip_push(V, d->st, (uint32_t)d->imm); return;
    case L_FCAND: set_vi(1, (CLIP_SEEN & (uint32_t)d->imm) != 0); return;
    case L_FCOR: set_vi(1, ((CLIP_SEEN | (uint32_t)d->imm) & 0xFFFFFF) == 0xFFFFFF); return;
    case L_FCGET: set_vi(it, CLIP_SEEN & 0xFFF); return;
    case L_FSEQ: set_vi(it, (status_of(MAC_SEEN) & 0xFFF) == (uint32_t)d->imm); return;
    case L_FSSET: vu.sticky = (uint32_t)d->imm & 0xFC0; vu.mac_or = 0; return;
    case L_FSAND: set_vi(it, status_of(MAC_SEEN) & (uint32_t)d->imm); return;
    case L_FSOR: set_vi(it, ((status_of(MAC_SEEN) | (uint32_t)d->imm) & 0xFFF) == 0xFFF); return;
    case L_FMEQ: set_vi(it, (MAC_SEEN & 0xFFFF) == V->vi[is]); return;
    case L_FMAND: set_vi(it, MAC_SEEN & V->vi[is]); return;
    case L_FMOR: set_vi(it, ((MAC_SEEN | V->vi[is]) & 0xFFFF) == 0xFFFF); return;
    case L_B: take_branch(d->imm); return;
    case L_BAL: take_branch(d->imm); set_vi(it, pc + 2); return;
    case L_JR: take_branch(V->vi[is] & 0x7FF); return;
    case L_JALR: take_branch(V->vi[is] & 0x7FF); set_vi(it, pc + 2); return;
    case L_IBEQ: if (V->vi[it] == V->vi[is]) take_branch(d->imm); return;
    case L_IBNE: if (V->vi[it] != V->vi[is]) take_branch(d->imm); return;
    case L_IBLTZ: if ((int16_t)V->vi[is] < 0) take_branch(d->imm); return;
    case L_IBGTZ: if ((int16_t)V->vi[is] > 0) take_branch(d->imm); return;
    case L_IBLEZ: if ((int16_t)V->vi[is] <= 0) take_branch(d->imm); return;
    case L_IBGEZ: if ((int16_t)V->vi[is] >= 0) take_branch(d->imm); return;
    case L_MOVE: NEED(is); write_vf(it, d->ldest, V->vf[is].v); return;
    case L_MR32: {
        v4f t;
        NEED(is);
        t = V->vf[is].v;
        write_vf(it, d->ldest, (v4f)_mm_shuffle_ps((__m128)t, (__m128)t, _MM_SHUFFLE(0, 3, 2, 1)));
        return;
    }
    case L_LQI: write_vf(it, d->ldest, mem_qw(V->vi[is])->v); set_vi(is, V->vi[is] + 1); return;
    case L_SQI: NEED(is); store_fields(mem_qw(V->vi[it]), &V->vf[is], d->ldest); set_vi(it, V->vi[it] + 1); return;
    case L_LQD: set_vi(is, V->vi[is] - 1); write_vf(it, d->ldest, mem_qw(V->vi[is])->v); return;
    case L_SQD: NEED(is); set_vi(it, V->vi[it] - 1); store_fields(mem_qw(V->vi[it]), &V->vf[is], d->ldest); return;
    case L_DIV: {
        float a, b;
        NEED(is); NEED(it);
        a = V->vf[is].f[d->fsf]; b = V->vf[it].f[d->ftf];
        q_set(b != 0.0f ? a / b : ((a < 0) != (signbit(b) != 0) ? -FLT_MAX : FLT_MAX), 7);
        return;
    }
    case L_SQRT: NEED(it); q_set(sqrtf(fabsf(V->vf[it].f[d->ftf])), 7); return;
    case L_RSQRT: {
        float a, b;
        NEED(is); NEED(it);
        a = V->vf[is].f[d->fsf]; b = sqrtf(fabsf(V->vf[it].f[d->ftf]));
        q_set(b != 0.0f ? a / b : (a < 0 ? -FLT_MAX : FLT_MAX), 13);
        return;
    }
    case L_WAITQ: if (d->st) return; if (V->q_busy && AFTER(V->q_ready, V->cycle)) V->cycle = V->q_ready; q_now(V); return;
    case L_MTIR: NEED(is); set_vi(it, V->vf[is].u[d->fsf] & 0xFFFF); return;
    case L_MFIR: {
        int32_t v = (int16_t)V->vi[is];
        write_vf(it, d->ldest, (v4f)(v4i){ v, v, v, v });
        return;
    }
    case L_RNEXT: case L_RGET: {
        uint32_t r;
        memcpy(&r, &V->r, 4);
        if (d->lop == L_RNEXT) {
            int x = (r >> 4) & 1, y = (r >> 22) & 1;
            r = (((r << 1) | (x ^ y)) & 0x7FFFFF) | 0x3F800000;
            memcpy(&V->r, &r, 4);
        }
        write_vf(it, d->ldest, (v4f)(v4i){ (int)r, (int)r, (int)r, (int)r });
        return;
    }
    case L_RINIT: {
        uint32_t r = (V->vf[is].u[d->fsf] & 0x7FFFFF) | 0x3F800000;
        memcpy(&V->r, &r, 4);
        return;
    }
    case L_RXOR: {
        uint32_t r;
        memcpy(&r, &V->r, 4);
        r = ((r ^ V->vf[is].u[d->fsf]) & 0x7FFFFF) | 0x3F800000;
        memcpy(&V->r, &r, 4);
        return;
    }
    case L_MFP: write_vf(it, d->ldest, bcast(d->st ? (d->pv ? V->p_pending : V->p) : p_now(V))); return;
    case L_XTOP: set_vi(it, vu1_top); return;
    case L_XITOP: set_vi(it, vu1_itop); return;
    case L_XGKICK: xgkick(V->vi[is]); return;
    case L_WAITP: if (d->st) return; if (V->p_busy && AFTER(V->p_ready, V->cycle)) V->cycle = V->p_ready; p_now(V); return;
    default: break;
    }
    /* EFU */
    NEED(is);
    s = &V->vf[is];
    {
        float x = s->f[0], y = s->f[1], z = s->f[2], f = s->f[d->fsf];
        float sq = x * x + y * y + z * z;

        switch (d->lop) {
        case L_ESADD: p_set(sq, 10); break;
        case L_ERSADD: p_set(sq ? 1.0f / sq : FLT_MAX, 17); break;
        case L_ELENG: p_set(sqrtf(sq), 17); break;
        case L_ERLENG: p_set(sq ? 1.0f / sqrtf(sq) : FLT_MAX, 23); break;
        case L_EATANXY: p_set(atan2f(y, x), 53); break;
        case L_EATANXZ: p_set(atan2f(z, x), 53); break;
        case L_ESUM: p_set(x + y + z + s->f[3], 11); break;
        case L_ESQRT: p_set(sqrtf(fabsf(f)), 11); break;
        case L_ERSQRT: { float r = sqrtf(fabsf(f)); p_set(r ? 1.0f / r : FLT_MAX, 17); break; }
        case L_ERCPR: p_set(f ? 1.0f / f : FLT_MAX, 11); break;
        case L_ESIN: p_set(sinf(f), 28); break;
        case L_EATAN: p_set(atanf(f), 53); break;
        case L_EEXP: p_set(expf(-f), 43); break;
        default: break;
        }
    }
}

/* One instruction pair: the interpreter loop body and the translated code
 * (vu1_aot.inc) share it, so both have exactly the same semantics; in the
 * translated code d is a compile-time constant and the switches fold away. */
static inline __attribute__((always_inline)) void pair_body(VuState *const V, const Dec *d, uint32_t pc, int *bpend, int *btgt)
{
    UpRes u;

    if (d->uop != U_NOP) {
        exec_upper(V, d, &u);
        if (d->ibit) {
            upper_commit(V, &u);
            V->i = d->loi;
        } else {
            if (d->lop != L_NOP)
                exec_lower(V, d, pc, bpend, btgt);
            upper_commit(V, &u);
        }
    } else if (d->ibit) {
        V->i = d->loi;
    } else if (d->lop != L_NOP) {
        exec_lower(V, d, pc, bpend, btgt);
    }
}

#define VU1_GUARD (50L * 1000 * 1000)
void pc_vif_dump(const char *why);


/* Runs from vu.pc until the program ends (E bit + delay slot). */
static void vu1_interp(int end_after, long guard, uint32_t entry)
{
    int bpend = branch_pending, btgt = branch_target;

    for (;;) {
        const Dec *d = decode(vu.pc);
        int take = bpend, target = btgt;

        bpend = 0;
        pair_body(&vu, d, vu.pc, &bpend, &btgt);
        vu.vi[0] = 0;
        vu.cycle++;
        guard++;
        if (end_after == 0)
            break;
        if (end_after > 0)
            end_after--;
        if (d->ebit)
            end_after = 0;
        vu.pc = take ? (uint32_t)target : (vu.pc + 1) & 0x7FF;
        if (guard > VU1_GUARD) {
            pc_log("VU1: program at %u ran away (pc %u), stopped", entry, vu.pc);
#ifndef VU1_GEN
            pc_vif_dump("VU1 program ran away");
#endif
            break;
        }
    }
    pc_stat_pairs += guard;
    pc_prog_pairs[entry] += guard;
    pc_prog_calls[entry]++;
}

#ifndef VU1_GEN
/* ---- ahead-of-time translated microcode (generated by vu1gen) ---- */
#define X16(X, k) X(k) X(k + 1) X(k + 2) X(k + 3) X(k + 4) X(k + 5) X(k + 6) X(k + 7) X(k + 8) X(k + 9) \
    X(k + 10) X(k + 11) X(k + 12) X(k + 13) X(k + 14) X(k + 15)

/* A program starts with nothing in flight (vu1_exec). L's flag histories
 * are kept newest first, so every index is a constant. */
static inline __attribute__((always_inline)) void vu_take(VuState *L)
{
#define X(k) L->vf[k].v = vu.vf[k].v;
    X16(X, 0) X16(X, 16)
#undef X
#define X(k) L->vi[k] = vu.vi[k];
    X16(X, 0)
#undef X
    L->vf[0].v = (v4f){ 0, 0, 0, 1 };
    L->vi[0] = 0;
    L->acc.v = vu.acc.v;
    L->i = vu.i;
    L->r = vu.r;
    L->q = L->q_pending = vu.q;
    L->p = L->p_pending = vu.p;
    L->clip_val[0] = L->clip_val[1] = L->clip_val[2] = L->clip_val[3] = L->clip_val[4] = vu.clip_base;
    L->mac_val[0] = L->mac_val[1] = L->mac_val[2] = L->mac_val[3] = L->mac_val[4] = vu.mac_base;
}

static inline __attribute__((always_inline)) void vu_give(const VuState *L)
{
#define X(k) vu.vf[k].v = L->vf[k].v;
    X16(X, 0) X16(X, 16)
#undef X
#define X(k) vu.vi[k] = L->vi[k];
    X16(X, 0)
#undef X
    vu.acc.v = L->acc.v;
    vu.i = L->i;
    vu.r = L->r;
    vu.q = vu.q_pending = L->q_pending;
    vu.p = vu.p_pending = L->p_pending;
    vu.clip_base = L->clip_val[0];
    if (uses_mac)
        vu.mac_base = L->mac_val[0];
}

/* The interpreter takes over in the middle of a program: vu_give has been
 * done; this puts back what is still in flight. */
static __attribute__((noinline)) void vu_give_rest(const Tim *w, float q, float p, const uint32_t *clip, const uint32_t *mac)
{
    int k, n;

    for (k = 1; k < 32; k++)
        vu.vf_ready[k] = vu.cycle + w->vf[k];
    if (w->q)
        vu.q = q, vu.q_busy = 1, vu.q_ready = vu.cycle + w->q;
    if (w->p)
        vu.p = p, vu.p_busy = 1, vu.p_ready = vu.cycle + w->p;
    for (n = 0; n < 4 && w->clip[n]; n++)
        ;
    vu.clip_base = clip[n];
    for (k = n - 1; k >= 0; k--) {
        vu.clip_val[vu.clip_n & (HIST - 1)] = clip[k];
        vu.clip_at[vu.clip_n++ & (HIST - 1)] = vu.cycle + w->clip[k];
    }
    if (!uses_mac)
        return;
    for (n = 0; n < 4 && w->mac[n]; n++)
        ;
    vu.mac_base = mac[n];
    for (k = n - 1; k >= 0; k--) {
        vu.mac_val[vu.mac_n & (HIST - 1)] = mac[k];
        vu.mac_at[vu.mac_n++ & (HIST - 1)] = vu.cycle + w->mac[k];
    }
}

/* gcc needs more than 11 GB to keep a local copy in registers through the
 * longest programs: there the copy stays in memory. */
#ifdef __clang__
#define VU_COPY VuState L
#else
static VuState vu_copy;
#define VU_COPY
#define L vu_copy
#endif
#include "vu1_aot.inc"
#undef L

static int8_t code_owner[2048];             /* AOT image owning each address, -1 none */
static uint32_t blob_owned[AOT_NBLOBS];
static int aot_disabled = -1;

/* An MPG of n pairs at `at` from host address src: if it is a piece of one of
 * the translated images, those addresses now hold that image's code. */
/* Rebuilds the translated programs' images from their packets (no microcode
 * bytes are compiled in); a program whose image does not match its hash is
 * never owned, so it runs in the interpreter. */
static void aot_build_images(void)
{
    static int built;
    int b;

    if (built)
        return;
    built = 1;
    for (b = 0; b < AOT_NBLOBS; b++) {
        const uint32_t *w = (const uint32_t *)aot_blobs[b].packet, *m = aot_mpg[b];
        uint8_t *img = (uint8_t *)aot_blobs[b].img;
        unsigned long long h = 0xcbf29ce484222325ull;
        uint32_t k;

        for (; m[0] != 0xffffffffu; m += 3)
            if (m[1] + m[2] <= aot_blobs[b].n && (m[0] + m[2] * 2) * 4 <= aot_blobs[b].packet_bytes)
                memcpy(img + m[1] * 8, w + m[0], m[2] * 8);
        for (k = 0; k < aot_blobs[b].n * 8; k++)
            h = (h ^ img[k]) * 0x100000001b3ull;
        if (h != aot_img_fnv[b]) {
            pc_log("VU1 AOT: %s image does not match its hash; it runs interpreted", aot_blobs[b].name);
            memset(img, 0xff, aot_blobs[b].n * 8);
        }
    }
}

static void aot_note_mpg(uint32_t at, uint32_t n, const void *src)
{
    int b, owner = -1;
    uint32_t k;

    aot_build_images();

    for (b = 0; b < AOT_NBLOBS; b++) {
        const uint8_t *pk = aot_blobs[b].packet;

        if ((const uint8_t *)src >= pk && (const uint8_t *)src < pk + aot_blobs[b].packet_bytes &&
            at + n <= aot_blobs[b].n && memcmp(vu1_code + at * 8, &aot_blobs[b].img[at], n * 8) == 0) {
            owner = b;
            break;
        }
    }
    for (k = at; k < at + n; k++) {
        int a = k & 2047;

        if (code_owner[a] >= 0)
            blob_owned[code_owner[a]]--;
        code_owner[a] = (int8_t)owner;
        if (owner >= 0)
            blob_owned[owner]++;
    }
}
#endif

#ifndef VU1_GEN
/* Runs the program translated and interpreted from the same state and
 * compares registers, VU1 memory and the kicked GIF packets. */
static int aot_check = -1;

static void state_norm(VuState *s)
{
    /* as at the end of a program: everything in flight has landed, and the
     * clock means nothing */
    if (s->q_busy) s->q = s->q_pending;
    if (s->p_busy) s->p = s->p_pending;
    if (s->clip_n) s->clip_base = s->clip_val[(s->clip_n - 1) & (HIST - 1)];
    if (s->mac_n) s->mac_base = s->mac_val[(s->mac_n - 1) & (HIST - 1)];
    s->q_busy = s->p_busy = 0;
    s->q_pending = s->p_pending = 0;
    s->q_ready = s->p_ready = s->cycle = 0;
    s->clip_n = s->mac_n = s->mac_or = 0;
    memset(s->vf_ready, 0, sizeof(s->vf_ready));
    memset(s->mac_at, 0, sizeof(s->mac_at));
    memset(s->mac_val, 0, sizeof(s->mac_val));
    memset(s->clip_at, 0, sizeof(s->clip_at));
    memset(s->clip_val, 0, sizeof(s->clip_val));
}

/* One program. Only a jump to a place no entry was found for (vu1gen,
 * find_entries) leaves the translated code; the interpreter finishes it. */
static int aot_run(int b, uint32_t pc)
{
    long guard = 0;
    int end_after = -1;
    static int told;

    if (pc < aot_blobs[b].n && aot_entry[b][pc]) {
        if (aot_blobs[b].fn(pc, &end_after, &guard)) {
            pc_stat_pairs += guard;
            pc_prog_pairs[pc] += guard;
            pc_prog_calls[pc]++;
            return 1;
        }
        if (told++ < 5)
            pc_log("VU1 AOT: %s, program at %u left the translated code for %u", aot_blobs[b].name, pc, vu.pc);
    } else if (told++ < 5) {
        pc_log("VU1 AOT: %s, program at %u starts at no known entry", aot_blobs[b].name, pc);
    }
    vu1_interp(end_after, guard, pc);
    return 0;
}

static void aot_check_run(int b, uint32_t pc)
{
    static __typeof__(vu) pre, post;
    static uint8_t mem_pre[0x4000], mem_post[0x4000];
    static unsigned long mism, runs;
    static int kn_a;
    static __typeof__(*kcap) *ka;
    int k;

    if (!kcap) {
        kcap = malloc(sizeof(*kcap) * KCAP_MAX);
        ka = malloc(sizeof(*kcap) * KCAP_MAX);
    }
    pre = vu;
    memcpy(mem_pre, vu1_mem, sizeof(vu1_mem));
    /* translated */
    kcap_on = 1;
    kcap_n = 0;
    branch_pending = 0;
    aot_run(b, pc);
    post = vu;
    memcpy(mem_post, vu1_mem, sizeof(vu1_mem));
    kn_a = kcap_n;
    memcpy(ka, kcap, sizeof(*kcap) * (kn_a < KCAP_MAX ? kn_a : KCAP_MAX));
    /* interpreted, from the same state */
    vu = pre;
    memcpy(vu1_mem, mem_pre, sizeof(vu1_mem));
    kcap_n = 0;
    branch_pending = 0;
    vu1_interp(-1, 0, pc);
    kcap_on = 0;
    runs++;
    {
        const char *what = NULL;
        static __typeof__(vu) na, nb;

        /* the translated code skips MAC flag writes no instruction can see
         * (vu1gen): compare the flag every later read starts from, not the
         * history or the sticky bits (which no game microcode reads) */
        na = post;
        nb = vu;
        state_norm(&na);
        state_norm(&nb);
        if (memcmp(&na, &nb, sizeof(vu)) != 0)
            what = "registers/state";
        else if (memcmp(mem_post, vu1_mem, sizeof(vu1_mem)) != 0)
            what = "VU1 memory";
        else if (kn_a != kcap_n)
            what = "kick count";
        else
            for (k = 0; k < kcap_n && k < KCAP_MAX && !what; k++)
                if (ka[k].addr != kcap[k].addr || memcmp(ka[k].mem, kcap[k].mem, sizeof(vu1_mem)) != 0)
                    what = "kicked packet";
        if (what && mism++ < 20)
            pc_log("VU1 AOT check: %s differs (%s, entry %u)", what, aot_blobs[b].name, pc);
        if (runs % 20000 == 0)
            pc_log("VU1 AOT check: %lu programs compared, %lu mismatches", runs, mism);
    }
    /* carry on with the interpreter's result */
    for (k = 0; k < kcap_n && k < KCAP_MAX; k++)
        gif_xgkick(kcap[k].mem, kcap[k].addr);
}
#endif

static int mxcsr_set;

void vu1_exec(uint32_t pc)
{
    /* (every 16th program is timed, and counts for all of them) */
    unsigned long long t_start = pc_stat_vu1 & 15 ? 0 : __builtin_ia32_rdtsc();

    if (!mxcsr_set) {       /* the VU has no denormals: flush to zero, treat inputs as zero */
        _mm_setcsr(_mm_getcsr() | 0x8040);
        mxcsr_set = 1;
    }
    pc_stat_vu1++;
    pc &= 0x7FF;
    vu.pc = pc;
    branch_pending = 0;
#ifndef VU1_GEN
    if (aot_disabled < 0) {
        aot_disabled = getenv("XENO_PC_NO_VU1_AOT") != NULL;
        aot_check = getenv("XENO_PC_VU1_CHECK") != NULL;
    }
    {
        int b = code_owner[pc];

        if (!aot_disabled && b >= 0 && blob_owned[b] == aot_blobs[b].n && aot_check) {
            aot_check_run(b, pc);
            goto finished;
        }
        if (!aot_disabled && b >= 0 && blob_owned[b] == aot_blobs[b].n) {
            pc_stat_aot_calls++;
            if (!aot_run(b, pc))
                goto finished;
            goto landed;    /* nothing is in flight */
        } else {
            pc_stat_interp_calls++;
        }
    }
#endif
    vu1_interp(-1, 0, pc);
#ifndef VU1_GEN
finished:
#endif
    /* program end: pending results land; flag histories collapse to bases */
    vu.cycle += 64;
    q_now(&vu);
    p_now(&vu);
    if (vu.clip_n) {
        vu.clip_base = clip_latest();
        vu.clip_n = 0;
    }
    if (vu.mac_n) {
        vu.mac_base = vu.mac_val[(vu.mac_n - 1) & (HIST - 1)];
        vu.mac_n = 0;
    }
    /* every register is ready: the next program starts with no stall
     * pending (vu1gen relies on it), and old ready times can never look
     * "later" once the 32-bit cycle wraps */
    {
        int r;

        for (r = 0; r < 32; r++)
            vu.vf_ready[r] = vu.cycle;
    }
#ifndef VU1_GEN
landed:
#endif
    if (t_start)
        pc_tsc_vu1 += (__builtin_ia32_rdtsc() - t_start) * 16;
}

__attribute__((constructor)) static void vu1_core_init(void)
{
#ifndef VU1_GEN
    memset(code_owner, -1, sizeof(code_owner));
#endif
}

/* ------------------------------------------------------------------ */
/* VIF1                                                                 */

static struct {
    uint32_t cl, wl, mode, mask, row[4], col[4];
    uint32_t base, ofst, tops, itops, dbf;
    uint32_t mark;
    /* command being collected */
    uint32_t cmd, need, have;
    uint32_t buf[0x40000 + 8];
} vif;

void vif1_reset(void)
{
    memset(&vif, 0, sizeof(vif));
    vif.cl = vif.wl = 1;
}

/* One thread reads the VIF1 stream, another may run VU1 (pc_vuq): what the
 * stream asks of VU1, and everything that must reach the GIF in order with its
 * kicks, then goes through a queue. */
int pc_vuq;
enum { VQ_WRITE, VQ_RUN, VQ_CONT, VQ_MPG, VQ_GIF, VQ_RESET, VQ_CAPTURE, VQ_WRAP };
static Vec *vq_put(uint32_t op, uint32_t a, uint32_t n, uint32_t b);

static uint32_t next_pc;

static void vu_start(uint32_t pc, int cont, uint32_t top, uint32_t itop)
{
    vu1_top = top;
    vu1_itop = itop;
    vu1_exec(cont ? next_pc : pc);
    next_pc = (vu.pc + 1) & 0x7FF;      /* MSCNT resumes after the E-bit delay slot */
}

static void vif_start_vu(uint32_t pc, int cont)
{
    uint32_t top = vif.tops;

    vif.dbf ^= 1;
    vif.tops = vif.base + (vif.dbf ? vif.ofst : 0);
    if (pc_vuq) {
        extern unsigned int gs_sent;

        gs_sent++;
        vq_put(cont ? VQ_CONT : VQ_RUN, pc, 0, top | vif.itops << 16);
    } else {
        vu_start(pc, cont, top, vif.itops);
    }
}

/* n quadwords to VU1 data memory; lanes: the fields written (x = 8) */
static void vu_write(uint32_t addr, uint32_t n, unsigned lanes, const Vec *src)
{
    uint32_t i;

    addr &= 0x3FF;
    if (lanes == 15 && addr + n <= 0x400) {
        Vec *d = mem_qw(addr);

        for (i = 0; i < n; i++)
            d[i].v = src[i].v;
        return;
    }
    for (i = 0; i < n; i++)
        store_masked(mem_qw(addr + i), src[i].v, lanes);
}

/* an MPG: n instructions (at src in the game's memory) to code address at */
static void vu_load(uint32_t at, uint32_t n, const void *data, const void *src)
{
    uint32_t first = sizeof(vu1_code) - at;
    static int trace_mpg = -1;

    if (n * 8 <= first) {
        memcpy(vu1_code + at, data, n * 8);
    } else {
        memcpy(vu1_code + at, data, first);
        memcpy(vu1_code, (const uint8_t *)data + first, n * 8 - first);
    }
    vu1_code_changed(at / 8, n);
#ifndef VU1_GEN
    aot_note_mpg(at / 8, n, src);
#endif
    if (trace_mpg < 0)
        trace_mpg = getenv("XENO_PC_TRACE_MPG") != NULL;
    if (trace_mpg) {
        uint32_t h = 2166136261u, k;
        for (k = 0; k < n * 8; k++)
            h = (h ^ ((const uint8_t *)data)[k]) * 16777619u;
        pc_log("MPG at %u, %u instrs, src %p, fnv %08x", at / 8, n, src, h);
    }
}

static uint32_t unpack_words(uint32_t code)
{
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    uint32_t bits = (32 >> vl) * (vn + 1), n;
    /* CL/WL of 0 mean 256, as in do_unpack: with the raw 0 a CL=0 unpack
     * was sized 0 words, its data then parsed as VIF commands (runaway VU1
     * programs, XGKICKs without EOP, a NULL unpack at the real-combat load) */
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;

    if (num == 0)
        num = 256;
    if (vn == 3 && vl == 3)
        bits = 16;      /* V4-5 */
    if (wl <= cl)
        n = num;
    else
        n = cl * (num / wl) + (num % wl < cl ? num % wl : cl);
    return (n * bits + 31) / 32;
}

/* Unmasked, mode 0 unpacks (the common case): one tight loop per format. */
static int unpack_fast(uint32_t code, const uint32_t *data)
{
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    int usn = (code >> 14) & 1, flg = (code >> 15) & 1;
    uint32_t addr = (code & 0x3FF) + (flg ? vif.tops : 0);
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;
    uint32_t i, k, in_block = 0;
    const uint8_t *b = (const uint8_t *)data;

    if (((code >> 28) & 1) || vif.mode != 0 || wl > cl || (vn == 3 && vl == 3))
        return 0;
    if (num == 0)
        num = 256;
    /* skipping write: CL - WL quadwords are left out after every WL */
#define NEXT() (addr++, ++in_block == wl ? (in_block = 0, addr += cl - wl) : 0)
    switch ((vn << 2) | vl) {
    case 0xC:       /* V4-32 */
        for (i = 0; i < num; i++, b += 16, NEXT())
            memcpy(mem_qw(addr), b, 16);
        return 1;
    case 0x8:       /* V3-32: w keeps its value */
        for (i = 0; i < num; i++, b += 12, NEXT())
            memcpy(mem_qw(addr), b, 12);
        return 1;
    case 0x4:       /* V2-32: z = x, w = y */
        for (i = 0; i < num; i++, b += 8, NEXT()) {
            Vec *d = mem_qw(addr);
            memcpy(&d->u[0], b, 8);
            memcpy(&d->u[2], b, 8);
        }
        return 1;
    case 0x0:       /* S-32 */
        for (i = 0; i < num; i++, b += 4, NEXT()) {
            uint32_t v;
            memcpy(&v, b, 4);
            mem_qw(addr)->vi = (v4i){ (int)v, (int)v, (int)v, (int)v };
        }
        return 1;
    default:
        break;
    }
    /* 16- and 8-bit components */
    {
        uint32_t comps = vn + 1, w = 32 >> vl;

        if (w == 32)
            return 0;
        for (i = 0; i < num; i++, NEXT()) {
            uint32_t val[4];
            Vec *d = mem_qw(addr);

            for (k = 0; k < comps; k++) {
                if (w == 16) {
                    uint16_t h;
                    memcpy(&h, b, 2);
                    val[k] = usn ? h : (uint32_t)(int32_t)(int16_t)h;
                    b += 2;
                } else {
                    val[k] = usn ? *b : (uint32_t)(int32_t)(int8_t)*b;
                    b += 1;
                }
            }
            switch (vn) {
            case 0: d->u[0] = d->u[1] = d->u[2] = d->u[3] = val[0]; break;
            case 1: d->u[0] = d->u[2] = val[0]; d->u[1] = d->u[3] = val[1]; break;
            case 2: d->u[0] = val[0]; d->u[1] = val[1]; d->u[2] = val[2]; break;
            default: d->u[0] = val[0]; d->u[1] = val[1]; d->u[2] = val[2]; d->u[3] = val[3]; break;
            }
        }
    }
#undef NEXT
    return 1;
}

static inline __attribute__((always_inline)) void expand(Vec *o, const uint8_t *b, uint32_t n, int vn, int vl, int usn)
{
    const int bytes = (4 >> vl) * (vn + 1);
    const __m128i zero = _mm_setzero_si128();

    for (; n; n--, o++, b += bytes) {
        __m128i x;

        if (bytes == 16) {
            x = _mm_loadu_si128((const __m128i *)b);
        } else if (bytes == 12) {
            uint32_t z;

            memcpy(&z, b + 8, 4);
            x = _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)b), _mm_cvtsi32_si128((int)z));
        } else if (bytes == 8) {
            x = _mm_loadl_epi64((const __m128i *)b);
        } else {
            uint64_t v = 0;

            memcpy(&v, b, bytes);
            x = bytes > 4 ? _mm_cvtsi64_si128((long long)v) : _mm_cvtsi32_si128((int)v);
        }
        if (vl == 2)
            x = usn ? _mm_unpacklo_epi16(_mm_unpacklo_epi8(x, zero), zero) :
                _mm_srai_epi32(_mm_unpacklo_epi16(zero, _mm_unpacklo_epi8(zero, x)), 24);
        else if (vl == 1)
            x = usn ? _mm_unpacklo_epi16(x, zero) : _mm_srai_epi32(_mm_unpacklo_epi16(zero, x), 16);
        if (vn == 0)
            x = _mm_shuffle_epi32(x, 0);
        else if (vn == 1)
            x = _mm_unpacklo_epi64(x, x);
        _mm_storeu_si128((__m128i *)o, x);
    }
}

/* The unpacks of contiguous quadwords in mode 0, every mask the same for all
 * of them: into the queue, or through a buffer. */
static int unpack_even(uint32_t code, const uint32_t *data)
{
    static Vec buf[256];
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3, i;
    uint32_t addr = (code & 0x3FF) + ((code >> 15) & 1 ? vif.tops : 0), m = vif.mask & 0xFF;
    int masked = (code >> 28) & 1;
    unsigned lanes = vn == 2 && !masked ? 14 : 15;
    const uint8_t *b = (const uint8_t *)data;
    Vec *o;

    if (vif.mode != 0 || vif.cl != vif.wl || vl == 3 || (masked && vif.wl != 1 && (vif.mask != m * 0x01010101u || (m >> 1 & ~m & 0x55))))
        return 0;
    if (num == 0)
        num = 256;
    if (masked)
        for (i = 0; i < 4; i++)
            if ((m >> i * 2 & 3) == 3)
                lanes &= ~(8u >> i);
    o = pc_vuq ? vq_put(VQ_WRITE, addr, num, lanes) : buf;
    switch (vn << 3 | vl << 1 | ((code >> 14) & 1)) {
#define E(vn, vl) case vn << 3 | vl << 1: expand(o, b, num, vn, vl, 0); break; case vn << 3 | vl << 1 | 1: expand(o, b, num, vn, vl, 1); break;
    E(0, 0) E(0, 1) E(0, 2) E(1, 0) E(1, 1) E(1, 2) E(2, 0) E(2, 1) E(2, 2) E(3, 0) E(3, 1) E(3, 2)
#undef E
    }
    if (masked && (m | m >> 1) & 0x55) {        /* fields from ROW and COL */
        Vec keep, set;

        for (i = 0; i < 4; i++) {
            uint32_t k = m >> i * 2 & 3;

            /* (COL is the cycle's word: with CL = WL = 1 always cycle 0) */
            keep.u[i] = k ? 0 : ~0u;
            set.u[i] = k == 1 ? vif.row[i] : k == 2 ? vif.col[0] : 0;
        }
        for (i = 0; i < num; i++)
            o[i].vi = (o[i].vi & keep.vi) | set.vi;
    }
    if (!pc_vuq)
        vu_write(addr, num, lanes, buf);
    return 1;
}

static void do_unpack(uint32_t code, const uint32_t *data)
{
    if (!pc_vuq && unpack_fast(code, data))
        return;
    if (unpack_even(code, data))
        return;
    {
    uint32_t num = (code >> 16) & 0xFF, vn = (code >> 26) & 3, vl = (code >> 24) & 3;
    int masked = (code >> 28) & 1, usn = (code >> 14) & 1, flg = (code >> 15) & 1;
    uint32_t addr = (code & 0x3FF) + (flg ? vif.tops : 0);
    uint32_t cl = vif.cl ? vif.cl : 256, wl = vif.wl ? vif.wl : 256;
    uint32_t i, bitpos = 0, cycle = 0;
    const uint8_t *bytes = (const uint8_t *)data;

    if (num == 0)
        num = 256;
    for (i = 0; i < num; i++) {
        uint32_t val[4] = { 0, 0, 0, 0 }, k;
        int from_data = wl <= cl || cycle < cl;
        Vec out;
        unsigned lanes = 0;
        uint32_t qaddr;

        /* destination: skipping write advances by CL per WL block */
        if (wl <= cl)
            qaddr = addr + (i / wl) * cl + (i % wl);
        else
            qaddr = addr + i;
        if (from_data) {
            if (vn == 3 && vl == 3) {       /* V4-5: RGBA 5551 */
                uint16_t c = bytes[bitpos / 8] | bytes[bitpos / 8 + 1] << 8;
                val[0] = (c & 31) << 3;
                val[1] = ((c >> 5) & 31) << 3;
                val[2] = ((c >> 10) & 31) << 3;
                val[3] = (c >> 15) << 7;
                bitpos += 16;
            } else {
                uint32_t comps = vn + 1, w = 32 >> vl;

                for (k = 0; k < comps; k++) {
                    uint32_t raw;

                    if (w == 32) {
                        memcpy(&raw, bytes + bitpos / 8, 4);
                    } else if (w == 16) {
                        uint16_t h;
                        memcpy(&h, bytes + bitpos / 8, 2);
                        raw = usn ? h : (uint32_t)(int32_t)(int16_t)h;
                    } else {
                        uint8_t b = bytes[bitpos / 8];
                        raw = usn ? b : (uint32_t)(int32_t)(int8_t)b;
                    }
                    val[k] = raw;
                    bitpos += w;
                }
                if (vn == 0)
                    val[1] = val[2] = val[3] = val[0];
                else if (vn == 1) {
                    val[2] = val[0];
                    val[3] = val[1];
                }
            }
        }
        for (k = 0; k < 4; k++) {
            uint32_t m = masked ? (vif.mask >> ((cycle < 3 ? cycle : 3) * 8 + k * 2)) & 3 : 0;
            uint32_t v;

            if (!from_data && !masked)
                m = 1;      /* filling write without a mask writes the row */
            if (vn == 2 && k == 3 && from_data && !masked && !(vl == 3))
                continue;   /* V3: w keeps its value */
            switch (m) {
            case 0:
                v = val[k];
                if (vif.mode == 1)
                    v += vif.row[k];
                else if (vif.mode == 2) {
                    vif.row[k] += v;
                    v = vif.row[k];
                }
                break;
            case 1: v = vif.row[k]; break;
            case 2: v = vif.col[cycle < 3 ? cycle : 3]; break;
            default: continue;
            }
            out.u[k] = v;
            lanes |= 8 >> k;
        }
        if (pc_vuq) {
            *vq_put(VQ_WRITE, qaddr, 1, lanes) = out;
        } else {
            Vec *dst = mem_qw(qaddr);

            for (k = 0; k < 4; k++)
                if (lanes & 8 >> k)
                    dst->u[k] = out.u[k];
        }
        if (++cycle >= wl)
            cycle = 0;
    }
}
}

unsigned long long pc_tsc_vifcat[4];      /* unpack, direct, mpg, other */

static void vif_exec_inner(uint32_t code, const uint32_t *data);

/* last VIF1 commands, dumped once when a VU1 program or kick goes wrong */
static struct { uint32_t code, cl, wl, tops, d0, d1; const void *src; } vif_hist[64];
static unsigned vif_hist_n;

void pc_vif_dump(const char *why)
{
    static int dumps;
    unsigned k;

    if (dumps++ >= 2)
        return;
    pc_log("VIF1 history (%s), oldest first:", why);
    for (k = vif_hist_n > 64 ? vif_hist_n - 64 : 0; k < vif_hist_n; k++) {
        const typeof(vif_hist[0]) *h = &vif_hist[k & 63];

        pc_log("  #%u %08x cmd %02x num %u imm %u | cl %u wl %u tops %u | data %08x %08x @%p", k, h->code,
               (h->code >> 24) & 0x7f, (h->code >> 16) & 0xff, h->code & 0xffff, h->cl, h->wl, h->tops, h->d0, h->d1, h->src);
    }
}

static void vif_exec(uint32_t code, const uint32_t *data)
{
    uint32_t cmd = (code >> 24) & 0x7F;
    {
        typeof(vif_hist[0]) *h = &vif_hist[vif_hist_n++ & 63];

        h->code = code; h->cl = vif.cl; h->wl = vif.wl; h->tops = vif.tops;
        h->d0 = data ? data[0] : 0; h->d1 = data ? data[1] : 0; h->src = data;
    }
    /* reading the clock twice for each of some 40000 commands a frame took
     * longer than most of them: only when asked for */
    if (vu1_timing()) {
        int cat = cmd >= 0x60 ? 0 : (cmd == 0x50 || cmd == 0x51) ? 1 : cmd == 0x4A ? 2 : 3;
        unsigned long long t0 = __builtin_ia32_rdtsc();

        vif_exec_inner(code, data);
        pc_tsc_vifcat[cat] += __builtin_ia32_rdtsc() - t0;
        return;
    }
    vif_exec_inner(code, data);
}

static void vif_exec_inner(uint32_t code, const uint32_t *data)
{
    uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF;

    switch (cmd) {
    case 0x00: break;
    case 0x01: vif.cl = imm & 0xFF; vif.wl = (imm >> 8) & 0xFF; break;
    case 0x02: vif.ofst = imm & 0x3FF; vif.dbf = 0; vif.tops = vif.base; break;
    case 0x03: vif.base = imm & 0x3FF; break;
    case 0x04: vif.itops = imm & 0x3FF; break;
    case 0x05: vif.mode = imm & 3; break;
    case 0x06: break;   /* MSKPATH3 */
    case 0x07: vif.mark = imm; break;
    case 0x10: case 0x11: case 0x13: break;    /* FLUSHE/FLUSH/FLUSHA: VU1 already done */
    case 0x14: case 0x15: vif_start_vu(imm, 0); break;
    case 0x17: vif_start_vu(0, 1); break;
    case 0x20: vif.mask = data[0]; break;
    case 0x30: memcpy(vif.row, data, 16); break;
    case 0x31: memcpy(vif.col, data, 16); break;
    case 0x4A: {
        uint32_t n = num ? num : 256, at = (imm * 8) & 0x3FFF;

        if (pc_vuq) {
            Vec *p = vq_put(VQ_MPG, at, 1 + (n + 1) / 2, n);

            memcpy(p, &data, sizeof(data));
            memcpy(p + 1, data, n * 8);
        } else {
            vu_load(at, n, data, data);
        }
        break;
    }
    case 0x50: case 0x51:
        gif_transfer(2, data, imm ? imm : 65536);
        break;
    default:
        if (cmd >= 0x60)
            do_unpack(code, data);
        else {
#ifndef VU1_GEN
            extern void pc_dma_bad_vif(uint32_t);
            pc_dma_bad_vif(code);
            pc_vif_dump("impossible VIF command");
#endif
            if (pc_trace)
                pc_log("VIF1: unknown command 0x%08x", code);
        }
        break;
    }
}

static uint32_t vif_data_words(uint32_t code)
{
    uint32_t cmd = (code >> 24) & 0x7F, imm = code & 0xFFFF, num = (code >> 16) & 0xFF;

    switch (cmd) {
    case 0x20: return 1;
    case 0x30: case 0x31: return 4;
    case 0x4A: return (num ? num : 256) * 2;
    case 0x50: case 0x51: return (imm ? imm : 65536) * 4;
    default: return cmd >= 0x60 ? unpack_words(code) : 0;
    }
}

void vif1_transfer(const uint32_t *w, uint32_t count)
{
    uint32_t i = 0;

    while (i < count) {
        if (vif.need == 0) {
            vif.cmd = w[i++];
            vif.need = vif_data_words(vif.cmd);
            vif.have = 0;
            if (vif.need == 0) {
                vif_exec(vif.cmd, NULL);
                continue;
            }
            if (vif.need > 0x40000) {
                pc_log("VIF1: command 0x%08x wants %u words, dropped", vif.cmd, vif.need);
                vif.need = 0;
                continue;
            }
        }
        if (vif.have == 0 && count - i >= vif.need) {     /* whole command here: no copy */
            uint32_t n = vif.need;

            vif.need = 0;
            vif_exec(vif.cmd, w + i);
            i += n;
            continue;
        }
        {
            uint32_t take = count - i < vif.need - vif.have ? count - i : vif.need - vif.have;

            memcpy(vif.buf + vif.have, w + i, take * 4);
            vif.have += take;
            i += take;
            if (vif.have == vif.need) {
                vif.need = 0;
                vif_exec(vif.cmd, vif.buf);
            }
        }
    }
}

__attribute__((constructor)) static void vu1_init(void)
{
    vif1_reset();
    vu.vf[0].f[3] = 1.0f;
}

#ifdef VU1_GEN
static Vec *vq_put(uint32_t op, uint32_t a, uint32_t n, uint32_t b) { return NULL; }
#else
/* ------------------------------------------------------------------ */
/* VU1 on a thread of its own                                           */
/*                                                                      */
/* The queue is a ring of quadwords: a header {op, a, n, b} and n       */
/* quadwords of data, never split at the ring's end (VQ_WRAP fills it). */
/* The stream's data is copied, so a DMA transfer is over for the game   */
/* once it is read, as it is when the GIF thread lags behind.            */
#define VQ_SIZE (1u << 17)              /* 2 MB: some frames' worth */
static Vec *vq_ring;
static uint32_t vq_at, vq_r_seen;       /* device thread: written up to here (published: vq_w); vq_r as last read */
static volatile unsigned int vq_w __attribute__((aligned(64)));
static volatile unsigned int vq_r __attribute__((aligned(64)));
static volatile int vq_sleeping __attribute__((aligned(64)));
unsigned long long pc_tsc_vuidle __attribute__((aligned(64))), pc_tsc_vqfull __attribute__((aligned(64)));

static void vq_flush(void)
{
    if (vq_at == vq_w)
        return;
    __atomic_store_n(&vq_w, vq_at, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&vq_sleeping, __ATOMIC_SEQ_CST))
        pc_futex_wake(&vq_w);
}

/* room for an entry; the caller fills in the n quadwords before the next one */
static Vec *vq_put(uint32_t op, uint32_t a, uint32_t n, uint32_t b)
{
    uint32_t pos = vq_at % VQ_SIZE, pad = pos + n + 1 > VQ_SIZE ? VQ_SIZE - pos : 0;

    if (vq_at - vq_w >= 128)
        vq_flush();
    if (vq_at + pad + n + 1 - vq_r_seen > VQ_SIZE) {
        vq_r_seen = __atomic_load_n(&vq_r, __ATOMIC_ACQUIRE);
        if (vq_at + pad + n + 1 - vq_r_seen > VQ_SIZE) {
            unsigned long long t0 = __builtin_ia32_rdtsc();

            vq_flush();
            while (vq_at + pad + n + 1 - (vq_r_seen = __atomic_load_n(&vq_r, __ATOMIC_ACQUIRE)) > VQ_SIZE)
                __builtin_ia32_pause();
            pc_tsc_vqfull += __builtin_ia32_rdtsc() - t0;
        }
    }
    if (pad) {
        vq_ring[pos].u[0] = VQ_WRAP;
        vq_at += pad;
        pos = 0;
    }
    vq_ring[pos].vi = (v4i){ (int)op, (int)a, (int)n, (int)b };
    vq_at += n + 1;
    return &vq_ring[pos + 1];
}

/* the device thread's other work for the GIF, in order with the kicks */
void pc_vuq_gif(int path, const void *data, uint32_t count)
{
    while (count) {
        uint32_t n = count > 4096 ? 4096 : count;

        memcpy(vq_put(VQ_GIF, (uint32_t)path, n, 0), data, (size_t)n * 16);
        data = (const uint8_t *)data + (size_t)n * 16;
        count -= n;
    }
}
void pc_vuq_reset(void) { vq_put(VQ_RESET, 0, 0, 0); vq_flush(); }
void pc_vuq_capture(uint64_t pmode, uint64_t dispfb, uint64_t display)
{
    Vec *p = vq_put(VQ_CAPTURE, 0, 2, 0);

    memcpy(&p[0].u[0], &pmode, 8);
    memcpy(&p[0].u[2], &dispfb, 8);
    memcpy(&p[1].u[0], &display, 8);
    vq_flush();
}
void pc_vuq_flush(void) { vq_flush(); }

/* Returns when VU1 has done everything and its kicks are with the GIF: until
 * the next entry the device thread may use the GIF's side itself. */
void pc_vuq_drain(void)
{
    vq_flush();
    while (__atomic_load_n(&vq_r, __ATOMIC_ACQUIRE) != vq_w)
        __builtin_ia32_pause();
}

/* back to one thread (GIF recordings are made that way) */
void pc_vuq_off(void)
{
    if (!pc_vuq)
        return;
    pc_vuq_drain();
    pc_vuq = 0;
    mxcsr_set = 0;
}

static void *vu_thread_main(void *arg)
{
    uint32_t r = 0, w;
    unsigned idle = 0;
    unsigned long long t0 = 0;

    (void)arg;
#ifdef XENO_PS4
    thread_role(THREAD_WORKER, 0);      /* (the GL renderer has no other workers) */
#endif
    for (;;) {
        w = __atomic_load_n(&vq_w, __ATOMIC_ACQUIRE);
        if (r == w) {
            if (!idle)
                t0 = __builtin_ia32_rdtsc();
            if (++idle < 3000) {
                __builtin_ia32_pause();
            } else {
                __atomic_store_n(&vq_sleeping, 1, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&vq_w, __ATOMIC_SEQ_CST) == w)
                    pc_futex_wait(&vq_w, w);
                __atomic_store_n(&vq_sleeping, 0, __ATOMIC_SEQ_CST);
                idle = 1;
            }
            continue;
        }
        if (idle) {
            pc_tsc_vuidle += __builtin_ia32_rdtsc() - t0;
            idle = 0;
        }
        while (r != w) {
            const Vec *h = &vq_ring[r % VQ_SIZE];
            uint32_t a = h->u[1], n = h->u[2], b = h->u[3];

            switch (h->u[0]) {
            case VQ_WRITE: vu_write(a, n, b, h + 1); break;
            case VQ_RUN: vu_start(a, 0, b & 0xFFFF, b >> 16); break;
            case VQ_CONT: vu_start(0, 1, b & 0xFFFF, b >> 16); break;
            case VQ_MPG: {
                const void *src;

                memcpy(&src, h + 1, sizeof(src));
                vu_load(a, b, h + 2, src);
                break;
            }
            case VQ_GIF: gif_send((int)a, h + 1, n); break;
            case VQ_RESET: gif_send_reset(); break;
            case VQ_CAPTURE: {
                uint64_t v[3];

                memcpy(v, h + 1, sizeof(v));
                gs_send_capture(v[0], v[1], v[2]);
                break;
            }
            default: n = VQ_SIZE - r % VQ_SIZE - 1; break;      /* VQ_WRAP */
            }
            r += n + 1;
            if (r == w && __atomic_load_n(&vq_w, __ATOMIC_ACQUIRE) == w)
                gs_send_kicks();        /* nothing more to bundle; before "done" (pc_vuq_drain) */
            __atomic_store_n(&vq_r, r, __ATOMIC_RELEASE);
        }
    }
    return NULL;
}

/* pc_gs.c, once its GIF thread runs. On the PC only when asked for: there one
 * core has always been enough. */
void pc_vuq_start(void)
{
    const char *e = getenv("XENO_PC_VU_THREAD");
    pthread_t t;
#ifdef XENO_PS4
    int on = 1;
#else
    int on = 0;
#endif

    if (e && *e)
        on = *e != '0';
    if (!on || getenv("XENO_PC_GIF_RECORD"))
        return;
    vq_ring = aligned_alloc(64, sizeof(Vec) * VQ_SIZE);
    if (vq_ring && pthread_create(&t, NULL, vu_thread_main, NULL) == 0) {
        pthread_detach(t);
        pc_vuq = 1;
    }
}
#endif

#ifdef VU1_GEN
/* ------------------------------------------------------------------ */
/* vu1gen: writes vu1_aot.inc, the game's VU1 microprograms as C.       */
/*                                                                      */
/* Each microcode packet (a VIF stream of MPG chunks, linked from the  */
/* retail data) is replayed into an image of VU1 code memory; every    */
/* pair is decoded with the interpreter's own decoder and emitted as   */
/* pair_body() with a constant Dec, plus the same per-pair sequencing  */
/* as vu1_interp (delay slots, E bit, guard). Jumps inside the image   */
/* are direct gotos; anything that leaves it returns to the            */
/* interpreter, which continues from vu.pc.                            */

#define BLOBS(X) X(NewVu1AddEnv) X(NewVu1Add) X(NewVu1Drop) X(NewVu1Env) X(NewVu1) X(NewVu1Pro) X(NewVu1TexEnv)
#define DECL(n) extern unsigned char PacketData##n##MicroCode[], PacketSize##n##MicroCode[];
BLOBS(DECL)

static void emit_dec(const Dec *d)
{
    printf("{ .uop = %u, .opk = %u, .bc = %u, .dest = %u, .fd = %u, .fs = %u, .ft = %u, .to_acc = %u, "
           ".setmac = %u, .scale = %u, .lop = %u, .ldest = %u, .it = %u, .is = %u, .id = %u, .fsf = %u, "
           ".ftf = %u, .ibit = %u, .ebit = %u, .st = %u, .qv = %u, .pv = %u, .cv = %u, .mv = %u, .imm = %d, .loi = %a }",
           d->uop, d->opk, d->bc, d->dest, d->fd, d->fs, d->ft, d->to_acc, d->setmac, d->scale, d->lop,
           d->ldest, d->it, d->is, d->id, d->fsf, d->ftf, d->ibit, d->ebit, d->st, d->qv, d->pv, d->cv, d->mv, (int)d->imm, (double)d->loi);
}

static int is_branch(const Dec *d)
{
    return !d->ibit && d->lop >= L_B && d->lop <= L_IBGEZ;
}

/* ---- static analysis of an image (pairs 0..n-1 of vu1_code) ----
 *
 * Successors of a pair as the translated code runs them. EXIT: the program
 * ends or the interpreter takes over; IND: JR/JALR, which may land on any
 * pair (the targets come from VU memory). A delay slot also falls through
 * to the next pair, as it does when reached by a jump instead of its
 * branch. */
enum { S_EXIT = -1, S_IND = -2 };

static int succs(uint32_t p, uint32_t n, int *s)
{
    const Dec *d = decode(p);
    int k = 0;

    if (d->ebit) {
        s[k++] = S_EXIT;
        return k;
    }
    if (p > 0 && is_branch(decode(p - 1))) {
        const Dec *b = decode(p - 1);

        if (b->lop == L_JR || b->lop == L_JALR)
            s[k++] = S_IND;
        else
            s[k++] = (uint32_t)b->imm < n ? b->imm : S_EXIT;
    }
    s[k++] = p + 1 < n ? (int)(p + 1) : S_EXIT;
    return k;
}

/* Where translated code can be entered: branch targets, return addresses
 * (after a BAL, or a constant loaded for a JR), the pair after a program's
 * end (MSCNT) and the start of the image (the table of programs MSCAL
 * uses). The pairs between two entries are one block to the compiler, which
 * keeps registers and drops the cycle counts and ready times nothing reads;
 * with an entry at every pair it could not optimize across pairs at all.
 * Anything else that is jumped to runs in the interpreter up to the next
 * entry (aot_run). */
#define ENTRY_TABLE 64
static uint8_t entry[2048];

static void find_entries(uint32_t n)
{
    uint32_t p;

    memset(entry, 0, sizeof(entry));
    for (p = 0; p < n; p++) {
        const Dec *d = decode(p);

        if (p < ENTRY_TABLE)
            entry[p] = 1;
        if (is_branch(d)) {
            if (d->lop != L_JR && d->lop != L_JALR && (uint32_t)d->imm < n)
                entry[d->imm] = 1;
            if ((d->lop == L_BAL || d->lop == L_JALR) && p + 2 < n)
                entry[p + 2] = 1;
        }
        /* nothing runs on past a jump that is always taken: what follows its
         * delay slot is a program's start, or a jump's target */
        if (!d->ibit && (d->lop == L_B || d->lop == L_JR) && p + 2 < n)
            entry[p + 2] = 1;
        if (d->ebit && p + 2 < n)
            entry[p + 2] = 1;
        /* a constant that may be an address: the game's programs load return
         * addresses for JR that way */
        if (!d->ibit && d->lop == L_IADDIU && !d->is && (uint32_t)d->imm < n)
            entry[d->imm] = 1;
    }
}

static int writes_mac(const Dec *d) { return d->uop != U_NOP && d->setmac; }

static int reads_mac(const Dec *d)
{
    return !d->ibit && ((d->lop >= L_FSEQ && d->lop <= L_FSOR && d->lop != L_FSSET) ||
                        (d->lop >= L_FMEQ && d->lop <= L_FMOR));
}

/* a status read that sees the sticky bits (accumulated from every MAC
 * write since FSSET): with one anywhere, no MAC write may be skipped */
static int reads_sticky(const Dec *d)
{
    return !d->ibit && (d->lop == L_FSEQ || d->lop == L_FSOR || (d->lop == L_FSAND && (d->imm & 0xFC0)));
}

/* Can the MAC flag written by pair p ever be read? A read sees the newest
 * write that is visible (4 cycles old), so a write is dead once some later
 * write is at least 4 pairs (so at least 4 cycles) before every read it
 * could reach. Ends and indirect jumps count as reads (the next program,
 * or code that cannot be followed, may look). State: pairs since the first
 * later write, 4 = none yet. */
static int mac_live(uint32_t p, uint32_t n)
{
    static uint8_t seen[2048][5];
    static struct { int q, d; } st[2048 * 5];
    int sp = 0, s[2], k, ns;

    memset(seen, 0, sizeof(seen));
    ns = succs(p, n, s);
    for (k = 0; k < ns; k++) {
        if (s[k] < 0)
            return 1;
        st[sp].q = s[k];
        st[sp++].d = 4;
        seen[s[k]][4] = 1;
    }
    while (sp > 0) {
        int q = st[--sp].q, dd = st[sp].d;
        const Dec *d = decode(q);

        if (reads_mac(d))
            return 1;           /* dd < 4 here: not shadowed yet */
        if (dd == 4 && writes_mac(d))
            dd = 0;
        if (dd < 4 && ++dd >= 4)
            continue;           /* shadowed on this path */
        ns = succs(q, n, s);
        for (k = 0; k < ns; k++) {
            if (s[k] < 0)
                return 1;
            if (!seen[s[k]][dd]) {
                seen[s[k]][dd] = 1;
                st[sp].q = s[k];
                st[sp++].d = dd;
            }
        }
    }
    return 0;
}

/* ---- timing worked out in advance ----
 *
 * What a program can see of the clock is which Q, P, CLIP and MAC result is
 * already visible when it reads one. Stalls and latencies depend only on the
 * path taken, never on data, so every timing state a pair can be reached in
 * is enumerated here, from programs starting with nothing in flight
 * (vu1_exec sees to that). Where all of them agree on what each read sees
 * (they do everywhere in this game's programs), translated code needs no
 * clock and no ready times at all. */
typedef struct {                /* what a pair's reads see; -1 no read, -2 depends on the path */
    int8_t q, p, clip, mac;     /* q/p: 1 the pending result, 0 the one before; clip/mac: how many back */
} Sees;

static void tim_pass(Tim *t, unsigned n)
{
    unsigned k;

    for (k = 0; k < sizeof(*t); k++) {
        uint8_t *b = (uint8_t *)t + k;
        *b = *b > n ? *b - n : 0;
    }
}

static void tim_need(Tim *t, int r) { if (t->vf[r]) tim_pass(t, t->vf[r]); }

static void tim_push(uint8_t *h)
{
    h[3] = h[2]; h[2] = h[1]; h[1] = h[0]; h[0] = 4;
}

static void sees(int8_t *f, int v) { *f = *f == -1 || *f == v ? v : -2; }

static int newest_visible(const uint8_t *h)
{
    int k;

    for (k = 0; k < 4 && h[k]; k++)
        ;
    return k;
}

/* one pair, in the order pair_body works */
static void tim_pair(const Dec *d, Tim *t, Sees *f)
{
    int up = -1, lo = -1, lat = 0, isp = 0;

    if (d->uop != U_NOP) {
        switch (d->uop) {
        case U_CLIP: case U_OPMULA: case U_OPMSUB: tim_need(t, d->fs); tim_need(t, d->ft); break;
        case U_ITOF: case U_FTOI: case U_ABS: tim_need(t, d->fs); break;
        default:
            tim_need(t, d->fs);
            if (d->opk == OPK_REG || d->opk == OPK_BC) tim_need(t, d->ft);
            if (d->opk == OPK_Q) sees(&f->q, t->q == 0);
            break;
        }
        if (d->uop == U_CLIP)
            tim_push(t->clip);
        else if (!(d->uop == U_OPMULA || d->to_acc) && d->fd)
            up = d->fd;
    }
    if (!d->ibit)
        switch (d->lop) {
        case L_LQ: case L_LQI: case L_LQD: case L_MFIR: case L_RNEXT: case L_RGET: lo = d->it; break;
        case L_SQ: case L_SQI: case L_SQD: case L_MTIR: tim_need(t, d->is); break;
        case L_MOVE: case L_MR32: tim_need(t, d->is); lo = d->it; break;
        case L_MFP: sees(&f->p, t->p == 0); lo = d->it; break;
        case L_FCSET: tim_push(t->clip); break;
        case L_FCEQ: case L_FCAND: case L_FCOR: case L_FCGET: sees(&f->clip, newest_visible(t->clip)); break;
        case L_FSEQ: case L_FSAND: case L_FSOR: case L_FMEQ: case L_FMAND: case L_FMOR:
            sees(&f->mac, newest_visible(t->mac)); break;
        case L_DIV: tim_need(t, d->is); tim_need(t, d->it); lat = 7; break;
        case L_SQRT: tim_need(t, d->it); lat = 7; break;
        case L_RSQRT: tim_need(t, d->is); tim_need(t, d->it); lat = 13; break;
        case L_WAITQ: tim_pass(t, t->q); break;
        case L_WAITP: tim_pass(t, t->p); break;
        case L_ESADD: lat = 10; isp = 1; break;
        case L_ERSADD: case L_ELENG: case L_ERSQRT: lat = 17; isp = 1; break;
        case L_ERLENG: lat = 23; isp = 1; break;
        case L_EATANXY: case L_EATANXZ: case L_EATAN: lat = 53; isp = 1; break;
        case L_ESUM: case L_ESQRT: case L_ERCPR: lat = 11; isp = 1; break;
        case L_ESIN: lat = 28; isp = 1; break;
        case L_EEXP: lat = 43; isp = 1; break;
        default: break;
        }
    if (isp) {
        tim_need(t, d->is);
        tim_pass(t, t->p);
        t->p = lat;
    } else if (lat) {
        tim_pass(t, t->q);
        t->q = lat;
    }
    if (lo > 0)
        t->vf[lo] = 4;
    if (up > 0)
        t->vf[up] = 4;
    if (d->uop != U_NOP && d->setmac)
        tim_push(t->mac);
    tim_pass(t, 1);
}

static Sees sees_at[2048], sees_last[2048];     /* last: as the pair after an E bit */
static Tim tim_max[2048];                       /* the longest waits after the pair, for a jump that leaves the code */

/* dead: MAC results nothing reads (mac_live); returns how many states there were */
static unsigned timing(uint32_t n, const uint8_t *dead)
{
    enum { HN = 1 << 20 };
    static struct { Tim t; uint16_t p; uint8_t used; } *h;
    static uint32_t *work;
    unsigned nw = 0, total = 0, k, e;

    free(h);
    h = calloc(HN, sizeof(*h));
    work = realloc(work, HN * sizeof(*work));
    memset(sees_at, -1, sizeof(sees_at));
    memset(sees_last, -1, sizeof(sees_last));
    memset(tim_max, 0, sizeof(tim_max));
#define REACH(pp, tt) do { \
        uint32_t x = (pp) * 2654435761u, y_; const uint8_t *b_ = (const uint8_t *)&(tt); \
        for (y_ = 0; y_ < sizeof(Tim); y_++) x = (x ^ b_[y_]) * 16777619u; \
        x = (x ^ x >> 15) & (HN - 1); \
        while (h[x].used && (h[x].p != (pp) || memcmp(&h[x].t, &(tt), sizeof(Tim)))) x = (x + 1) & (HN - 1); \
        if (!h[x].used) { \
            if (++total > HN / 2) { fprintf(stderr, "vu1gen: too many timing states\n"); exit(1); } \
            h[x].used = 1; h[x].p = (pp); h[x].t = (tt); work[nw++] = x; \
        } } while (0)
    for (k = 0; k < n; k++)
        if (entry[k]) {
            Tim t;
            memset(&t, 0, sizeof(t));
            REACH(k, t);
        }
    while (nw) {
        uint32_t x = work[--nw], p = h[x].p;
        Tim t = h[x].t;
        Dec d = *decode(p);
        int s[2], ns = succs(p, n, s);

        if (dead[p])
            d.setmac = 0;
        tim_pair(&d, &t, &sees_at[p]);
        for (k = 0; k < sizeof(t); k++)
            if (((uint8_t *)&t)[k] > ((uint8_t *)&tim_max[p])[k])
                ((uint8_t *)&tim_max[p])[k] = ((uint8_t *)&t)[k];
        if (d.ebit && p + 1 < n) {
            Tim l = t;
            tim_pair(decode(p + 1), &l, &sees_last[p]);
        }
        for (k = 0; (int)k < ns; k++)
            if (s[k] >= 0)
                REACH((uint32_t)s[k], t);
            else if (s[k] == S_IND)
                for (e = 0; e < n; e++)
                    if (entry[e])
                        REACH(e, t);
    }
#undef REACH
    return total;
}

static int sticky_anywhere;     /* some image reads the sticky status bits */

/* replays a microcode packet's MPGs into vu1_code; returns the image size */
static uint32_t load_blob(const char *name, const uint8_t *packet, uint32_t qwc)
{
    const uint32_t *w = (const uint32_t *)packet;
    uint32_t nwords = qwc * 4, i = 0, n = 0;

    memset(vu1_code, 0, sizeof(vu1_code));
    vif1_reset();
    while (i < nwords) {
        uint32_t code = w[i++], cmd = (code >> 24) & 0x7F;

        if (cmd == 0x4A) {
            uint32_t num = ((code >> 16) & 0xFF) ? ((code >> 16) & 0xFF) : 256, at = code & 0x7FF;

            if (at + num > 2048 || i + num * 2 > nwords) {
                fprintf(stderr, "vu1gen: %s: MPG out of range\n", name);
                exit(1);
            }
            memcpy(vu1_code + at * 8, w + i, num * 8);
            if (at + num > n)
                n = at + num;
            i += num * 2;
        } else {
            i += vif_data_words(code);
        }
    }
    vu1_code_changed(0, 2048);
    return n;
}

static void set_sees(Dec *d, const Sees *f)
{
    d->st = 1;
    d->qv = f->q > 0;
    d->pv = f->p > 0;
    d->cv = f->clip > 0 ? f->clip : 0;
    d->mv = f->mac > 0 ? f->mac : 0;
}

/* what is in flight after pair p, for the interpreter */
static void emit_wait(uint32_t p)
{
    const uint8_t *b = (const uint8_t *)&tim_max[p];
    uint32_t k;

    printf("    {\n    static const Tim t = { {");
    for (k = 0; k < 32; k++)
        printf(" %u,", b[k]);
    printf(" }, %u, %u, { %u, %u, %u, %u }, { %u, %u, %u, %u } };\n    w = &t;\n    }\n", b[32], b[33], b[34], b[35], b[36], b[37],
           b[38], b[39], b[40], b[41]);
}

static void gen_blob(int idx, const char *name, const uint8_t *packet, uint32_t qwc)
{
    uint32_t n = load_blob(name, packet, qwc), p;

    printf("/* %s: %u pairs from PacketData%sMicroCode */\n", name, n, name);
    {
        /* No microcode bytes in the program: the image is rebuilt at start-up
         * from the packet (filled from the user's disc, see link_glue.py) using
         * this MPG layout, and checked against the hash. */
        const uint32_t *w = (const uint32_t *)packet;
        uint32_t nwords = qwc * 4, i = 0;
        unsigned long long h = 0xcbf29ce484222325ull;

        printf("static uint64_t aot_img_%d[%u];\n", idx, n);
        printf("static const uint32_t aot_mpg_%d[] = {", idx);
        while (i < nwords) {
            uint32_t code = w[i++], cmd = (code >> 24) & 0x7F;

            if (cmd == 0x4A) {
                uint32_t num = ((code >> 16) & 0xFF) ? ((code >> 16) & 0xFF) : 256;
                printf(" %u, %u, %u,", i, code & 0x7FF, num);
                i += num * 2;
            } else {
                i += vif_data_words(code);
            }
        }
        printf(" 0xffffffffu };\n");
        for (p = 0; p < n * 8; p++)
            h = (h ^ vu1_code[p]) * 0x100000001b3ull;
        printf("#define AOT_IMG_FNV_%d 0x%016llxull\n\n", idx, h);
    }
    static uint8_t dead[2048];
    unsigned ndead = 0, nmac = 0, nreads = 0, nstates;
    const char *why = NULL;

    find_entries(n);
    /* A branch in a delay slot makes its target run as that branch's delay
     * slot, which the sequencing below cannot see. */
    for (p = 1; p < n; p++)
        if (is_branch(decode(p - 1)) && is_branch(decode(p)))
            why = "has a branch in a delay slot";
    if (sticky_anywhere)
        why = "may be seen by a status read with sticky bits";
    for (p = 0; p < n; p++) {
        dead[p] = writes_mac(decode(p)) && !mac_live(p, n);
        nmac += writes_mac(decode(p));
        ndead += dead[p];
    }
    nstates = timing(n, dead);
    for (p = 0; p < n; p++) {
        const int8_t *f = (const int8_t *)&sees_at[p], *l = (const int8_t *)&sees_last[p];
        int k;

        for (k = 0; k < 4; k++) {
            nreads += f[k] != -1;
            if (f[k] == -2 || l[k] == -2)
                why = "has a read whose timing depends on the path";
        }
    }
    if (why) {      /* (does not happen with this game's programs) */
        fprintf(stderr, "vu1gen: %s %s: it stays interpreted\n", name, why);
        memset(entry, 0, sizeof(entry));
    }
    fprintf(stderr, "vu1gen: %s: %u pairs in %u timing states, %u timed reads, %u of %u MAC writes dead\n",
            name, n, nstates, nreads, ndead, nmac);

    printf("static const uint8_t aot_entry_%d[%u] = {", idx, n);
    for (p = 0; p < n; p++)
        printf("%s%u", p == 0 ? "\n        " : p % 32 ? "," : ",\n        ", entry[p]);
    printf("\n};\n\n/* 1: the program ended; 0: the interpreter has to go on from vu.pc */\n");
    printf("static int aot_fn_%d(uint32_t start, int *end_after_io, long *guard_io)\n{\n", idx);
    printf("    int end_after = -1;\n    long guard = 0;\n    int bpend = 0, btgt = 0;\n    uint32_t to = start;\n"
           "    static const Tim none;\n    const Tim *w = &none;\n    VU_COPY;\n\n    vu_take(&L);\n");
    printf("#define AOT_JUMP(t) do { to = (t); goto jump; } while (0)\n");
    printf("jump:\n    if (guard >= VU1_GUARD)\n        goto leave;\n    switch (to) {\n");
    for (p = 0; p < n; p++)
        if (entry[p])
            printf("    case %u: goto P%u;\n", p, p);
    printf("    default: goto leave;\n    }\n");
    for (p = 0; p < n && !why; p++) {
        Dec d = *decode(p);
        int slot = p > 0 && is_branch(decode(p - 1));
        const Dec *b = p > 0 ? decode(p - 1) : NULL;

        if (dead[p])
            d.setmac = 0;
        set_sees(&d, &sees_at[p]);
        if (entry[p])
            printf("P%u:\n", p);
        printf("{   /* %u */\n    static const Dec d = ", p);
        emit_dec(&d);
        printf(";\n");
        if (slot)
            printf("    int take = bpend, target = btgt;\n    bpend = 0;\n");
        printf("    pair_body(&L, &d, %u, &bpend, &btgt);\n    guard++;\n", p);
        if (d.ebit) {
            /* the next pair to run is the last */
            if (!slot && p + 1 < n && !is_branch(decode(p + 1))) {
                Dec last = *decode(p + 1);

                set_sees(&last, &sees_last[p]);
                printf("    {\n    static const Dec e = ");
                emit_dec(&last);
                printf(";\n    pair_body(&L, &e, %u, &bpend, &btgt);\n    guard++;\n    vu_give(&L);\n    vu.pc = %u;\n", p + 1, p + 1);
                printf("    *guard_io = guard;\n    return 1;\n    }\n}\n");
                continue;
            }
            /* (the interpreter runs it) */
            emit_wait(p);
            if (slot)
                printf("    vu.pc = take ? (uint32_t)target : %uu;\n", (p + 1) & 0x7FF);
            else
                printf("    vu.pc = %uu;\n", (p + 1) & 0x7FF);
            printf("    end_after = 0;\n    goto out;\n}\n");
            continue;
        }
        if (slot) {
            printf("    if (take) {\n");
            if (b->lop != L_JR && b->lop != L_JALR && (uint32_t)b->imm < n)
                printf((uint32_t)b->imm > p ? "    goto P%d;\n" :     /* (only a jump back can run on forever) */
                       "    if (__builtin_expect(guard < VU1_GUARD, 1)) goto P%d;\n    __asm__ volatile(\"\");\n", (int)b->imm);
            emit_wait(p);
            printf("    AOT_JUMP(target);\n    }\n");
        }
        if (p + 1 == n) {
            emit_wait(p);
            printf("    AOT_JUMP(%u);\n", (p + 1) & 0x7FF);
        }
        printf("}\n");
    }
    printf("#undef AOT_JUMP\n");
    printf("leave:\n    vu.pc = to;\nout:\n    vu_give(&L);\n    {   /* (copies: with L's own address taken, L would have to be in memory all along) */\n"
           "        uint32_t c[5], m[5];\n\n"
           "        c[0] = L.clip_val[0]; c[1] = L.clip_val[1]; c[2] = L.clip_val[2]; c[3] = L.clip_val[3]; c[4] = L.clip_val[4];\n"
           "        m[0] = L.mac_val[0]; m[1] = L.mac_val[1]; m[2] = L.mac_val[2]; m[3] = L.mac_val[3]; m[4] = L.mac_val[4];\n"
           "        vu_give_rest(w, L.q, L.p, c, m);\n    }\n"
           "    branch_pending = bpend;\n    branch_target = btgt;\n    *end_after_io = end_after;\n    *guard_io = guard;\n    return 0;\n");
    printf("}\n\n");
}

int main(void)
{
    int idx = 0;

    printf("/* Generated by vu1gen (pc/src/pc_vu1.c, VU1_GEN): do not edit. */\n\n");
#define STICKY(nm) { uint32_t n_ = load_blob(#nm, PacketData##nm##MicroCode, *(uint32_t *)PacketSize##nm##MicroCode), p_; \
                     for (p_ = 0; p_ < n_; p_++) if (reads_sticky(decode(p_))) sticky_anywhere = 1; }
    BLOBS(STICKY)
    if (sticky_anywhere)
        fprintf(stderr, "vu1gen: a status read sees the sticky bits: every MAC write kept\n");
#define GEN(n) gen_blob(idx++, #n, PacketData##n##MicroCode, *(uint32_t *)PacketSize##n##MicroCode);
    BLOBS(GEN)
    printf("#define AOT_NBLOBS %d\n", idx);
#define EXT(n) printf("extern unsigned char PacketData%sMicroCode[];\n", #n);
    BLOBS(EXT)
    printf("static const struct {\n    const uint64_t *img;\n    uint32_t n;\n"
           "    int (*fn)(uint32_t, int *, long *);\n    const uint8_t *packet;\n    uint32_t packet_bytes;\n"
           "    const char *name;\n} aot_blobs[AOT_NBLOBS] = {\n");
    idx = 0;
#define TAB(n) printf("    { aot_img_%d, sizeof(aot_img_%d) / 8, aot_fn_%d, PacketData%sMicroCode, %u, \"%s\" },\n", \
                      idx, idx, idx, #n, *(uint32_t *)PacketSize##n##MicroCode * 16, #n); idx++;
    BLOBS(TAB)
    printf("};\n");
    printf("static const uint32_t *const aot_mpg[AOT_NBLOBS] = {");
    for (int k = 0; k < idx; k++)
        printf(" aot_mpg_%d,", k);
    printf(" };\nstatic const uint8_t *const aot_entry[AOT_NBLOBS] = {");
    for (int k = 0; k < idx; k++)
        printf(" aot_entry_%d,", k);
    printf(" };\nstatic const unsigned long long aot_img_fnv[AOT_NBLOBS] = {");
    for (int k = 0; k < idx; k++)
        printf(" AOT_IMG_FNV_%d,", k);
    printf(" };\n");
    return 0;
}
#endif
