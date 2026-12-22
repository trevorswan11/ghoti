// Generates the vectors for lib/support/tests/test_float80.cc from a real x87.
//
// Every result comes from the instruction the operation is named after, with the control word's
// default rounding, precision and masked exceptions. Operands and results are the bits in memory.
//
//     zig cc -target x86_64-linux-musl -static -O1 tools/gen_x87_vectors.c -o gen_x87_vectors
//     ./gen_x87_vectors > lib/support/tests/data/x87_vectors.inc    # on x86_64 Linux

#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t low;
    uint16_t high;
} __attribute__((packed)) f80;

static const f80 SPECIAL[] = {
    {0x0000000000000000, 0x0000}, // zeros
    {0x0000000000000000, 0x8000},
    {0x8000000000000000, 0x3fff}, // ones, and a neighbor
    {0x8000000000000000, 0xbfff},
    {0x8000000000000001, 0x3fff},
    {0xc000000000000000, 0xc000}, // -3
    {0x8000000000000000, 0x3ffe}, // a half
    {0xffffffffffffffff, 0x403d}, // the largest odd integers
    {0xffffffffffffffff, 0x403e},
    {0x0000000000000001, 0x0000}, // denormals
    {0x7fffffffffffffff, 0x8000},
    {0x8000000000000000, 0x0001}, // the smallest normal
    {0xffffffffffffffff, 0x7ffe}, // the largest finite values
    {0xffffffffffffffff, 0xfffe},
    {0x8000000000000000, 0x7fff}, // infinities
    {0x8000000000000000, 0xffff},
    {0xc000000000000000, 0xffff}, // quiet NaNs, the first the default one
    {0xc000000000000123, 0x7fff},
    {0xc000000000000123, 0xffff},
    {0x8000000000000001, 0x7fff}, // signaling NaNs
    {0xbfffffffffffffff, 0xffff},
    {0x8000000000000000, 0x0000}, // pseudo-denormals
    {0xc000000000000001, 0x8000},
    {0x4000000000000000, 0x3fff}, // unnormals
    {0x0000000000000000, 0xc000},
    {0x0000000000000000, 0x7fff}, // a pseudo-infinity
    {0x4000000000000001, 0xffff}, // a pseudo-NaN
};
enum {
    SPECIALS = sizeof SPECIAL / sizeof *SPECIAL,
    RANDOMS  = 200,
};

static uint64_t state = 0x9e3779b97f4a7c15;

static uint64_t next(void) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state * 0x2545f4914f6cdd1d;
}

// A normal value with its exponent within `spread` of `center`
static f80 random_near(int center, int spread) {
    f80 out;
    out.low = next();
    // Short significands make ties, which full ones almost never do
    if (next() % 3 == 0) { out.low &= ~0ull << (next() % 63); }
    out.low |= 1ull << 63;
    out.high = (uint16_t)(center - spread + (int)(next() % (uint64_t)(2 * spread + 1)));
    if (next() & 1) { out.high |= 0x8000; }
    return out;
}

static void
row(const char* op, uint16_t ah, uint64_t al, uint16_t bh, uint64_t bl, uint16_t rh, uint64_t rl) {
    printf("{Op::%s, 0x%04x, 0x%016llx, 0x%04x, 0x%016llx, 0x%04x, 0x%016llx},\n",
           op,
           ah,
           (unsigned long long)al,
           bh,
           (unsigned long long)bl,
           rh,
           (unsigned long long)rl);
}

