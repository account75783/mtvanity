/*
 * ptxsim.c - a stand-in for the NVIDIA driver library that runs PTX on the CPU
 *
 * Authored by Claude, assisted by a human.
 *
 * A test tool for mtvanity's GPU backend (mtvanity_cuda.h), not part of the
 * program and not a driver.  It is a shared library with the driver functions
 * the backend calls.  The kernel the program writes as PTX text is parsed
 * here and interpreted, GPU thread by GPU thread, so that the backend, its
 * start-up check and its whole self-test run on a machine without a GPU.
 * It does about a million keys a second.
 *
 *   gcc -O2 -shared -fPIC -pthread ptxsim.c -o libcuda.so.1
 *   gcc -O3 -pthread -DMTV_CUDA -DMTV_TEST_SEARCH_S=600 mtvanity.c -o mtvanity -lm -ldl
 *   LD_LIBRARY_PATH=. ./mtvanity --self-test
 *
 * WHAT IT IS GOOD FOR
 *   - It knows exactly the forms of instruction that the kernel of mtvanity
 *     V1.2 uses, the kernel that has run on real GPUs, and refuses any other
 *     the way a driver refuses bad PTX.  A kernel it accepts is made of
 *     nothing a real driver has not already taken.
 *   - Every memory access is checked against the buffers the program
 *     allocated, and must be aligned.
 *   - Registers, shared memory and new device memory start with random
 *     contents, as on a GPU.
 *   - PTXSIM_CHECK=1 is slower and stricter: every register, the carry flag
 *     and every word of device memory must be written before it is read, and
 *     a carry must be used by the instruction that follows the one that set
 *     it.  (Storing a register nothing wrote is allowed; the word it lands in
 *     then counts as unwritten.)
 *   - Driver calls can be made to fail, and the driver to start slowly, to
 *     test what the program does then.
 *
 * WHAT IT CANNOT SHOW
 *   That a real driver accepts a kernel, how fast a kernel is, or anything
 *   else about a real GPU.  It embodies one reading of the PTX manual; the
 *   V1.2 kernel passing its self-test here, as it does on GPUs, is the check
 *   of that reading.
 *
 * HOW IT RUNS A LAUNCH
 *   A block's threads run one after the other, each to the barrier and then
 *   each to its end; blocks run side by side on host threads.  That is one of
 *   the orders a GPU may run them in: threads only meet at the barrier, in
 *   the shared memory they fill before it, and at the atomic record counter.
 *
 * SETTINGS (environment)
 *   PTXSIM_SMS=N        multiprocessors the device reports (default 2)
 *   PTXSIM_DEVICES=N    devices (default 1)
 *   PTXSIM_THREADS=N    host threads that run blocks side by side (default: CPUs)
 *   PTXSIM_CHECK=1      the slow, checking interpreter
 *   PTXSIM_SEED=N       another start for the random contents
 *   PTXSIM_INIT_MS=N    cuInit takes this long (PTXSIM_INIT_BUSY=1: and keeps a CPU busy)
 *   PTXSIM_LAUNCH_MS=N  a launch takes at least this long
 *   PTXSIM_KEYS_PER_S=N a launch takes as long as on a GPU of that speed
 *                       (the kernel still runs here in full; PTXSIM_WINDOW_KEYS
 *                       is the keys per window, 4097 unless the build says otherwise)
 *   PTXSIM_NODEV=1      the driver finds no device
 *   PTXSIM_FAIL=name:n  the n-th call of that driver function fails (error 999)
 *   PTXSIM_STATS=1      at exit: launches, instructions run
 *   PTXSIM_TRACE=1      a line on stderr when the driver starts and for every launch
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define NR_MAX 1024
#define NQ_MAX 64
#define NP_MAX 8
#define MAX_PARAMS 16
#define MAX_FUNCS 8
#define MAX_ALLOCS 256

typedef void *cu_ptr;
typedef unsigned long long cu_dptr;

/* ---- settings ---- */

