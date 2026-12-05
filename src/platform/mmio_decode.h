/*
 * mmio_decode.h -- one x86-64 instruction decoder for trapped MMIO.
 *
 * A device whose registers need semantics cannot be plain memory: the reads
 * have to be answered and the writes have to be seen. The way that works here
 * is to leave the page PAGE_NOACCESS, catch the access in a vectored handler,
 * decode the faulting instruction, service it against the device model, and
 * step over it.
 *
 * That decoder existed twice before this file -- once in nv2a_mmio_hook.c and
 * once in apu_mmio_hook.c -- as the same opcode table written out against two
 * different pairs of accessors. This is the same logic with the accessors
 * passed in, so a third device does not need a third copy. The two originals
 * still carry their own and can move onto this whenever they are next touched.
 *
 * Header-only and static inline: one function, one caller per device, and a
 * library for it would be more build wiring than code.
 *
 * Windows and Linux x86-64 alike: on Linux the CONTEXT is the one
 * platform/veh_posix.c builds from the signal (xbox_winnt.h).
 *
 * The instructions covered are what compiled device and recompiled guest code
 * emit against registers, from MSVC, clang and gcc: moves both ways (incl. the
 * absolute-address moffs forms), the immediate forms, zero- and sign-extending
 * loads, the read-modify-write ALU forms (ADD OR AND SUB XOR) in both operand
 * directions and against an immediate, and the flag-setting forms a poll loop
 * is built from (CMP, TEST). Byte registers 4-7 without REX are AH CH DH BH.
 * Anything outside that set returns 0 rather than guessing: stepping over an
 * instruction that was not understood corrupts the guest silently, which is
 * far worse than a fault naming the opcode. Not covered: ADC / SBB, the unary
 * group (NOT NEG MUL DIV INC DEC), shifts, string ops, and XMM moves (the POSIX
 * CONTEXT carries no XMM file).
 *
 * The register-width rules, the AH..BH case and the moffs / MOVSX forms follow
 * upstream xboxrecomp's mmio_decode_x86_64.h (sp00nznet, MIT).
 */
#ifndef MMIO_DECODE_H
#define MMIO_DECODE_H

#include <stdint.h>
#include <string.h>

#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
#if defined(_WIN32)
#include <windows.h>
#else
#include "win32_compat.h"
#endif

/* Service one register access. dev is passed straight back to the callbacks. */
typedef uint64_t (*mmio_read_fn)(void *dev, uint32_t off, int size);
typedef void     (*mmio_write_fn)(void *dev, uint32_t off, uint64_t val, int size);

#define MMIO_CF 0x0001u
#define MMIO_PF 0x0004u
#define MMIO_ZF 0x0040u
#define MMIO_SF 0x0080u
#define MMIO_OF 0x0800u

static inline uint64_t *mmio_ctx_reg(PCONTEXT c, int reg)
{
    switch (reg & 0xF) {
    case 0:  return (uint64_t *)&c->Rax;   case 1:  return (uint64_t *)&c->Rcx;
    case 2:  return (uint64_t *)&c->Rdx;   case 3:  return (uint64_t *)&c->Rbx;
    case 4:  return (uint64_t *)&c->Rsp;   case 5:  return (uint64_t *)&c->Rbp;
    case 6:  return (uint64_t *)&c->Rsi;   case 7:  return (uint64_t *)&c->Rdi;
    case 8:  return (uint64_t *)&c->R8;    case 9:  return (uint64_t *)&c->R9;
    case 10: return (uint64_t *)&c->R10;   case 11: return (uint64_t *)&c->R11;
    case 12: return (uint64_t *)&c->R12;   case 13: return (uint64_t *)&c->R13;
    case 14: return (uint64_t *)&c->R14;   case 15: return (uint64_t *)&c->R15;
    default: return NULL;
    }
}

static inline uint64_t mmio_size_mask(int size)
{
    return size >= 8 ? ~0ULL : (1ULL << (size * 8)) - 1;
}

/* A register operand at a width. Without a REX prefix byte registers 4-7 are
 * AH, CH, DH and BH -- bits 15:8 of registers 0-3. */