#define BINARY(name, instruction)                                                 \
    static void name(f80 a, f80 b) {                                              \
        f80 r;                                                                    \
        memset(&r, 0, sizeof r);                                                  \
        __asm__ volatile("fninit\n fldt %1\n fldt %2\n" instruction "\n fstpt %0" \
                         : "=m"(r)                                                \
                         : "m"(a), "m"(b)                                         \
                         : "st", "st(1)", "cc", "ax");                            \
        row(#name, a.high, a.low, b.high, b.low, r.high, r.low);                  \
    }

BINARY(ADD, "faddp")
// `a - b` and `a / b`, spelled the way AT&T syntax reverses them
BINARY(SUB, "fsubrp")
BINARY(MUL, "fmulp")
BINARY(DIV, "fdivrp")
BINARY(REM, "fxch\n1: fprem\n fnstsw %%ax\n testb $4, %%ah\n jnz 1b\n fstp %%st(1)")

static void COMPARE(f80 a, f80 b) {
    uint8_t below, equal, unordered;
    __asm__ volatile("fninit\n fldt %4\n fldt %3\n fucomip %%st(1), %%st\n setb %0\n setz %1\n"
                     "setp %2\n fstp %%st(0)"
                     : "=q"(below), "=q"(equal), "=q"(unordered)
                     : "m"(a), "m"(b)
                     : "st", "st(1)", "cc");
    // Less, equal, greater, then unordered
    row("COMPARE", a.high, a.low, b.high, b.low, 0, unordered ? 3 : below ? 0 : equal ? 1 : 2);
}

static void SQRT(f80 a) {
    f80 r;
    __asm__ volatile("fninit\n fldt %1\n fsqrt\n fstpt %0" : "=m"(r) : "m"(a) : "st");
    row("SQRT", a.high, a.low, 0, 0, r.high, r.low);
}

static void round_with(const char* op, uint16_t control, f80 a) {
    f80 r;
    __asm__ volatile("fninit\n fldcw %2\n fldt %1\n frndint\n fstpt %0\n fninit"
                     : "=m"(r)
                     : "m"(a), "m"(control)
                     : "st");
    row(op, a.high, a.low, 0, 0, r.high, r.low);
}

static void to_floats(f80 a) {
    uint32_t single;
    uint64_t dbl;
    __asm__ volatile("fninit\n fldt %1\n fstps %0" : "=m"(single) : "m"(a) : "st");
    __asm__ volatile("fninit\n fldt %1\n fstpl %0" : "=m"(dbl) : "m"(a) : "st");
    row("TO_SINGLE", a.high, a.low, 0, 0, 0, single);
    row("TO_DOUBLE", a.high, a.low, 0, 0, 0, dbl);
}

static void to_int(f80 a) {
    uint64_t r;
    uint16_t status, control = 0x0f7f;
    __asm__ volatile("fninit\n fldcw %3\n fldt %2\n fistpll %0\n fnstsw %1\n fninit"
                     : "=m"(r), "=m"(status)
                     : "m"(a), "m"(control)
                     : "st");
    // The invalid flag, then the integer
    row("TO_I64", a.high, a.low, 0, 0, status & 1, r);
}

static void from_single(uint32_t bits) {
    f80 r;
    __asm__ volatile("fninit\n flds %1\n fstpt %0" : "=m"(r) : "m"(bits) : "st");
    row("FROM_SINGLE", 0, bits, 0, 0, r.high, r.low);
}

static void from_double(uint64_t bits) {
    f80 r;
    __asm__ volatile("fninit\n fldl %1\n fstpt %0" : "=m"(r) : "m"(bits) : "st");
    row("FROM_DOUBLE", 0, bits, 0, 0, r.high, r.low);
}

static void from_int(uint64_t bits) {
    f80 r;
    __asm__ volatile("fninit\n fildll %1\n fstpt %0" : "=m"(r) : "m"(bits) : "st");
    row("FROM_I64", 0, bits, 0, 0, r.high, r.low);
}

static void binary(f80 a, f80 b) {
    ADD(a, b);
    SUB(a, b);
    MUL(a, b);
    DIV(a, b);
    REM(a, b);
    COMPARE(a, b);
}

static void unary(f80 a) {
    SQRT(a);
    round_with("FLOOR", 0x077f, a);
    round_with("CEIL", 0x0b7f, a);
    round_with("TRUNC", 0x0f7f, a);
    to_floats(a);
    to_int(a);
}

int main(void) {
    printf("// Generated by tools/gen_x87_vectors.c on an x87; do not edit\n");
    for (int i = 0; i < SPECIALS; ++i) {
        for (int j = 0; j < SPECIALS; ++j) { binary(SPECIAL[i], SPECIAL[j]); }
        unary(SPECIAL[i]);
    }
    for (int i = 0; i < RANDOMS; ++i) {
        // Close together, where sums cancel and round, then where results leave the normal range
        binary(random_near(0x3fff, 66), random_near(0x3fff, 66));
        if (i % 4 == 0) { binary(random_near(0x2000, 70), random_near(0x1fc0, 70)); }
        if (i % 4 == 1) { binary(random_near(0x5fff, 8), random_near(0x6000, 8)); }
        if (i % 4 == 2) { binary(random_near(0x1fff, 40), random_near(0x5fff, 40)); }
        unary(random_near(0x3fff, 66));
        unary(random_near(0x3fff, 160)); // around the limits of a single
        unary(random_near(0x3bf0, 60));  // a double's denormals
    }

    static const uint32_t SINGLES[] = {0,
                                       0x80000000,
                                       1,
                                       0x007fffff,
                                       0x3f800001,
                                       0x7f7fffff,
                                       0x7f800000,
                                       0xff800000,
                                       0x7fc00001,
                                       0xff800001};
    static const uint64_t DOUBLES[] = {0,
                                       0x8000000000000000,
                                       1,
                                       0x000fffffffffffff,
                                       0x3ff0000000000001,
                                       0x7fefffffffffffff,
                                       0x7ff0000000000000,
                                       0xfff0000000000000,
                                       0x7ff8000000000001,
                                       0xfff0000000000001};
    static const uint64_t INTS[]    = {0, 1, ~0ull, 1ull << 63, ~0ull >> 1, 0x8000000000000001};
    for (unsigned i = 0; i < sizeof SINGLES / sizeof *SINGLES; ++i) { from_single(SINGLES[i]); }
    for (unsigned i = 0; i < sizeof DOUBLES / sizeof *DOUBLES; ++i) { from_double(DOUBLES[i]); }
    for (unsigned i = 0; i < sizeof INTS / sizeof *INTS; ++i) { from_int(INTS[i]); }
    for (int i = 0; i < 50; ++i) {
        from_single((uint32_t)next());
        from_double(next());
        from_int(next() >> (next() % 64));
    }
    return 0;
}