static long env_long(const char *name, long dflt)
{
    const char *v = getenv(name);
    return v != NULL && *v != '\0' ? strtol(v, NULL, 0) : dflt;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_s(double s)
{
    struct timespec ts;
    if (s <= 0.0)
        return;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

/* ---- failure injection ---- */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_stat_launches, g_stat_ins;

static int fail_here(const char *name)
{
    static char want[64];
    static long at = -1, count;
    static int parsed;
    int hit = 0;

    pthread_mutex_lock(&g_lock);
    if (!parsed) {
        const char *v = getenv("PTXSIM_FAIL");
        parsed = 1;
        if (v != NULL) {
            const char *colon = strchr(v, ':');
            size_t n = colon != NULL ? (size_t)(colon - v) : strlen(v);
            if (n >= sizeof want)
                n = sizeof want - 1;
            memcpy(want, v, n);
            want[n] = '\0';
            at = colon != NULL ? strtol(colon + 1, NULL, 10) : 1;
        }
    }
    if (at > 0 && strcmp(name, want) == 0 && ++count == at)
        hit = 1;
    pthread_mutex_unlock(&g_lock);
    return hit;
}
#define FAIL_POINT(name) do { if (fail_here(name)) return 999; } while (0)

/* ---- device memory ---- */

typedef struct {
    uint8_t *base;
    size_t   size;
    uint8_t *shadow;                /* PTXSIM_CHECK: one byte per 32-bit word, 1 = written */
} alloc_t;

static alloc_t g_alloc[MAX_ALLOCS];
static int g_allocs;
static int g_check;

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;

static uint64_t rng_next(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static void fill_garbage(void *p, size_t n)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; i++)
        b[i] = (uint8_t)(rng_next() >> 24);
}

static alloc_t *alloc_find(uint64_t addr, size_t n)
{
    for (int i = 0; i < g_allocs; i++) {
        const alloc_t *a = &g_alloc[i];
        if (a->base != NULL && addr >= (uint64_t)(uintptr_t)a->base &&
            addr + n <= (uint64_t)(uintptr_t)a->base + a->size)
            return &g_alloc[i];
    }
    return NULL;
}

static void shadow_set(uint64_t addr, size_t n)
{
    alloc_t *a = alloc_find(addr, n);
    if (a != NULL && a->shadow != NULL) {
        const size_t off = (size_t)(addr - (uint64_t)(uintptr_t)a->base);
        memset(a->shadow + off / 4, 1, (n + off % 4 + 3) / 4);
    }
}

/* ---- the PTX module ---- */

enum {
    OP_ADD_CC_I, OP_ADD_CC, OP_ADD_I, OP_ADD, OP_ADD64_I, OP_ADD64, OP_ADDC_CC, OP_ADDC,
    OP_AND_I, OP_AND, OP_ATOM_ADD, OP_BAR, OP_BRA, OP_BRA_P, OP_CVT_R_Q, OP_CVT_Q_R,
    OP_LD_GLOBAL, OP_LD_PARAM32, OP_LD_PARAM64, OP_LD_SHARED, OP_LOP3,
    OP_MAD_HI_CC, OP_MAD_HI, OP_MAD_LO_CC, OP_MAD_LO_RIR, OP_MADC_HI_CC, OP_MADC_HI, OP_MADC_LO_CC,
    OP_MOV_TID, OP_MOV_CTAID, OP_MOV_NCTAID, OP_MOV_I, OP_MOV, OP_MOV64_I, OP_MOV64, OP_MOV64_SHM,
    OP_MUL_LO_I, OP_MUL_LO, OP_MUL_LO64_I, OP_MUL_LO64, OP_MUL_WIDE_I,
    OP_NOT, OP_OR, OP_OR64, OP_RET, OP_SELP,
    OP_SETP_EQ_I, OP_SETP_GE_I, OP_SETP_GT_I, OP_SETP_LT_I, OP_SETP_LT, OP_SETP_NE_I,
    OP_SHF_L_CLAMP, OP_SHL_I, OP_SHL64_I, OP_SHR_I, OP_SHR, OP_SHR64_I,
    OP_ST_GLOBAL, OP_ST_SHARED, OP_SUB_CC, OP_SUB_I, OP_SUB, OP_SUB64_I, OP_SUBC_CC, OP_SUBC,
    OP_XOR,
    OP_COUNT
};

/*
 * Every form of instruction the kernel of mtvanity V1.2 uses, with the kinds
 * of its operands: R a 32-bit register, Q a 64-bit register, P a predicate,
 * I an immediate, M [Q+I] or [Q], A [parameter], S a special register,
 * Y the shared array's name, L a label.  Real drivers accept exactly these
 * (that kernel runs on them), so a kernel made only of these forms cannot be
 * refused for a form.
 */
static const struct {
    const char *mn, *sig;
    int op;
} FORMS[] = {
    {"add.cc.u32", "RRI", OP_ADD_CC_I},     {"add.cc.u32", "RRR", OP_ADD_CC},
    {"add.u32", "RRI", OP_ADD_I},           {"add.u32", "RRR", OP_ADD},
    {"add.u64", "QQI", OP_ADD64_I},         {"add.u64", "QQQ", OP_ADD64},
    {"addc.cc.u32", "RRR", OP_ADDC_CC},     {"addc.u32", "RRR", OP_ADDC},
    {"and.b32", "RRI", OP_AND_I},           {"and.b32", "RRR", OP_AND},
    {"atom.global.add.u32", "RMI", OP_ATOM_ADD},
    {"bar.sync", "I", OP_BAR},
    {"bra", "L", OP_BRA},
    {"cvt.u32.u64", "RQ", OP_CVT_R_Q},      {"cvt.u64.u32", "QR", OP_CVT_Q_R},
    {"ld.global.u32", "RM", OP_LD_GLOBAL},
    {"ld.param.u32", "RA", OP_LD_PARAM32},  {"ld.param.u64", "QA", OP_LD_PARAM64},
    {"ld.shared.u32", "RM", OP_LD_SHARED},
    {"lop3.b32", "RRRRI", OP_LOP3},
    {"mad.hi.cc.u32", "RRRR", OP_MAD_HI_CC}, {"mad.hi.u32", "RRRR", OP_MAD_HI},
    {"mad.lo.cc.u32", "RRRR", OP_MAD_LO_CC}, {"mad.lo.u32", "RRIR", OP_MAD_LO_RIR},
    {"madc.hi.cc.u32", "RRRR", OP_MADC_HI_CC}, {"madc.hi.u32", "RRRR", OP_MADC_HI},
    {"madc.lo.cc.u32", "RRRR", OP_MADC_LO_CC},
    {"mov.u32", "RS", OP_MOV_TID},          /* the special register decides which */
    {"mov.u32", "RI", OP_MOV_I},            {"mov.u32", "RR", OP_MOV},
    {"mov.u64", "QI", OP_MOV64_I},          {"mov.u64", "QQ", OP_MOV64},
    {"mov.u64", "QY", OP_MOV64_SHM},
    {"mul.lo.u32", "RRI", OP_MUL_LO_I},     {"mul.lo.u32", "RRR", OP_MUL_LO},
    {"mul.lo.u64", "QQI", OP_MUL_LO64_I},   {"mul.lo.u64", "QQQ", OP_MUL_LO64},
    {"mul.wide.u32", "QRI", OP_MUL_WIDE_I},
    {"not.b32", "RR", OP_NOT},
    {"or.b32", "RRR", OP_OR},               {"or.b64", "QQQ", OP_OR64},
    {"ret", "", OP_RET},
    {"selp.u32", "RRRP", OP_SELP},
    {"setp.eq.u32", "PRI", OP_SETP_EQ_I},   {"setp.ge.u32", "PRI", OP_SETP_GE_I},
    {"setp.gt.u32", "PRI", OP_SETP_GT_I},   {"setp.lt.u32", "PRI", OP_SETP_LT_I},
    {"setp.lt.u32", "PRR", OP_SETP_LT},     {"setp.ne.u32", "PRI", OP_SETP_NE_I},
    {"shf.l.clamp.b32", "RRRI", OP_SHF_L_CLAMP},
    {"shl.b32", "RRI", OP_SHL_I},           {"shl.b64", "QQI", OP_SHL64_I},
    {"shr.u32", "RRI", OP_SHR_I},           {"shr.u32", "RRR", OP_SHR},
    {"shr.u64", "QQI", OP_SHR64_I},
    {"st.global.u32", "MR", OP_ST_GLOBAL},  {"st.shared.u32", "MR", OP_ST_SHARED},
    {"sub.cc.u32", "RRR", OP_SUB_CC},
    {"sub.u32", "RRI", OP_SUB_I},           {"sub.u32", "RRR", OP_SUB},
    {"sub.u64", "QQI", OP_SUB64_I},
    {"subc.cc.u32", "RRR", OP_SUBC_CC},     {"subc.u32", "RRR", OP_SUBC},
    {"xor.b32", "RRR", OP_XOR},
};

typedef struct {
    uint16_t op;
    uint16_t d, a, b, c;            /* register numbers                         */
    int16_t  pred;                  /* OP_BRA_P: the guard                      */
    uint32_t line;
    uint64_t imm;                   /* immediate, memory offset or branch target */
} ins_t;

typedef struct {
    char name[64];
    int  nparam;
    struct { char name[32]; int bits; } param[MAX_PARAMS];
    int  nr, nq, np;
    char shared_name[32];
    uint32_t shared_size;
    ins_t *code;
    size_t ncode, cap;
} func_t;

typedef struct {
    func_t fn[MAX_FUNCS];
    int    nfn;
} module_t;

typedef struct {
    char   kind;                    /* one of the letters above */
    int    reg;
    uint64_t imm;
    char   name[48];
} opnd_t;

static char g_err[400];

static int perr(unsigned line, const char *fmt, ...)
{
    va_list ap;
    int n = snprintf(g_err, sizeof g_err, "ptxsim: line %u: ", line);
    va_start(ap, fmt);
    vsnprintf(g_err + n, sizeof g_err - (size_t)n, fmt, ap);
    va_end(ap);
    return -1;
}

static char *trim(char *s)
{
    char *e;
    while (*s == ' ' || *s == '\t')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        *--e = '\0';
    return s;
}

static int parse_uint(const char *s, uint64_t *v)
{
    char *end;
    if (!isdigit((unsigned char)*s))
        return -1;
    errno = 0;
    *v = strtoull(s, &end, 0);
    return errno == 0 && *end == '\0' ? 0 : -1;
}

static int parse_reg(const char *s, char letter, int *n)
{
    uint64_t v;
    if (s[0] != '%' || s[1] != letter || parse_uint(s + 2, &v) != 0 || (s[2] == '0' && s[3] != '\0'))
        return -1;
    *n = (int)v;
    return 0;
}

static int parse_opnd(char *s, opnd_t *o, const func_t *f, unsigned line)
{
    memset(o, 0, sizeof *o);
    s = trim(s);
    if (parse_reg(s, 'r', &o->reg) == 0) {
        o->kind = 'R';
        if (o->reg >= f->nr)
            return perr(line, "register %s is not declared", s);
    } else if (parse_reg(s, 'q', &o->reg) == 0) {
        o->kind = 'Q';
        if (o->reg >= f->nq)
            return perr(line, "register %s is not declared", s);
    } else if (parse_reg(s, 'p', &o->reg) == 0) {
        o->kind = 'P';
        if (o->reg >= f->np)
            return perr(line, "register %s is not declared", s);
    } else if (strcmp(s, "%tid.x") == 0 || strcmp(s, "%ctaid.x") == 0 || strcmp(s, "%nctaid.x") == 0) {
        o->kind = 'S';
        o->reg = s[1] == 't' ? 0 : s[1] == 'c' ? 1 : 2;
    } else if (s[0] == '[') {
        char *close = strchr(s, ']'), *plus;
        if (close == NULL || close[1] != '\0')
            return perr(line, "bad memory operand %s", s);
        *close = '\0';
        s++;
        plus = strchr(s, '+');
        if (s[0] == '%') {
            if (plus != NULL) {
                *plus = '\0';
                if (parse_uint(plus + 1, &o->imm) != 0)
                    return perr(line, "bad offset in a memory operand");
            }
            if (parse_reg(s, 'q', &o->reg) != 0)
                return perr(line, "an address must be a 64-bit register, not %s", s);
            if (o->reg >= f->nq)
                return perr(line, "register %s is not declared", s);
            o->kind = 'M';
        } else {
            o->kind = 'A';
            snprintf(o->name, sizeof o->name, "%s", s);
        }
    } else if (isdigit((unsigned char)s[0])) {
        if (parse_uint(s, &o->imm) != 0)
            return perr(line, "bad number %s", s);
        o->kind = 'I';
    } else if (isalpha((unsigned char)s[0]) || s[0] == '_') {
        o->kind = strcmp(s, f->shared_name) == 0 ? 'Y' : 'L';
        snprintf(o->name, sizeof o->name, "%s", s);
    } else {
        return perr(line, "bad operand %s", s);
    }
    return 0;
}

typedef struct {
    char name[48];
    size_t at;
    unsigned line;
} label_t;

typedef struct {
    size_t ins;
    char name[48];
    unsigned line;
} fixup_t;

static ins_t *emit(func_t *f)
{
    if (f->ncode == f->cap) {
        f->cap = f->cap ? 2 * f->cap : 4096;
        f->code = (ins_t *)realloc(f->code, f->cap * sizeof(ins_t));
        if (f->code == NULL)
            abort();
    }
    memset(&f->code[f->ncode], 0, sizeof(ins_t));
    return &f->code[f->ncode++];
}

static int parse_entry(char *s, func_t *f, unsigned line)
{
    char *open = strchr(s, '('), *close = strrchr(s, ')'), *tok, *save = NULL;

    if (open == NULL || close == NULL || close < open)
        return perr(line, "bad .entry");
    *open = '\0';
    *close = '\0';
    snprintf(f->name, sizeof f->name, "%s", trim(s));
    for (tok = strtok_r(open + 1, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        char type[16], name[32];
        if (sscanf(tok, " .param .%15s %31s", type, name) != 2 || f->nparam == MAX_PARAMS)
            return perr(line, "bad parameter list");
        if (strcmp(type, "u64") != 0 && strcmp(type, "u32") != 0)
            return perr(line, "parameter type .%s is not supported", type);
        snprintf(f->param[f->nparam].name, sizeof f->param[0].name, "%s", name);
        f->param[f->nparam++].bits = type[1] == '6' ? 64 : 32;
    }
    return 0;
}

static int module_parse(module_t *m, const char *text)
{
    char *copy = strdup(text), *save = NULL, *raw;
    label_t *labels = NULL;
    fixup_t *fix = NULL;
    size_t nlabels = 0, nfix = 0, clabels = 0, cfix = 0;
    func_t *f = NULL;
    unsigned line = 0;
    int in_body = 0, rc = 0, seen_version = 0, seen_target = 0, seen_addr = 0;

    if (copy == NULL)
        abort();
    memset(m, 0, sizeof *m);
    for (raw = strtok_r(copy, "\n", &save); raw != NULL && rc == 0; raw = strtok_r(NULL, "\n", &save)) {
        char *s = trim(raw), *mn, *rest, *semi;
        opnd_t o[6];
        char sig[8];
        int n = 0, pred = -1;
        ins_t *in;

        line++;
        if (*s == '\0')
            continue;
        if (!in_body) {
            if (strncmp(s, ".version ", 9) == 0) {
                seen_version = strcmp(trim(s + 9), "5.0") == 0;
                if (!seen_version)
                    rc = perr(line, "only PTX ISA 5.0 is known here");
            } else if (strncmp(s, ".target ", 8) == 0) {
                seen_target = 1;
            } else if (strncmp(s, ".address_size ", 14) == 0) {
                seen_addr = strcmp(trim(s + 14), "64") == 0;
                if (!seen_addr)
                    rc = perr(line, ".address_size must be 64");
            } else if (strncmp(s, ".visible .entry ", 16) == 0) {
                if (!seen_version || !seen_target || !seen_addr)
                    rc = perr(line, ".version, .target and .address_size must come first");
                else if (m->nfn == MAX_FUNCS)
                    rc = perr(line, "too many kernels");
                else {
                    f = &m->fn[m->nfn++];
                    rc = parse_entry(s + 16, f, line);
                }
            } else if (strncmp(s, ".maxnreg ", 9) == 0 && f != NULL) {
                /* a hint to the register allocator: nothing to do here */
            } else if (strcmp(s, "{") == 0 && f != NULL) {
                in_body = 1;
                nlabels = nfix = 0;
            } else {
                rc = perr(line, "unexpected: %s", s);
            }
            continue;
        }
        if (strcmp(s, "}") == 0) {
            for (size_t i = 0; i < nfix && rc == 0; i++) {
                size_t k = 0;
                while (k < nlabels && strcmp(labels[k].name, fix[i].name) != 0)
                    k++;
                if (k == nlabels)
                    rc = perr(fix[i].line, "label %s is not defined", fix[i].name);
                else
                    f->code[fix[i].ins].imm = labels[k].at;
            }
            if (rc == 0 && (f->ncode == 0 || f->code[f->ncode - 1].op != OP_RET) &&
                (f->ncode == 0 || f->code[f->ncode - 1].op != OP_BRA))
                rc = perr(line, "kernel %s can fall off its end", f->name);
            in_body = 0;
            continue;
        }
        if (s[0] == '.') {                          /* declarations */
            unsigned count;
            char name[32];
            if (sscanf(s, ".reg .u32 %%r<%u>;", &count) == 1 && count <= NR_MAX)
                f->nr = (int)count;
            else if (sscanf(s, ".reg .u64 %%q<%u>;", &count) == 1 && count <= NQ_MAX)
                f->nq = (int)count;
            else if (sscanf(s, ".reg .pred %%p<%u>;", &count) == 1 && count <= NP_MAX)
                f->np = (int)count;
            else if (sscanf(s, ".shared .align 4 .b8 %31[A-Za-z0-9_][%u];", name, &count) == 2 &&
                     f->shared_size == 0) {
                snprintf(f->shared_name, sizeof f->shared_name, "%s", name);
                f->shared_size = count;
            } else
                rc = perr(line, "declaration not supported: %s", s);
            if (f->ncode != 0 && rc == 0)
                rc = perr(line, "a declaration after the first instruction");
            continue;
        }
        if (s[strlen(s) - 1] == ':') {              /* a label */
            s[strlen(s) - 1] = '\0';
            for (size_t k = 0; k < nlabels; k++)
                if (strcmp(labels[k].name, s) == 0)
                    rc = perr(line, "label %s is defined twice", s);
            if (nlabels == clabels) {
                clabels = clabels ? 2 * clabels : 256;
                labels = (label_t *)realloc(labels, clabels * sizeof *labels);
            }
            snprintf(labels[nlabels].name, sizeof labels[0].name, "%s", s);
            labels[nlabels].at = f->ncode;
            labels[nlabels++].line = line;
            continue;
        }

        /* an instruction: [@%pN] mnemonic operand, operand, ...; */
        semi = strrchr(s, ';');
        if (semi == NULL || semi[1] != '\0') {
            rc = perr(line, "an instruction must end with ';': %s", s);
            continue;
        }
        *semi = '\0';
        if (s[0] == '@') {
            char *sp = strchr(s, ' ');
            if (sp == NULL || parse_reg((*sp = '\0', s + 1), 'p', &pred) != 0 || pred >= f->np) {
                rc = perr(line, "bad guard");
                continue;
            }
            s = trim(sp + 1);
        }
        mn = s;
        rest = strchr(s, ' ');
        if (rest != NULL)
            *rest++ = '\0';
        while (rest != NULL && *trim(rest) != '\0' && rc == 0) {
            char *comma = NULL;
            int depth = 0;
            for (char *c = rest; *c != '\0'; c++) {
                depth += *c == '[';
                depth -= *c == ']';
                if (*c == ',' && depth == 0) {
                    comma = c;
                    break;
                }
            }
            if (comma != NULL)
                *comma = '\0';
            if (n == 6)
                rc = perr(line, "too many operands");
            else
                rc = parse_opnd(rest, &o[n], f, line);
            sig[n] = o[n].kind;
            n++;
            rest = comma != NULL ? comma + 1 : NULL;
        }
        if (rc != 0)
            continue;
        sig[n] = '\0';

        in = emit(f);
        in->line = line;
        in->pred = -1;
        {
            size_t k = 0;
            while (k < sizeof FORMS / sizeof FORMS[0] &&
                   !(strcmp(FORMS[k].mn, mn) == 0 && strcmp(FORMS[k].sig, sig) == 0))
                k++;
            if (k == sizeof FORMS / sizeof FORMS[0]) {
                rc = perr(line, "instruction form not known: %s %s", mn, sig);
                continue;
            }
            in->op = (uint16_t)FORMS[k].op;
        }
        if (pred >= 0) {
            if (in->op != OP_BRA) {
                rc = perr(line, "a guard is only known on bra");
                continue;
            }
            in->op = OP_BRA_P;
            in->pred = (int16_t)pred;
        }
        /* operands into their slots, in order: d, a, b, c; one immediate */
        {
            uint16_t *slot[4] = {&in->d, &in->a, &in->b, &in->c};
            int used = 0, imms = 0;
            for (int k = 0; k < n && rc == 0; k++) {
                switch (o[k].kind) {
                case 'R': case 'Q': case 'P':
                    *slot[used++] = (uint16_t)o[k].reg;
                    break;
                case 'M':
                    *slot[used++] = (uint16_t)o[k].reg;
                    if (in->op == OP_ATOM_ADD) {
                        if (o[k].imm != 0)
                            rc = perr(line, "atom: only [register] is known");
                    } else {
                        in->imm = o[k].imm;
                        imms++;
                    }
                    break;
                case 'I':
                    in->imm = o[k].imm;
                    imms++;
                    break;
                case 'S':
                    in->op = (uint16_t)(o[k].reg == 0 ? OP_MOV_TID : o[k].reg == 1 ? OP_MOV_CTAID : OP_MOV_NCTAID);
                    break;
                case 'Y':
                    break;
                case 'A': {
                    int q = 0;
                    while (q < f->nparam && strcmp(f->param[q].name, o[k].name) != 0)
                        q++;
                    if (q == f->nparam)
                        rc = perr(line, "no parameter named %s", o[k].name);
                    else if (f->param[q].bits != (in->op == OP_LD_PARAM64 ? 64 : 32))
                        rc = perr(line, "parameter %s has another size", o[k].name);
                    in->imm = (uint64_t)q;
                    break;
                }
                case 'L':
                    if (nfix == cfix) {
                        cfix = cfix ? 2 * cfix : 256;
                        fix = (fixup_t *)realloc(fix, cfix * sizeof *fix);
                    }
                    fix[nfix].ins = f->ncode - 1;
                    fix[nfix].line = line;
                    snprintf(fix[nfix++].name, sizeof fix[0].name, "%s", o[k].name);
                    break;
                default:
                    rc = perr(line, "internal: operand kind");
                }
            }
            if (imms > 1)
                rc = perr(line, "internal: two immediates");
        }
        /* a 32-bit instruction takes a 32-bit immediate */
        if (rc == 0 && in->imm > 0xffffffffULL && in->op != OP_MOV64_I && in->op != OP_ADD64_I &&
            in->op != OP_SUB64_I && in->op != OP_MUL_LO64_I)
            rc = perr(line, "immediate too large");
        if (rc == 0 && in->op == OP_BAR && in->imm != 0)
            rc = perr(line, "only barrier 0 is known");
        if (rc == 0 && in->op == OP_LOP3 && in->imm > 0xff)
            rc = perr(line, "lop3 takes a table of 8 bits");
    }
    if (rc == 0 && in_body)
        rc = perr(line, "the text ends inside a kernel");
    if (rc == 0 && m->nfn == 0)
        rc = perr(line, "no kernel in the module");
    free(labels);
    free(fix);
    free(copy);
    return rc;
}

/* ---- the interpreter ---- */

typedef struct {
    uint32_t r[NR_MAX];
    uint64_t q[NQ_MAX];
    uint8_t  p[NP_MAX];
    uint32_t cf;
    uint32_t tid, ctaid;
    size_t   pc;
    /* PTXSIM_CHECK */
    uint8_t  rdef[NR_MAX], qdef[NQ_MAX], pdef[NP_MAX], cf_ok;
} tstate_t;

typedef struct {
    const func_t *f;
    uint64_t param[MAX_PARAMS];
    uint32_t nctaid, ntid;
    /* shared between the host threads that run the blocks */
    uint32_t next_block;
    int      failed;
    char     why[400];
    unsigned long long ins;
} launch_t;

static void trap(launch_t *L, const tstate_t *t, const ins_t *in, const char *fmt, ...)
{
    va_list ap;
    char what[160];

    va_start(ap, fmt);
    vsnprintf(what, sizeof what, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_lock);
    if (!L->failed) {
        L->failed = 1;
        snprintf(L->why, sizeof L->why, "ptxsim: kernel %s, line %u, block %u thread %u: %s", L->f->name,
                 in->line, t->ctaid, t->tid, what);
        fprintf(stderr, "%s\n", L->why);
    }
    pthread_mutex_unlock(&g_lock);
}

enum { RUN_DONE, RUN_BARRIER, RUN_TRAP };

/* Run one thread from t->pc to its next barrier or its end. */
static inline __attribute__((always_inline)) int
run_impl(launch_t *L, tstate_t *t, uint8_t *shm, const int check, unsigned long long *count)
{
    const func_t *f = L->f;
    const ins_t *code = f->code;
    const uint64_t shm_lo = (uint64_t)(uintptr_t)shm, shm_hi = shm_lo + f->shared_size;
    uint32_t *r = t->r;
    uint64_t *q = t->q;
    uint8_t *p = t->p;
    uint32_t cf = t->cf;
    size_t pc = t->pc;
    unsigned long long done = 0;
    alloc_t *last = &g_alloc[0];

#define NEED_R(x)  do { if (check && !t->rdef[x]) { trap(L, t, in, "register %%r%d is read before it is written", (int)(x)); goto out_trap; } } while (0)
#define NEED_Q(x)  do { if (check && !t->qdef[x]) { trap(L, t, in, "register %%q%d is read before it is written", (int)(x)); goto out_trap; } } while (0)
#define NEED_P(x)  do { if (check && !t->pdef[x]) { trap(L, t, in, "predicate %%p%d is read before it is written", (int)(x)); goto out_trap; } } while (0)
#define NEED_CF()  do { if (check && !t->cf_ok) { trap(L, t, in, "the carry flag is read, but the instruction before did not set it"); goto out_trap; } } while (0)
#define DEF_R(x)   do { if (check) t->rdef[x] = 1; } while (0)
#define DEF_Q(x)   do { if (check) t->qdef[x] = 1; } while (0)
#define DEF_P(x)   do { if (check) t->pdef[x] = 1; } while (0)
#define GMEM(addr, ptr) do { \
        const uint64_t a_ = (addr); \
        if (!(a_ >= (uint64_t)(uintptr_t)last->base && a_ + 4 <= (uint64_t)(uintptr_t)last->base + last->size)) { \
            last = alloc_find(a_, 4); \
            if (last == NULL) { last = &g_alloc[0]; trap(L, t, in, "global address 0x%llx is in no buffer", (unsigned long long)a_); goto out_trap; } \
        } \
        if (a_ & 3) { trap(L, t, in, "global address 0x%llx is not aligned", (unsigned long long)a_); goto out_trap; } \
        (ptr) = (uint32_t *)(uintptr_t)a_; \
    } while (0)
#define SMEM(addr, ptr) do { \
        const uint64_t a_ = (addr); \
        if (a_ < shm_lo || a_ + 4 > shm_hi || (a_ & 3)) { trap(L, t, in, "shared address is outside the array (offset %lld)", (long long)(a_ - shm_lo)); goto out_trap; } \
        (ptr) = (uint32_t *)(uintptr_t)a_; \
    } while (0)

    for (;;) {
        const ins_t *in = &code[pc++];
        uint32_t *mp;
        uint64_t w;
        int cf_set = 0;

        done++;
        switch (in->op) {
        case OP_ADD_CC_I: NEED_R(in->a); w = (uint64_t)r[in->a] + (uint32_t)in->imm; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_ADD_CC:   NEED_R(in->a); NEED_R(in->b); w = (uint64_t)r[in->a] + r[in->b]; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_ADD_I:    NEED_R(in->a); r[in->d] = r[in->a] + (uint32_t)in->imm; DEF_R(in->d); break;
        case OP_ADD:      NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] + r[in->b]; DEF_R(in->d); break;
        case OP_ADD64_I:  NEED_Q(in->a); q[in->d] = q[in->a] + in->imm; DEF_Q(in->d); break;
        case OP_ADD64:    NEED_Q(in->a); NEED_Q(in->b); q[in->d] = q[in->a] + q[in->b]; DEF_Q(in->d); break;
        case OP_ADDC_CC:  NEED_R(in->a); NEED_R(in->b); NEED_CF(); w = (uint64_t)r[in->a] + r[in->b] + cf; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_ADDC:     NEED_R(in->a); NEED_R(in->b); NEED_CF(); r[in->d] = r[in->a] + r[in->b] + cf; DEF_R(in->d); break;
        case OP_AND_I:    NEED_R(in->a); r[in->d] = r[in->a] & (uint32_t)in->imm; DEF_R(in->d); break;
        case OP_AND:      NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] & r[in->b]; DEF_R(in->d); break;
        case OP_ATOM_ADD:
            NEED_Q(in->a);
            GMEM(q[in->a], mp);
            if (check && last->shadow != NULL && !last->shadow[((uint8_t *)mp - last->base) / 4]) {
                trap(L, t, in, "device memory is read before it is written");
                goto out_trap;
            }
            r[in->d] = __atomic_fetch_add(mp, (uint32_t)in->imm, __ATOMIC_SEQ_CST);
            DEF_R(in->d);
            break;
        case OP_BAR:
            t->pc = pc;
            t->cf = cf;
            if (check)
                t->cf_ok = 0;
            *count += done;
            return RUN_BARRIER;
        case OP_BRA:      pc = (size_t)in->imm; break;
        case OP_BRA_P:    NEED_P(in->pred); if (p[in->pred]) pc = (size_t)in->imm; break;
        case OP_CVT_R_Q:  NEED_Q(in->a); r[in->d] = (uint32_t)q[in->a]; DEF_R(in->d); break;
        case OP_CVT_Q_R:  NEED_R(in->a); q[in->d] = r[in->a]; DEF_Q(in->d); break;
        case OP_LD_GLOBAL:
            NEED_Q(in->a);
            GMEM(q[in->a] + in->imm, mp);
            if (check && last->shadow != NULL && !last->shadow[((uint8_t *)mp - last->base) / 4]) {
                trap(L, t, in, "device memory is read before it is written");
                goto out_trap;
            }
            r[in->d] = __atomic_load_n(mp, __ATOMIC_RELAXED);
            DEF_R(in->d);
            break;
        case OP_LD_PARAM32: r[in->d] = (uint32_t)L->param[in->imm]; DEF_R(in->d); break;
        case OP_LD_PARAM64: q[in->d] = L->param[in->imm]; DEF_Q(in->d); break;
        case OP_LD_SHARED:
            NEED_Q(in->a);
            SMEM(q[in->a] + in->imm, mp);
            r[in->d] = __atomic_load_n(mp, __ATOMIC_RELAXED);
            DEF_R(in->d);
            break;
        case OP_LOP3: {
            uint32_t a, b, c, lut = (uint32_t)in->imm, out = 0;
            NEED_R(in->a); NEED_R(in->b); NEED_R(in->c);
            a = r[in->a]; b = r[in->b]; c = r[in->c];
            if (lut & 0x01) out |= ~a & ~b & ~c;
            if (lut & 0x02) out |= ~a & ~b & c;
            if (lut & 0x04) out |= ~a & b & ~c;
            if (lut & 0x08) out |= ~a & b & c;
            if (lut & 0x10) out |= a & ~b & ~c;
            if (lut & 0x20) out |= a & ~b & c;
            if (lut & 0x40) out |= a & b & ~c;
            if (lut & 0x80) out |= a & b & c;
            r[in->d] = out;
            DEF_R(in->d);
            break;
        }
        case OP_MAD_HI_CC:  NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); w = (((uint64_t)r[in->a] * r[in->b]) >> 32) + r[in->c]; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_MAD_HI:     NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); r[in->d] = (uint32_t)(((uint64_t)r[in->a] * r[in->b]) >> 32) + r[in->c]; DEF_R(in->d); break;
        case OP_MAD_LO_CC:  NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); w = (uint64_t)(uint32_t)((uint64_t)r[in->a] * r[in->b]) + r[in->c]; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_MAD_LO_RIR: NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] * (uint32_t)in->imm + r[in->b]; DEF_R(in->d); break;
        case OP_MADC_HI_CC: NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); NEED_CF(); w = (((uint64_t)r[in->a] * r[in->b]) >> 32) + r[in->c] + cf; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_MADC_HI:    NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); NEED_CF(); r[in->d] = (uint32_t)(((uint64_t)r[in->a] * r[in->b]) >> 32) + r[in->c] + cf; DEF_R(in->d); break;
        case OP_MADC_LO_CC: NEED_R(in->a); NEED_R(in->b); NEED_R(in->c); NEED_CF(); w = (uint64_t)(uint32_t)((uint64_t)r[in->a] * r[in->b]) + r[in->c] + cf; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 32); DEF_R(in->d); cf_set = 1; break;
        case OP_MOV_TID:    r[in->d] = t->tid; DEF_R(in->d); break;
        case OP_MOV_CTAID:  r[in->d] = t->ctaid; DEF_R(in->d); break;
        case OP_MOV_NCTAID: r[in->d] = L->nctaid; DEF_R(in->d); break;
        case OP_MOV_I:      r[in->d] = (uint32_t)in->imm; DEF_R(in->d); break;
        case OP_MOV:        NEED_R(in->a); r[in->d] = r[in->a]; DEF_R(in->d); break;
        case OP_MOV64_I:    q[in->d] = in->imm; DEF_Q(in->d); break;
        case OP_MOV64:      NEED_Q(in->a); q[in->d] = q[in->a]; DEF_Q(in->d); break;
        case OP_MOV64_SHM:  q[in->d] = shm_lo; DEF_Q(in->d); break;
        case OP_MUL_LO_I:   NEED_R(in->a); r[in->d] = r[in->a] * (uint32_t)in->imm; DEF_R(in->d); break;
        case OP_MUL_LO:     NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] * r[in->b]; DEF_R(in->d); break;
        case OP_MUL_LO64_I: NEED_Q(in->a); q[in->d] = q[in->a] * in->imm; DEF_Q(in->d); break;
        case OP_MUL_LO64:   NEED_Q(in->a); NEED_Q(in->b); q[in->d] = q[in->a] * q[in->b]; DEF_Q(in->d); break;
        case OP_MUL_WIDE_I: NEED_R(in->a); q[in->d] = (uint64_t)r[in->a] * (uint32_t)in->imm; DEF_Q(in->d); break;
        case OP_NOT:        NEED_R(in->a); r[in->d] = ~r[in->a]; DEF_R(in->d); break;
        case OP_OR:         NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] | r[in->b]; DEF_R(in->d); break;
        case OP_OR64:       NEED_Q(in->a); NEED_Q(in->b); q[in->d] = q[in->a] | q[in->b]; DEF_Q(in->d); break;
        case OP_RET:
            t->pc = pc;
            *count += done;
            return RUN_DONE;
        case OP_SELP:       NEED_R(in->a); NEED_R(in->b); NEED_P(in->c); r[in->d] = p[in->c] ? r[in->a] : r[in->b]; DEF_R(in->d); break;
        case OP_SETP_EQ_I:  NEED_R(in->a); p[in->d] = r[in->a] == (uint32_t)in->imm; DEF_P(in->d); break;
        case OP_SETP_GE_I:  NEED_R(in->a); p[in->d] = r[in->a] >= (uint32_t)in->imm; DEF_P(in->d); break;
        case OP_SETP_GT_I:  NEED_R(in->a); p[in->d] = r[in->a] > (uint32_t)in->imm; DEF_P(in->d); break;
        case OP_SETP_LT_I:  NEED_R(in->a); p[in->d] = r[in->a] < (uint32_t)in->imm; DEF_P(in->d); break;
        case OP_SETP_LT:    NEED_R(in->a); NEED_R(in->b); p[in->d] = r[in->a] < r[in->b]; DEF_P(in->d); break;
        case OP_SETP_NE_I:  NEED_R(in->a); p[in->d] = r[in->a] != (uint32_t)in->imm; DEF_P(in->d); break;
        case OP_SHF_L_CLAMP: {
            const uint32_t n = in->imm > 32 ? 32 : (uint32_t)in->imm;
            NEED_R(in->a); NEED_R(in->b);
            r[in->d] = n == 0 ? r[in->b] : n == 32 ? r[in->a] : (r[in->b] << n) | (r[in->a] >> (32 - n));
            DEF_R(in->d);
            break;
        }
        case OP_SHL_I:      NEED_R(in->a); r[in->d] = in->imm >= 32 ? 0 : r[in->a] << in->imm; DEF_R(in->d); break;
        case OP_SHL64_I:    NEED_Q(in->a); q[in->d] = in->imm >= 64 ? 0 : q[in->a] << in->imm; DEF_Q(in->d); break;
        case OP_SHR_I:      NEED_R(in->a); r[in->d] = in->imm >= 32 ? 0 : r[in->a] >> in->imm; DEF_R(in->d); break;
        case OP_SHR:        NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->b] >= 32 ? 0 : r[in->a] >> r[in->b]; DEF_R(in->d); break;
        case OP_SHR64_I:    NEED_Q(in->a); q[in->d] = in->imm >= 64 ? 0 : q[in->a] >> in->imm; DEF_Q(in->d); break;
        case OP_ST_GLOBAL:                          /* storing a register nothing wrote is allowed: */
            NEED_Q(in->d);                          /* the word it lands in then counts as unwritten */
            GMEM(q[in->d] + in->imm, mp);
            __atomic_store_n(mp, r[in->a], __ATOMIC_RELAXED);
            if (check && last->shadow != NULL)
                last->shadow[((uint8_t *)mp - last->base) / 4] = t->rdef[in->a];
            break;
        case OP_ST_SHARED:
            NEED_Q(in->d); NEED_R(in->a);
            SMEM(q[in->d] + in->imm, mp);
            __atomic_store_n(mp, r[in->a], __ATOMIC_RELAXED);
            break;
        case OP_SUB_CC:     NEED_R(in->a); NEED_R(in->b); w = (uint64_t)r[in->a] - r[in->b]; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 63); DEF_R(in->d); cf_set = 1; break;
        case OP_SUB_I:      NEED_R(in->a); r[in->d] = r[in->a] - (uint32_t)in->imm; DEF_R(in->d); break;
        case OP_SUB:        NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] - r[in->b]; DEF_R(in->d); break;
        case OP_SUB64_I:    NEED_Q(in->a); q[in->d] = q[in->a] - in->imm; DEF_Q(in->d); break;
        case OP_SUBC_CC:    NEED_R(in->a); NEED_R(in->b); NEED_CF(); w = (uint64_t)r[in->a] - r[in->b] - cf; r[in->d] = (uint32_t)w; cf = (uint32_t)(w >> 63); DEF_R(in->d); cf_set = 1; break;
        case OP_SUBC:       NEED_R(in->a); NEED_R(in->b); NEED_CF(); r[in->d] = r[in->a] - r[in->b] - cf; DEF_R(in->d); break;
        case OP_XOR:        NEED_R(in->a); NEED_R(in->b); r[in->d] = r[in->a] ^ r[in->b]; DEF_R(in->d); break;
        default:
            trap(L, t, in, "internal: unknown operation");
            goto out_trap;
        }
        if (check)
            t->cf_ok = (uint8_t)cf_set;
        if ((done & 0xfffff) == 0 && __atomic_load_n(&L->failed, __ATOMIC_RELAXED))
            goto out_trap;                          /* another thread trapped: stop */
    }