static inline uint64_t mmio_reg_get(PCONTEXT c, int reg, int size, int has_rex)
{
    if (size == 1 && !has_rex && reg >= 4 && reg < 8)
        return (*mmio_ctx_reg(c, reg - 4) >> 8) & 0xFF;
    return *mmio_ctx_reg(c, reg) & mmio_size_mask(size);
}

/* x86-64 width rules: a 32-bit write zeroes bits 63:32, 8- and 16-bit writes
 * merge into what was there. */
static inline void mmio_reg_put(PCONTEXT c, int reg, uint64_t v, int size, int has_rex)
{
    uint64_t *r;
    if (size == 1 && !has_rex && reg >= 4 && reg < 8) {
        r = mmio_ctx_reg(c, reg - 4);
        *r = (*r & ~0xFF00ULL) | ((v & 0xFF) << 8);
        return;
    }
    r = mmio_ctx_reg(c, reg);
    if (size == 8)      *r = v;
    else if (size == 4) *r = v & 0xFFFFFFFFULL;
    else                *r = (*r & ~mmio_size_mask(size)) | (v & mmio_size_mask(size));
}

static inline int mmio_modrm_len(const uint8_t *ip, int rex_b)
{
    uint8_t modrm = *ip;
    int mod = (modrm >> 6) & 3;
    int rm  = (modrm & 7) | (rex_b ? 8 : 0);
    int len = 1;

    if (mod == 3) return 1;
    if ((rm & 7) == 4) {                            /* SIB    */
        len += 1;
        if (mod == 0 && (ip[1] & 7) == 5) len += 4; /* SIB, no base: disp32 */
    }
    if (mod == 0 && (rm & 7) == 5) len += 4;        /* disp32 / RIP+disp32 */
    else if (mod == 1) len += 1;
    else if (mod == 2) len += 4;
    return len;
}

/* A little-endian immediate of n bytes, sign-extended. */
static inline uint64_t mmio_imm(const uint8_t *p, int n)
{
    if (n == 1) return (uint64_t)(int64_t)(int8_t)p[0];
    if (n == 2) { int16_t v; memcpy(&v, p, 2); return (uint64_t)(int64_t)v; }
    { int32_t v; memcpy(&v, p, 4); return (uint64_t)(int64_t)v; }
}

static inline int mmio_parity_even(uint64_t v)
{
    v &= 0xFF; v ^= v >> 4; v ^= v >> 2; v ^= v >> 1;
    return !(v & 1);
}

/* ZF SF PF from a result; CF and OF as given. */
static inline void mmio_flags(PCONTEXT ctx, uint64_t result, int size, int cf, int of)
{
    ctx->EFlags &= ~(MMIO_CF | MMIO_PF | MMIO_ZF | MMIO_SF | MMIO_OF);
    result &= mmio_size_mask(size);
    if (result == 0)                            ctx->EFlags |= MMIO_ZF;
    if (result & (1ULL << (size * 8 - 1)))      ctx->EFlags |= MMIO_SF;
    if (mmio_parity_even(result))               ctx->EFlags |= MMIO_PF;
    if (cf)                                     ctx->EFlags |= MMIO_CF;
    if (of)                                     ctx->EFlags |= MMIO_OF;
}

/* Kept for callers of the older name: a logic-op result (CF as given, OF 0). */
static inline void mmio_set_flags(PCONTEXT ctx, uint64_t result, int size, int carry)
{
    mmio_flags(ctx, result, size, carry, 0);
}

/* The ALU ops by their /digit (and opcode >> 3): 0 ADD, 1 OR, 4 AND, 5 SUB,
 * 6 XOR, 7 CMP. 2 ADC and 3 SBB are refused. Sets the flags; *out is the
 * result to store (not stored for CMP). 0 = not an op we do. */
static inline int mmio_alu(PCONTEXT ctx, int op, uint64_t a, uint64_t b, int size, uint64_t *out)
{
    uint64_t m = mmio_size_mask(size), sign = 1ULL << (size * 8 - 1), r;
    a &= m; b &= m;
    switch (op) {
    case 0: r = (a + b) & m;
        mmio_flags(ctx, r, size, r < a, ((~(a ^ b) & (a ^ r)) & sign) != 0); break;
    case 5: case 7: r = (a - b) & m;
        mmio_flags(ctx, r, size, a < b, (((a ^ b) & (a ^ r)) & sign) != 0); break;
    case 1: r = a | b; mmio_flags(ctx, r, size, 0, 0); break;
    case 4: r = a & b; mmio_flags(ctx, r, size, 0, 0); break;
    case 6: r = a ^ b; mmio_flags(ctx, r, size, 0, 0); break;
    default: return 0;
    }
    *out = r;
    return 1;
}

