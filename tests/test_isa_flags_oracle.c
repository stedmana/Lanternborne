/* SPDX-License-Identifier: GPL-3.0-or-later
 * A test oracle for the AOT lifter's x86 bit-manipulation instructions (Lantern Engine S5-30).
 *
 * The game's code uses BMI1 (ANDN, BEXTR, BLSI, BLSMSK, BLSR, TZCNT), LZCNT and POPCNT thousands of times (src/probe.c).
 * The AOT lifter (tools/recomp, FEX's IR) has to give each the x86 result AND the x86 flags; the flags are
 * where lifters go wrong (BLSMSK clears ZF, BEXTR defines only ZF, LZCNT/TZCNT set CF when the source is 0,
 * and each leaves other flags undefined). Lantern Engine keeps such a table in its ISA emulator
 * (src/isa_emulate.c, GPL-2.0-only, not copied: this file is written from the Intel SDM, vol. 2, and only the
 * idea of using the table as an oracle is Lantern's).
 *
 * What it holds: per instruction, the flags the SDM defines (Defined()) and a reference result and flags
 * (Reference()). Only defined flags may be compared; the rest are undefined and a lifter may leave anything.
 *
 * What it checks here: fixed vectors taken from the SDM's descriptions, and, on an x86-64 host whose CPU has
 * BMI1/LZCNT/POPCNT, the reference against the real instructions over 200 000 pseudo-random operands per
 * instruction and width (the oracle is then proven against silicon). On other hosts only the fixed vectors run.
 *
 * Use for the lifter: run the same operands through a lifted function per instruction (or the recomp's own
 * test harness, tools/recomp/tests) and compare result and (flags & Defined(kind)) with Reference().
 *
 *   cc -std=c11 -O2 -Wall -Wextra -Werror tests/test_isa_flags_oracle.c -o /tmp/isa_oracle && /tmp/isa_oracle
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { CF = 1u << 0, PF = 1u << 2, AF = 1u << 4, ZF = 1u << 6, SF = 1u << 7, OF = 1u << 11 };

typedef enum { ANDN, BEXTR, BLSI, BLSMSK, BLSR, LZCNT, TZCNT, POPCNT, KINDS } Kind;
static const char* const kNames[KINDS] = {"andn", "bextr", "blsi", "blsmsk", "blsr", "lzcnt", "tzcnt", "popcnt"};

/* The flags each instruction defines (SDM); every other status flag is undefined after it. */
static uint32_t Defined(Kind kind) {
    switch (kind) {
    case ANDN: return SF | ZF | CF | OF;   /* SF, ZF by result; CF, OF cleared */
    case BEXTR: return ZF | CF | OF;       /* ZF by result; CF, OF cleared */
    case BLSI: return SF | ZF | CF | OF;   /* SF, ZF by result; CF = source != 0; OF cleared */
    case BLSMSK: return SF | ZF | CF | OF; /* SF by result; CF = source == 0; ZF, OF cleared */
    case BLSR: return SF | ZF | CF | OF;   /* SF, ZF by result; CF = source == 0; OF cleared */
    case LZCNT:
    case TZCNT: return CF | ZF;            /* CF = source == 0; ZF = result == 0 */
    case POPCNT: return CF | PF | AF | ZF | SF | OF; /* ZF = source == 0; the others cleared */
    default: return 0;
    }
}

static int WidthAllowed(Kind kind, unsigned width) {
    if (kind == LZCNT || kind == TZCNT || kind == POPCNT) return width == 16 || width == 32 || width == 64;
    return width == 32 || width == 64; /* BMI1: 32 and 64 only */
}

static uint64_t Mask(unsigned width) { return width == 64 ? ~0ull : (1ull << width) - 1; }

/* The x86 result and flags (only Defined() bits are meaningful) of `kind` at `width` with operands a, b
 * (ANDN: ~a & b; BEXTR: a = source, b = control; the others: a = source). */
static uint64_t Reference(Kind kind, unsigned width, uint64_t a, uint64_t b, uint32_t* flags) {
    const uint64_t m = Mask(width), sign = 1ull << (width - 1);
    a &= m;
    b &= m;
    uint64_t r = 0;
    uint32_t f = 0;
    switch (kind) {
    case ANDN:
        r = ~a & b & m;
        f = (r == 0 ? ZF : 0) | (r & sign ? SF : 0);
        break;
    case BEXTR: {
        const unsigned start = (unsigned)(b & 0xff), length = (unsigned)(b >> 8 & 0xff);
        if (start < width && length != 0) {
            const unsigned take = length > width - start ? width - start : length;
            r = (a >> start) & (take == 64 ? ~0ull : (1ull << take) - 1);
        }
        f = r == 0 ? ZF : 0;
        break;
    }
    case BLSI:
        r = a & (0 - a) & m;
        f = (r == 0 ? ZF : 0) | (r & sign ? SF : 0) | (a != 0 ? CF : 0);
        break;
    case BLSMSK:
        r = (a ^ (a - 1)) & m;
        f = (r & sign ? SF : 0) | (a == 0 ? CF : 0);
        break;
    case BLSR:
        r = a & (a - 1) & m;
        f = (r == 0 ? ZF : 0) | (r & sign ? SF : 0) | (a == 0 ? CF : 0);
        break;
    case LZCNT:
        if (a == 0) r = width;
        else { r = 0; while (!(a & (sign >> r))) r++; }
        f = (a == 0 ? CF : 0) | (r == 0 ? ZF : 0);
        break;
    case TZCNT:
        if (a == 0) r = width;
        else { r = 0; while (!(a >> r & 1)) r++; }
        f = (a == 0 ? CF : 0) | (r == 0 ? ZF : 0);
        break;
    case POPCNT:
        for (uint64_t v = a; v; v &= v - 1) r++;
        f = a == 0 ? ZF : 0;
        break;
    default: break;
    }
    *flags = f & Defined(kind);
    return r;
}