out_trap:
    *count += done;
    return RUN_TRAP;
#undef NEED_R
#undef NEED_Q
#undef NEED_P
#undef NEED_CF
#undef DEF_R
#undef DEF_Q
#undef DEF_P
#undef GMEM
#undef SMEM
}

static int run_fast(launch_t *L, tstate_t *t, uint8_t *shm, unsigned long long *count)
{
    return run_impl(L, t, shm, 0, count);
}

static int run_checked(launch_t *L, tstate_t *t, uint8_t *shm, unsigned long long *count)
{
    return run_impl(L, t, shm, 1, count);
}

/* One block: every thread to the barrier, then every thread to its end. */
static void run_block(launch_t *L, uint32_t block, tstate_t *ts, uint8_t *shm)
{
    const func_t *f = L->f;
    int (*const run)(launch_t *, tstate_t *, uint8_t *, unsigned long long *) = g_check ? run_checked : run_fast;
    unsigned long long count = 0;
    int waiting = 0;

    pthread_mutex_lock(&g_lock);
    fill_garbage(shm, f->shared_size);
    for (uint32_t i = 0; i < L->ntid; i++) {
        tstate_t *t = &ts[i];
        fill_garbage(t->r, sizeof t->r);            /* a GPU's registers start with anything */
        fill_garbage(t->q, sizeof t->q);
        fill_garbage(t->p, sizeof t->p);
        for (int k = 0; k < NP_MAX; k++)
            t->p[k] &= 1;
        t->cf = (uint32_t)(rng_next() & 1);
        memset(t->rdef, 0, sizeof t->rdef);
        memset(t->qdef, 0, sizeof t->qdef);
        memset(t->pdef, 0, sizeof t->pdef);
        t->cf_ok = 0;
        t->tid = i;
        t->ctaid = block;
        t->pc = 0;
    }
    pthread_mutex_unlock(&g_lock);

    for (int phase = 0; phase < 8; phase++) {
        int at_barrier = 0, finished = 0;
        for (uint32_t i = 0; i < L->ntid; i++) {
            const int rc = run(L, &ts[i], shm, &count);
            if (rc == RUN_TRAP)
                goto out;
            at_barrier += rc == RUN_BARRIER;
            finished += rc == RUN_DONE;
        }
        if (finished == (int)L->ntid) {
            waiting = 0;
            break;
        }
        if (at_barrier != (int)L->ntid) {           /* some returned while others wait: a GPU would hang */
            const ins_t dummy = {0};
            trap(L, &ts[0], &dummy, "threads of a block disagree about a barrier");
            goto out;
        }
        waiting = 1;
    }
    if (waiting) {
        const ins_t dummy = {0};
        trap(L, &ts[0], &dummy, "too many barriers");
    }
out:
    __atomic_fetch_add(&L->ins, count, __ATOMIC_RELAXED);
}