/* 1 if the instruction at ctx->Rip was serviced and Rip advanced past it. */
static inline int mmio_emulate(PCONTEXT ctx, uint32_t off, void *dev,
                               mmio_read_fn rd, mmio_write_fn wr)
{
    const uint8_t *ip = (const uint8_t *)ctx->Rip;
    int prefix = 0, has66 = 0, has67 = 0, rex = 0, has_rex = 0;
    const uint8_t *op;
    int size, rex_w, rex_r, rex_b, mlen, reg;

    if (!rd || !wr)
        return 0;

    for (;;) {
        uint8_t b = ip[prefix];
        if (b == 0x66)                   { has66 = 1; has_rex = 0; prefix++; }
        else if (b == 0x67)              { has67 = 1; has_rex = 0; prefix++; }
        else if (b == 0xF2 || b == 0xF3 || b == 0xF0 ||
                 b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 ||
                 b == 0x64 || b == 0x65) { has_rex = 0; prefix++; }
        else if (b >= 0x40 && b <= 0x4F) { rex = b; has_rex = 1; prefix++; }
        else break;
        if (prefix > 14) return 0;
    }
    /* A legacy prefix after REX makes it not a REX prefix (reset above). */
    rex_w = has_rex && (rex & 0x08);
    rex_r = has_rex && (rex & 0x04);
    rex_b = has_rex && (rex & 0x01);

    op   = ip + prefix;
    size = rex_w ? 8 : (has66 ? 2 : 4);

    /* ALU r/m,r and r,r/m: 00-03 ADD, 08-0B OR, 20-23 AND, 28-2B SUB, 30-33 XOR, 38-3B CMP */
    if (op[0] <= 0x3B && (op[0] & 7) <= 3 && ((op[0] >> 3) & 7) != 2 && ((op[0] >> 3) & 7) != 3) {
        int alu = (op[0] >> 3) & 7, to_reg = (op[0] & 2) != 0;
        uint64_t mv, rv, res;
        if (!(op[0] & 1)) size = 1;
        if (((op[1] >> 6) & 3) == 3) return 0;      /* register operand: not ours */
        mlen = mmio_modrm_len(op + 1, rex_b);
        reg  = ((op[1] >> 3) & 7) | (rex_r ? 8 : 0);
        mv   = rd(dev, off, size);
        rv   = mmio_reg_get(ctx, reg, size, has_rex);
        if (to_reg) {
            mmio_alu(ctx, alu, rv, mv, size, &res);
            if (alu != 7) mmio_reg_put(ctx, reg, res, size, has_rex);
        } else {
            mmio_alu(ctx, alu, mv, rv, size, &res);
            if (alu != 7) wr(dev, off, res, size);
        }
        ctx->Rip += prefix + 1 + mlen;
        return 1;
    }

    switch (op[0]) {
    case 0x88: case 0x89:                            /* MOV r/m, r   (write) */
        if (op[0] == 0x88) size = 1;
        mlen = mmio_modrm_len(op + 1, rex_b);
        reg  = ((op[1] >> 3) & 7) | (rex_r ? 8 : 0);
        wr(dev, off, mmio_reg_get(ctx, reg, size, has_rex), size);
        ctx->Rip += prefix + 1 + mlen;
        return 1;

    case 0xC7: {                                     /* MOV r/m, imm16|32    */
        int isz = has66 ? 2 : 4;
        if ((op[1] >> 3) & 7) return 0;              /* /0 only              */
        mlen = mmio_modrm_len(op + 1, rex_b);
        wr(dev, off, mmio_imm(op + 1 + mlen, isz) & mmio_size_mask(size), size);
        ctx->Rip += prefix + 1 + mlen + isz;
        return 1;
    }

    case 0xC6:                                       /* MOV r/m8, imm8       */
        if ((op[1] >> 3) & 7) return 0;
        mlen = mmio_modrm_len(op + 1, rex_b);
        wr(dev, off, op[1 + mlen], 1);
        ctx->Rip += prefix + 1 + mlen + 1;
        return 1;

    case 0x8A: case 0x8B:                            /* MOV r, r/m   (read)  */
        if (op[0] == 0x8A) size = 1;
        mlen = mmio_modrm_len(op + 1, rex_b);
        reg  = ((op[1] >> 3) & 7) | (rex_r ? 8 : 0);
        mmio_reg_put(ctx, reg, rd(dev, off, size), size, has_rex);
        ctx->Rip += prefix + 1 + mlen;
        return 1;

    case 0xA0: case 0xA1: case 0xA2: case 0xA3: {    /* MOV AL/eAX <-> moffs */
        int asize = has67 ? 4 : 8;
        if (op[0] == 0xA0 || op[0] == 0xA2) size = 1;
        if (op[0] <= 0xA1) mmio_reg_put(ctx, 0, rd(dev, off, size), size, 1);
        else               wr(dev, off, mmio_reg_get(ctx, 0, size, 1), size);
        ctx->Rip += prefix + 1 + asize;
        return 1;
    }

    case 0x84: case 0x85: {                          /* TEST r/m, r          */
        uint64_t m, r;
        if (op[0] == 0x84) size = 1;
        mlen = mmio_modrm_len(op + 1, rex_b);
        reg  = ((op[1] >> 3) & 7) | (rex_r ? 8 : 0);
        m    = rd(dev, off, size);
        r    = mmio_reg_get(ctx, reg, size, has_rex);
        mmio_flags(ctx, m & r, size, 0, 0);
        ctx->Rip += prefix + 1 + mlen;
        return 1;
    }

    case 0x80: case 0x81: case 0x83: {               /* ALU r/m, imm         */
        int alu = (op[1] >> 3) & 7, isz;
        uint64_t m, res;
        if (alu == 2 || alu == 3) return 0;          /* ADC / SBB            */
        if (op[0] == 0x80) { size = 1; isz = 1; }
        else if (op[0] == 0x83) isz = 1;
        else isz = has66 ? 2 : 4;
        mlen = mmio_modrm_len(op + 1, rex_b);
        m    = rd(dev, off, size);
        mmio_alu(ctx, alu, m, mmio_imm(op + 1 + mlen, isz), size, &res);
        if (alu != 7) wr(dev, off, res, size);
        ctx->Rip += prefix + 1 + mlen + isz;
        return 1;
    }

    case 0xF6: case 0xF7: {                          /* TEST r/m, imm        */
        int digit = (op[1] >> 3) & 7, isz;
        uint64_t m;
        if (digit != 0 && digit != 1) return 0;      /* NOT NEG MUL DIV...   */
        if (op[0] == 0xF6) { size = 1; isz = 1; }
        else isz = has66 ? 2 : 4;
        mlen = mmio_modrm_len(op + 1, rex_b);
        m    = rd(dev, off, size);
        mmio_flags(ctx, m & mmio_imm(op + 1 + mlen, isz), size, 0, 0);
        ctx->Rip += prefix + 1 + mlen + isz;
        return 1;
    }

    case 0x0F:
        if (op[1] == 0xB6 || op[1] == 0xB7 ||        /* MOVZX r, r/m8|16     */
            op[1] == 0xBE || op[1] == 0xBF) {        /* MOVSX r, r/m8|16     */
            int s = (op[1] == 0xB6 || op[1] == 0xBE) ? 1 : 2;
            uint64_t v;
            mlen = mmio_modrm_len(op + 2, rex_b);
            reg  = ((op[2] >> 3) & 7) | (rex_r ? 8 : 0);
            v    = rd(dev, off, s) & mmio_size_mask(s);
            if (op[1] == 0xBE) v = (uint64_t)(int64_t)(int8_t)v;
            if (op[1] == 0xBF) v = (uint64_t)(int64_t)(int16_t)v;
            mmio_reg_put(ctx, reg, v, size, 1);
            ctx->Rip += prefix + 2 + mlen;
            return 1;
        }
        return 0;

    default:
        return 0;
    }
}

#endif /* _WIN32 || Linux x86-64 */
#endif /* MMIO_DECODE_H */