static int failures;
static void Expect(Kind kind, unsigned width, uint64_t a, uint64_t b, uint64_t result, uint32_t flags) {
    uint32_t got_flags;
    const uint64_t got = Reference(kind, width, a, b, &got_flags);
    if (got != result || got_flags != flags) {
        printf("FAIL %s/%u (%#llx, %#llx): %#llx flags %#x, want %#llx flags %#x\n", kNames[kind], width,
               (unsigned long long)a, (unsigned long long)b, (unsigned long long)got, got_flags,
               (unsigned long long)result, flags);
        failures++;
    }
}

/* Vectors from the SDM's descriptions (vol. 2, the instruction pages). */
static void FixedVectors(void) {
    Expect(ANDN, 32, 0xf0f0f0f0, 0xffffffff, 0x0f0f0f0f, 0);
    Expect(ANDN, 64, ~0ull, 0x1234, 0, ZF);
    Expect(ANDN, 32, 0, 0x80000000, 0x80000000, SF);
    Expect(BEXTR, 32, 0x12345678, 0x0804, 0x67, 0);       /* start 4, length 8 */
    Expect(BEXTR, 32, 0x12345678, 0x0020, 0, ZF);         /* length 0 */
    Expect(BEXTR, 32, 0x12345678, 0x0820, 0, ZF);         /* start past the width */
    Expect(BEXTR, 64, ~0ull, 0xff38, 0xff, 0);            /* length clipped to the width */
    Expect(BLSI, 32, 0x00000018, 0, 0x8, CF);
    Expect(BLSI, 32, 0, 0, 0, ZF);                        /* CF = source != 0 */
    Expect(BLSI, 64, 1ull << 63, 0, 1ull << 63, SF | CF);
    Expect(BLSMSK, 32, 0x00000018, 0, 0xf, 0);            /* ZF cleared, never set */
    Expect(BLSMSK, 32, 0, 0, 0xffffffff, SF | CF);        /* CF = source == 0 */
    Expect(BLSMSK, 64, 1ull << 63, 0, ~0ull, SF);
    Expect(BLSR, 32, 0x00000018, 0, 0x10, 0);
    Expect(BLSR, 32, 0x00000010, 0, 0, ZF);
    Expect(BLSR, 32, 0, 0, 0, ZF | CF);                   /* 0 & (0 - 1) = 0 */
    Expect(BLSR, 64, 0xc000000000000000ull, 0, 1ull << 63, SF);
    Expect(LZCNT, 32, 0, 0, 32, CF);
    Expect(LZCNT, 32, 0x80000000, 0, 0, ZF);
    Expect(LZCNT, 16, 0x0001, 0, 15, 0);
    Expect(LZCNT, 64, 1, 0, 63, 0);
    Expect(TZCNT, 64, 0, 0, 64, CF);
    Expect(TZCNT, 32, 1, 0, 0, ZF);
    Expect(TZCNT, 16, 0x8000, 0, 15, 0);
    Expect(POPCNT, 64, 0, 0, 0, ZF);
    Expect(POPCNT, 32, 0xffffffff, 0, 32, 0);
    Expect(POPCNT, 16, 0x0101, 0, 2, 0);
}