static void *launch_worker(void *arg)
{
    launch_t *L = (launch_t *)arg;
    tstate_t *ts = (tstate_t *)malloc((size_t)L->ntid * sizeof(tstate_t));
    uint8_t *shm = (uint8_t *)aligned_alloc(64, ((size_t)L->f->shared_size + 63 + 64) / 64 * 64);

    if (ts == NULL || shm == NULL)
        abort();
    for (;;) {
        const uint32_t block = __atomic_fetch_add(&L->next_block, 1, __ATOMIC_SEQ_CST);
        if (block >= L->nctaid || __atomic_load_n(&L->failed, __ATOMIC_RELAXED))
            break;
        run_block(L, block, ts, shm);
    }
    free(ts);
    free(shm);
    return NULL;
}

/* ---- the driver's interface ---- */

static int g_inited;
static module_t *g_module;
static int g_ctx_dummy, g_stream_dummy, g_event_dummy[16], g_events;

int cuInit(unsigned flags)
{
    const long ms = env_long("PTXSIM_INIT_MS", 0);

    (void)flags;
    if (env_long("PTXSIM_TRACE", 0))
        fprintf(stderr, "ptxsim: cuInit\n");
    if (env_long("PTXSIM_INIT_BUSY", 0)) {
        const double until = now_s() + (double)ms * 1e-3;
        while (now_s() < until)
            ;
    } else {
        sleep_s((double)ms * 1e-3);
    }
    FAIL_POINT("cuInit");
    g_check = (int)env_long("PTXSIM_CHECK", 0);
    g_rng ^= (uint64_t)env_long("PTXSIM_SEED", 1) * 0x2545f4914f6cdd1dULL;
    g_inited = 1;
    return 0;
}

int cuDeviceGetCount(int *count)
{
    if (!g_inited)
        return 3;                                   /* CUDA_ERROR_NOT_INITIALIZED */
    *count = env_long("PTXSIM_NODEV", 0) ? 0 : (int)env_long("PTXSIM_DEVICES", 1);
    return 0;
}

int cuDeviceGet(int *dev, int ordinal)
{
    FAIL_POINT("cuDeviceGet");
    if (!g_inited)
        return 3;
    if (env_long("PTXSIM_NODEV", 0))
        return 100;                                 /* CUDA_ERROR_NO_DEVICE */
    if (ordinal < 0 || ordinal >= env_long("PTXSIM_DEVICES", 1))
        return 101;                                 /* CUDA_ERROR_INVALID_DEVICE */
    *dev = ordinal;
    return 0;
}

int cuDeviceGetName(char *name, int len, int dev)
{
    FAIL_POINT("cuDeviceGetName");
    snprintf(name, (size_t)len, "PTX interpreter %d (no GPU)", dev);
    return 0;
}

int cuDeviceGetAttribute(int *value, int attribute, int dev)
{
    (void)dev;
    FAIL_POINT("cuDeviceGetAttribute");
    if (attribute == 16)                            /* multiprocessor count */
        *value = (int)env_long("PTXSIM_SMS", 2);
    else
        *value = 0;
    return 0;
}