static uint64_t next_random(uint64_t* state) { /* xorshift64* */
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545f4914f6cdd1dull;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>

/* The status flags into a register right after the instruction. pushfq writes below %rsp, where a leaf function
 * may keep locals (the SysV red zone, 128 bytes): step over it first. */
#define FLAGS_TO(reg) "leaq -128(%%rsp), %%rsp\n\tpushfq\n\tpopq " reg "\n\tleaq 128(%%rsp), %%rsp"

/* Runs the real instruction: result and the full status flags. 16-bit forms only for the counts. */
static uint64_t Hardware(Kind kind, unsigned width, uint64_t a, uint64_t b, uint32_t* flags) {
    uint64_t r = 0, rf = 0;
#define RUN64(insn) __asm__ volatile(insn " %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r), "=r"(rf) : "r"(a) : "cc")
#define RUN64B(insn) __asm__ volatile(insn " %3, %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r), "=r"(rf) : "r"(a), "r"(b) : "cc")
    if (width == 64) {
        switch (kind) {
        case ANDN: __asm__ volatile("andn %3, %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r), "=r"(rf) : "r"(a), "r"(b) : "cc"); break;
        case BEXTR: RUN64B("bextr"); break;
        case BLSI: RUN64("blsi"); break;
        case BLSMSK: RUN64("blsmsk"); break;
        case BLSR: RUN64("blsr"); break;
        case LZCNT: RUN64("lzcnt"); break;
        case TZCNT: RUN64("tzcnt"); break;
        case POPCNT: RUN64("popcnt"); break;
        default: break;
        }
    } else if (width == 32) {
        uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b, r32 = 0;
#define RUN32(insn) __asm__ volatile(insn " %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r32), "=r"(rf) : "r"(a32) : "cc")
        switch (kind) {
        case ANDN: __asm__ volatile("andn %3, %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r32), "=r"(rf) : "r"(a32), "r"(b32) : "cc"); break;
        case BEXTR: __asm__ volatile("bextr %3, %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r32), "=r"(rf) : "r"(a32), "r"(b32) : "cc"); break;
        case BLSI: RUN32("blsi"); break;
        case BLSMSK: RUN32("blsmsk"); break;
        case BLSR: RUN32("blsr"); break;
        case LZCNT: RUN32("lzcnt"); break;
        case TZCNT: RUN32("tzcnt"); break;
        case POPCNT: RUN32("popcnt"); break;
        default: break;
        }
        r = r32;
    } else {
        uint16_t a16 = (uint16_t)a, r16 = 0;
#define RUN16(insn) __asm__ volatile(insn " %2, %0\n\t" FLAGS_TO("%1") : "=&r"(r16), "=r"(rf) : "r"(a16) : "cc")
        switch (kind) {
        case LZCNT: RUN16("lzcnt"); break;
        case TZCNT: RUN16("tzcnt"); break;
        case POPCNT: RUN16("popcnt"); break;
        default: break;
        }
        r = r16;
    }
    *flags = (uint32_t)rf;
    return r;
}

static int HostHasInstructions(void) {
    unsigned eax, ebx, ecx, edx;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) || !(ebx & bit_BMI)) return 0;
    if (!__get_cpuid(0x80000001, &eax, &ebx, &ecx, &edx) || !(ecx & bit_LZCNT)) return 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(ecx & bit_POPCNT)) return 0;
    return 1;
}

static void AgainstHardware(void) {
    if (!HostHasInstructions()) {
        puts("isa oracle: this CPU lacks BMI1/LZCNT/POPCNT; the hardware comparison is skipped");
        return;
    }
    static const unsigned widths[] = {16, 32, 64};
    uint64_t state = 0x9e3779b97f4a7c15ull;
    long compared = 0;
    for (int kind = 0; kind < KINDS; ++kind) {
        for (unsigned w = 0; w < 3; ++w) {
            const unsigned width = widths[w];
            if (!WidthAllowed((Kind)kind, width)) continue;
            for (int i = 0; i < 200000; ++i) {
                uint64_t a = next_random(&state), b = next_random(&state);
                /* Edge operands more often than chance gives them: 0, one bit, all ones, small controls. */
                switch (i & 7) {
                case 0: a = 0; break;
                case 1: a = 1ull << (next_random(&state) % width); break;
                case 2: a = ~0ull; break;
                case 3: b &= 0xffff; break; /* BEXTR controls with start/length in range */
                case 4: b &= 0x7f7f; break;
                default: break;
                }
                uint32_t want, got;
                const uint64_t expected = Reference((Kind)kind, width, a, b, &want);
                const uint64_t actual = Hardware((Kind)kind, width, a, b, &got);
                got &= Defined((Kind)kind);
                if (expected != actual || want != got) {
                    if (failures < 20)
                        printf("FAIL %s/%u (%#llx, %#llx): reference %#llx flags %#x, CPU %#llx flags %#x\n",
                               kNames[kind], width, (unsigned long long)(a & Mask(width)),
                               (unsigned long long)(b & Mask(width)), (unsigned long long)expected, want,
                               (unsigned long long)actual, got);
                    failures++;
                }
                compared++;
            }
        }
    }
    printf("isa oracle: %ld operand sets compared with this CPU\n", compared);
}
#else
static void AgainstHardware(void) {
    (void)WidthAllowed; /* used by the x86-64 comparison only */
    (void)next_random;
    puts("isa oracle: not an x86-64 host; only the fixed vectors ran");
}
#endif

int main(void) {
    FixedVectors();
    AgainstHardware();
    if (failures) {
        printf("isa oracle: %d failure(s)\n", failures);
        return 1;
    }
    puts("isa oracle: ok");
    return 0;
}