int cuCtxCreate_v2(cu_ptr *ctx, unsigned flags, int dev)
{
    (void)flags;
    (void)dev;
    FAIL_POINT("cuCtxCreate_v2");
    *ctx = &g_ctx_dummy;
    return 0;
}

int cuCtxSetCurrent(cu_ptr ctx)
{
    (void)ctx;
    return 0;
}

int cuCtxSynchronize(void)
{
    FAIL_POINT("cuCtxSynchronize");
    return 0;
}

int cuModuleLoadDataEx(cu_ptr *mod, const void *image, unsigned nopt, int *opt, void **val)
{
    module_t *m = (module_t *)calloc(1, sizeof *m);
    char *log = NULL;
    size_t log_size = 0;

    if (m == NULL)
        abort();
    for (unsigned i = 0; i < nopt; i++) {
        if (opt[i] == 5)                            /* CU_JIT_ERROR_LOG_BUFFER */
            log = (char *)val[i];
        if (opt[i] == 6)                            /* ... and its size */
            log_size = (size_t)(uintptr_t)val[i];
    }
    if (fail_here("cuModuleLoadDataEx")) {
        if (log != NULL && log_size > 0)
            snprintf(log, log_size, "ptxsim: asked to refuse this kernel");
        free(m);
        return 999;
    }
    if (module_parse(m, (const char *)image) != 0) {
        if (log != NULL && log_size > 0)
            snprintf(log, log_size, "%s", g_err);
        fprintf(stderr, "%s\n", g_err);
        free(m);
        return 200;                                 /* CUDA_ERROR_INVALID_IMAGE */
    }
    g_module = m;
    *mod = m;
    return 0;
}

int cuModuleGetFunction(cu_ptr *fn, cu_ptr mod, const char *name)
{
    module_t *m = (module_t *)mod;

    FAIL_POINT("cuModuleGetFunction");
    for (int i = 0; i < m->nfn; i++)
        if (strcmp(m->fn[i].name, name) == 0) {
            *fn = &m->fn[i];
            return 0;
        }
    return 500;                                     /* CUDA_ERROR_NOT_FOUND */
}

int cuFuncGetAttribute(int *value, int attribute, cu_ptr fn)
{
    (void)fn;
    *value = attribute == 4 ? 255 : 0;              /* registers per thread: not known here */
    return 0;
}

int cuMemAlloc_v2(cu_dptr *dptr, size_t size)
{
    alloc_t *a = NULL;

    FAIL_POINT("cuMemAlloc_v2");
    if (size == 0)
        return 1;                                   /* CUDA_ERROR_INVALID_VALUE */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_ALLOCS && a == NULL; i++)
        if (g_alloc[i].base == NULL) {
            a = &g_alloc[i];
            if (i >= g_allocs)
                g_allocs = i + 1;
        }
    if (a == NULL) {
        pthread_mutex_unlock(&g_lock);
        return 2;                                   /* CUDA_ERROR_OUT_OF_MEMORY */
    }
    a->base = (uint8_t *)aligned_alloc(256, (size + 255) / 256 * 256);
    if (a->base == NULL)
        abort();
    a->size = size;
    fill_garbage(a->base, size);                    /* device memory starts with anything */
    a->shadow = g_check ? (uint8_t *)calloc(size / 4 + 1, 1) : NULL;
    *dptr = (cu_dptr)(uintptr_t)a->base;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int cuMemFree_v2(cu_dptr dptr)
{
    int rc = 1;

    FAIL_POINT("cuMemFree_v2");
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_allocs; i++)
        if (g_alloc[i].base != NULL && (cu_dptr)(uintptr_t)g_alloc[i].base == dptr) {
            free(g_alloc[i].base);
            free(g_alloc[i].shadow);
            memset(&g_alloc[i], 0, sizeof g_alloc[i]);
            rc = 0;
        }
    pthread_mutex_unlock(&g_lock);
    return rc;
}

int cuMemAllocHost_v2(void **p, size_t size)
{
    FAIL_POINT("cuMemAllocHost_v2");
    *p = aligned_alloc(4096, (size + 4095) / 4096 * 4096);
    if (*p == NULL)
        return 2;
    fill_garbage(*p, size);
    return 0;
}

static int copy_check(cu_dptr d, size_t n)
{
    return alloc_find(d, n) != NULL ? 0 : 1;        /* CUDA_ERROR_INVALID_VALUE */
}

int cuMemcpyHtoD_v2(cu_dptr dst, const void *src, size_t n)
{
    FAIL_POINT("cuMemcpyHtoD_v2");
    if (copy_check(dst, n) != 0) {
        fprintf(stderr, "ptxsim: a copy to the device runs outside its buffer\n");
        return 1;
    }
    memcpy((void *)(uintptr_t)dst, src, n);
    shadow_set(dst, n);
    return 0;
}

int cuMemcpyDtoH_v2(void *dst, cu_dptr src, size_t n)
{
    FAIL_POINT("cuMemcpyDtoH_v2");
    if (copy_check(src, n) != 0) {
        fprintf(stderr, "ptxsim: a copy from the device runs outside its buffer\n");
        return 1;
    }
    memcpy(dst, (const void *)(uintptr_t)src, n);
    return 0;
}

int cuMemcpyHtoDAsync_v2(cu_dptr dst, const void *src, size_t n, cu_ptr stream)
{
    (void)stream;
    FAIL_POINT("cuMemcpyHtoDAsync_v2");
    if (copy_check(dst, n) != 0) {
        fprintf(stderr, "ptxsim: a copy to the device runs outside its buffer\n");
        return 1;
    }
    memcpy((void *)(uintptr_t)dst, src, n);
    shadow_set(dst, n);
    return 0;
}

int cuMemcpyDtoHAsync_v2(void *dst, cu_dptr src, size_t n, cu_ptr stream)
{
    (void)stream;
    FAIL_POINT("cuMemcpyDtoHAsync_v2");
    if (copy_check(src, n) != 0) {
        fprintf(stderr, "ptxsim: a copy from the device runs outside its buffer\n");
        return 1;
    }
    memcpy(dst, (const void *)(uintptr_t)src, n);
    return 0;
}

int cuMemsetD32_v2(cu_dptr dst, unsigned value, size_t n)
{
    FAIL_POINT("cuMemsetD32_v2");
    if (copy_check(dst, 4 * n) != 0 || (dst & 3)) {
        fprintf(stderr, "ptxsim: a memset runs outside its buffer\n");
        return 1;
    }
    for (size_t i = 0; i < n; i++)
        ((uint32_t *)(uintptr_t)dst)[i] = value;
    shadow_set(dst, 4 * n);
    return 0;
}

int cuMemsetD32Async(cu_dptr dst, unsigned value, size_t n, cu_ptr stream)
{
    (void)stream;
    FAIL_POINT("cuMemsetD32Async");
    return cuMemsetD32_v2(dst, value, n);
}

int cuStreamCreate(cu_ptr *stream, unsigned flags)
{
    (void)flags;
    FAIL_POINT("cuStreamCreate");
    *stream = &g_stream_dummy;
    return 0;
}

int cuEventCreate(cu_ptr *event, unsigned flags)
{
    (void)flags;
    FAIL_POINT("cuEventCreate");
    *event = &g_event_dummy[g_events++ % 16];
    return 0;
}

int cuEventRecord(cu_ptr event, cu_ptr stream)
{
    (void)event;
    (void)stream;
    FAIL_POINT("cuEventRecord");
    return 0;
}

int cuEventSynchronize(cu_ptr event)
{
    (void)event;
    FAIL_POINT("cuEventSynchronize");
    return 0;
}

int cuLaunchKernel(cu_ptr fn, unsigned gx, unsigned gy, unsigned gz, unsigned bx, unsigned by, unsigned bz,
                   unsigned shared, cu_ptr stream, void **args, void **extra)
{
    const func_t *f = (const func_t *)fn;
    const double t0 = now_s();
    const long min_ms = env_long("PTXSIM_LAUNCH_MS", 0), rate = env_long("PTXSIM_KEYS_PER_S", 0);
    long nthreads = env_long("PTXSIM_THREADS", sysconf(_SC_NPROCESSORS_ONLN));
    pthread_t th[64];
    launch_t L;
    double want = (double)min_ms * 1e-3;

    (void)stream;
    (void)extra;
    if (env_long("PTXSIM_TRACE", 0))
        fprintf(stderr, "ptxsim: launch %s, %u blocks of %u\n", f->name, gx, bx);
    FAIL_POINT("cuLaunchKernel");
    if (gy != 1 || gz != 1 || by != 1 || bz != 1 || shared != 0 || gx == 0 || bx == 0 || bx > 1024) {
        fprintf(stderr, "ptxsim: launch shape not supported\n");
        return 1;
    }
    memset(&L, 0, sizeof L);
    L.f = f;
    L.nctaid = gx;
    L.ntid = bx;
    for (int i = 0; i < f->nparam; i++) {
        if (f->param[i].bits == 64)
            memcpy(&L.param[i], args[i], 8);
        else {
            uint32_t v;
            memcpy(&v, args[i], 4);
            L.param[i] = v;
        }
    }
    if (nthreads < 1)
        nthreads = 1;
    if (nthreads > 64)
        nthreads = 64;
    if ((unsigned long)nthreads > gx)
        nthreads = (long)gx;
    for (long i = 1; i < nthreads; i++)
        if (pthread_create(&th[i], NULL, launch_worker, &L) != 0)
            abort();
    (void)launch_worker(&L);
    for (long i = 1; i < nthreads; i++)
        pthread_join(th[i], NULL);

    pthread_mutex_lock(&g_lock);
    g_stat_launches++;
    g_stat_ins += L.ins;
    pthread_mutex_unlock(&g_lock);
    if (L.failed)
        return 719;                                 /* CUDA_ERROR_LAUNCH_FAILED */
    if (rate > 0 && strcmp(f->name, "mtv_test") != 0) {
        /* as long as a GPU of that speed would take: lanes x windows x keys per window */
        const char *w = getenv("PTXSIM_WINDOW_KEYS");
        const double per_window = w != NULL ? atof(w) : 4097.0;
        const double keys = (double)gx * bx * per_window * (double)(uint32_t)L.param[6];
        if (keys / (double)rate > want)
            want = keys / (double)rate;
    }
    sleep_s(want - (now_s() - t0));
    return 0;
}

int cuGetErrorName(int rc, const char **name)
{
    static const struct { int rc; const char *name; } names[] = {
        {1, "CUDA_ERROR_INVALID_VALUE"}, {2, "CUDA_ERROR_OUT_OF_MEMORY"}, {3, "CUDA_ERROR_NOT_INITIALIZED"},
        {100, "CUDA_ERROR_NO_DEVICE"}, {101, "CUDA_ERROR_INVALID_DEVICE"}, {200, "CUDA_ERROR_INVALID_IMAGE"},
        {500, "CUDA_ERROR_NOT_FOUND"}, {719, "CUDA_ERROR_LAUNCH_FAILED"}, {999, "CUDA_ERROR_UNKNOWN"},
    };

    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].rc == rc) {
            *name = names[i].name;
            return 0;
        }
    *name = NULL;
    return 1;
}

__attribute__((destructor)) static void ptxsim_exit(void)
{
    if (env_long("PTXSIM_STATS", 0))
        fprintf(stderr, "ptxsim: %llu launches, %llu instructions\n", g_stat_launches, g_stat_ins);
}
