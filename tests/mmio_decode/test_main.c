/*
 * mmio_decode - does the trapped-MMIO instruction decoder service what the
 * XDK's device code emits, and refuse what it does not understand.
 *
 * This is testable without a device or a fault because the decoder only ever
 * reads instruction bytes at ctx->Rip and edits a CONTEXT. Point Rip at a
 * buffer of hand-encoded instructions and the whole thing is a pure function.
 *
 * The cases that matter are the ones where being wrong is silent: an
 * instruction length that leaves Rip mid-instruction, a 32-bit read that does
 * not clear the high half of the destination, flags that send a poll loop the
 * wrong way, and an unrecognised opcode reported as handled -- which steps
 * over an instruction nobody decoded and corrupts the guest with no message.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include "win32_compat.h"   /* CONTEXT from xbox_winnt.h (platform/veh_posix.c fills it) */
#endif

#include "mmio_decode.h"

static int failures;
#define CHECK(name, cond) \
    do { if (cond) {} else { printf("FAIL: %s\n", name); failures++; } } while (0)
#define CHECK_U64(name, got, want) \
    do { uint64_t g_=(uint64_t)(got), w_=(uint64_t)(want); \
         if (g_ == w_) {} else { \
            printf("FAIL: %s (got 0x%llX, want 0x%llX)\n", name, \
                   (unsigned long long)g_, (unsigned long long)w_); \
            failures++; } } while (0)

/* A device that just records what it was asked for. */
static struct {
    uint32_t off; uint64_t val; int size; int reads, writes;
    uint64_t next_read;
} dev;

static uint64_t t_read(void *d, uint32_t off, int size)
{
    (void)d; dev.off = off; dev.size = size; dev.reads++;
    return dev.next_read;
}
static void t_write(void *d, uint32_t off, uint64_t v, int size)
{
    (void)d; dev.off = off; dev.val = v; dev.size = size; dev.writes++;
}

/* Run one instruction. Returns what mmio_emulate returned; `code` is the
 * encoding, and Rip is expected to land exactly past it. */
static int run(const uint8_t *code, size_t len, CONTEXT *ctx)
{
    int r;
    memset(&dev, 0, sizeof dev);
    dev.next_read = 0;
    ctx->Rip = (DWORD64)(uintptr_t)code;
    r = mmio_emulate(ctx, 0x54, NULL, t_read, t_write);
    if (r) {
        uint64_t advanced = ctx->Rip - (DWORD64)(uintptr_t)code;
        if (advanced != len) {
            printf("FAIL: Rip advanced %llu, instruction is %llu bytes\n",
                   (unsigned long long)advanced, (unsigned long long)len);
            failures++;
        }
    }
    return r;
}

int main(void)
{
    CONTEXT ctx;
    printf("mmio_decode: running\n");
    memset(&ctx, 0, sizeof ctx);

    /* mov [rax], ecx  -- 89 08 */
    { const uint8_t c[] = { 0x89, 0x08 };
      ctx.Rcx = 0xDEADBEEF;
      CHECK("mov r/m,r handled", run(c, sizeof c, &ctx));
      CHECK_U64("mov r/m,r value", dev.val, 0xDEADBEEF);
      CHECK_U64("mov r/m,r size",  dev.size, 4);
      CHECK_U64("mov r/m,r offset", dev.off, 0x54); }

    /* mov [rax], cl   -- 88 08, byte sized */
    { const uint8_t c[] = { 0x88, 0x08 };
      ctx.Rcx = 0xAA;
      CHECK("mov r/m8,r8 handled", run(c, sizeof c, &ctx));
      CHECK_U64("mov r/m8 size", dev.size, 1); }

    /* mov ecx, [rax]  -- 8B 08. A 32-bit read must clear the high half; if it
     * does not, a register holding a stale 64-bit value reads back wrong. */
    { const uint8_t c[] = { 0x8B, 0x08 };
      ctx.Rcx = 0xFFFFFFFFFFFFFFFFULL;
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      dev.next_read = 0x12345678;
      CHECK("mov r,r/m handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("32-bit read clears high half", ctx.Rcx, 0x12345678ULL); }

    /* mov dword [rax], imm32 -- C7 00 EF BE AD DE */
    { const uint8_t c[] = { 0xC7, 0x00, 0xEF, 0xBE, 0xAD, 0xDE };
      CHECK("mov r/m,imm32 handled", run(c, sizeof c, &ctx));
      CHECK_U64("imm32 value", dev.val, 0xDEADBEEF); }

    /* movzx eax, byte [rax] -- 0F B6 00 */
    { const uint8_t c[] = { 0x0F, 0xB6, 0x00 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rax = 0xFFFFFFFFFFFFFFFFULL;
      dev.next_read = 0x00000091;
      CHECK("movzx r32,r/m8 handled",
            mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("movzx zero-extends", ctx.Rax, 0x91ULL); }

    /* test [rax], ecx -- 85 08. The whole point is the flags: a poll loop
     * spins on jz/jnz off this. */
    { const uint8_t c[] = { 0x85, 0x08 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rcx = 0x00000001; ctx.EFlags = 0;
      dev.next_read = 0x00000001;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK("test bit set -> ZF clear", (ctx.EFlags & 0x40) == 0);

      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      dev.next_read = 0x00000002;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK("test bit clear -> ZF set", (ctx.EFlags & 0x40) != 0); }

    /* cmp [rax], ecx -- 39 08. Equal sets ZF; below sets CF. */
    { const uint8_t c[] = { 0x39, 0x08 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rcx = 0x10; dev.next_read = 0x10; ctx.EFlags = 0;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK("cmp equal -> ZF", (ctx.EFlags & 0x40) != 0);
      CHECK("cmp equal -> no CF", (ctx.EFlags & 0x01) == 0);

      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rcx = 0x20; dev.next_read = 0x10;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK("cmp below -> CF", (ctx.EFlags & 0x01) != 0); }

    /* or [rax], ecx -- 09 08, and and [rax], ecx -- 21 08. Both are
     * read-modify-write: a device that only sees the write loses the bits it
     * already had. */
    { const uint8_t c[] = { 0x09, 0x08 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rcx = 0x0F; dev.next_read = 0xF0;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK_U64("or merges existing bits", dev.val, 0xFF);
      CHECK("or reads before writing", dev.reads == 1 && dev.writes == 1); }

    { const uint8_t c[] = { 0x21, 0x08 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      ctx.Rcx = 0x0F; dev.next_read = 0xFF;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK_U64("and masks existing bits", dev.val, 0x0F); }

    /* 66 prefix selects 16-bit, REX.W selects 64-bit. */
    { const uint8_t c[] = { 0x66, 0x89, 0x08 };
      ctx.Rcx = 0x1234;
      CHECK("66-prefixed handled", run(c, sizeof c, &ctx));
      CHECK_U64("66 prefix -> 2 bytes", dev.size, 2); }

    { const uint8_t c[] = { 0x48, 0x89, 0x08 };
      CHECK("REX.W handled", run(c, sizeof c, &ctx));
      CHECK_U64("REX.W -> 8 bytes", dev.size, 8); }

    /* disp8 and disp32 forms have to add to the length, or Rip lands inside
     * the instruction and the next decode is garbage.
     * mov [rax+0x10], ecx -- 89 48 10        (mod=01, disp8)
     * mov [rax+0x1000], ecx -- 89 88 00 10 00 00  (mod=10, disp32) */
    { const uint8_t c1[] = { 0x89, 0x48, 0x10 };
      CHECK("disp8 handled", run(c1, sizeof c1, &ctx)); }
    { const uint8_t c2[] = { 0x89, 0x88, 0x00, 0x10, 0x00, 0x00 };
      CHECK("disp32 handled", run(c2, sizeof c2, &ctx)); }
    /* SIB: mov [rax+rbx*1], ecx -- 89 0C 18 */
    { const uint8_t c3[] = { 0x89, 0x0C, 0x18 };
      CHECK("SIB handled", run(c3, sizeof c3, &ctx)); }

    /* ---- forms clang / gcc emit (native Linux build), and fixes ---- */
    /* cmp dword [rax], 5 -- 83 38 05: equal */
    { const uint8_t c[] = { 0x83, 0x38, 0x05 };
      memset(&dev, 0, sizeof dev); dev.next_read = 5;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.EFlags = 0;
      CHECK("cmp m,imm8 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("cmp m,imm8 length", ctx.Rip - (DWORD64)(uintptr_t)c, 3);
      CHECK("cmp m,imm8 equal -> ZF", (ctx.EFlags & 0x40) != 0);
      CHECK("cmp does not write", dev.writes == 0); }
    /* signed compare: cmp dword [rax], 1 with 0x80000000 -> OF set, SF clear (jl taken) */
    { const uint8_t c[] = { 0x83, 0x38, 0x01 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x80000000u;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.EFlags = 0;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK("cmp overflow -> OF", (ctx.EFlags & 0x800) != 0);
      CHECK("cmp overflow -> SF clear", (ctx.EFlags & 0x80) == 0); }
    /* and dword [rax], 0xFF -- 81 20 FF 00 00 00 */
    { const uint8_t c[] = { 0x81, 0x20, 0xFF, 0x00, 0x00, 0x00 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x1234;
      ctx.Rip = (DWORD64)(uintptr_t)c;
      CHECK("and m,imm32 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("and m,imm32 length", ctx.Rip - (DWORD64)(uintptr_t)c, 6);
      CHECK_U64("and m,imm32 value", dev.val, 0x34); }
    /* or byte [rax], 4 -- 80 08 04 */
    { const uint8_t c[] = { 0x80, 0x08, 0x04 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x01;
      ctx.Rip = (DWORD64)(uintptr_t)c;
      CHECK("or m8,imm8 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("or m8,imm8 value", dev.val, 0x05);
      CHECK_U64("or m8,imm8 size", dev.size, 1); }
    /* add dword [rax], -1 -- 83 00 FF */
    { const uint8_t c[] = { 0x83, 0x00, 0xFF };
      memset(&dev, 0, sizeof dev); dev.next_read = 10;
      ctx.Rip = (DWORD64)(uintptr_t)c;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK_U64("add m,imm8 sign-extends", dev.val, 9); }
    /* test byte [rax], 1 -- F6 00 01 (bit clear -> ZF) */
    { const uint8_t c[] = { 0xF6, 0x00, 0x01 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x02;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.EFlags = 0;
      CHECK("test m8,imm8 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("test m8,imm8 length", ctx.Rip - (DWORD64)(uintptr_t)c, 3);
      CHECK("test m8,imm8 -> ZF", (ctx.EFlags & 0x40) != 0); }
    /* test dword [rax], 0x100 -- F7 00 imm32; 66 F7 00 imm16 */
    { const uint8_t c[] = { 0xF7, 0x00, 0x00, 0x01, 0x00, 0x00 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x100;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.EFlags = 0;
      CHECK("test m,imm32 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("test m,imm32 length", ctx.Rip - (DWORD64)(uintptr_t)c, 6);
      CHECK("test m,imm32 -> ZF clear", (ctx.EFlags & 0x40) == 0); }
    { const uint8_t c[] = { 0x66, 0xF7, 0x00, 0x01, 0x00 };
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      CHECK("test m16,imm16 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("test m16,imm16 length", ctx.Rip - (DWORD64)(uintptr_t)c, 5); }
    /* cmp ecx, [rax] -- 3B 08: ecx - m */
    { const uint8_t c[] = { 0x3B, 0x08 };
      memset(&dev, 0, sizeof dev); dev.next_read = 7;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rcx = 3; ctx.EFlags = 0;
      CHECK("cmp r,m handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK("cmp r,m 3-7 -> CF", (ctx.EFlags & 0x01) != 0);
      CHECK_U64("cmp r,m leaves ecx", ctx.Rcx, 3); }
    /* add ecx, [rax] -- 03 08: 32-bit result clears the high half */
    { const uint8_t c[] = { 0x03, 0x08 };
      memset(&dev, 0, sizeof dev); dev.next_read = 2;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rcx = 0xFFFFFFFF00000005ULL;
      CHECK("add r,m handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("add r,m value", ctx.Rcx, 7); }
    /* movsx eax, byte [rax] -- 0F BE 00; movsx rax, word [rax] -- 48 0F BF 00 */
    { const uint8_t c[] = { 0x0F, 0xBE, 0x00 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x80;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rax = ~0ULL;
      CHECK("movsx r32,m8 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("movsx r32,m8 value", ctx.Rax, 0xFFFFFF80ULL); }
    { const uint8_t c[] = { 0x48, 0x0F, 0xBF, 0x00 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0x8000;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rax = 0;
      CHECK("movsx r64,m16 handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("movsx r64,m16 value", ctx.Rax, 0xFFFFFFFFFFFF8000ULL); }
    /* mov ah, [rax] -- 8A 20 (no REX: AH); 40 8A 20 (REX: SPL) */
    { const uint8_t c[] = { 0x8A, 0x20 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0xAB;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rax = 0x1111; ctx.Rsp = 0x2222;
      CHECK("mov ah,m handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("mov ah,m -> AH", ctx.Rax, 0xAB11);
      CHECK_U64("mov ah,m leaves rsp", ctx.Rsp, 0x2222); }
    { const uint8_t c[] = { 0x40, 0x8A, 0x20 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0xAB;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rax = 0x1111; ctx.Rsp = 0x2222;
      mmio_emulate(&ctx, 0x54, NULL, t_read, t_write);
      CHECK_U64("REX mov spl,m -> SPL", ctx.Rsp, 0x22AB); }
    /* mov eax, [moffs64] -- A1 + 8-byte address */
    { const uint8_t c[] = { 0xA1, 0, 0, 0x80, 0xFE, 0, 0, 0, 0 };
      memset(&dev, 0, sizeof dev); dev.next_read = 0xCAFEF00D;
      ctx.Rip = (DWORD64)(uintptr_t)c; ctx.Rax = ~0ULL;
      CHECK("mov eax,moffs handled", mmio_emulate(&ctx, 0x54, NULL, t_read, t_write));
      CHECK_U64("mov eax,moffs length", ctx.Rip - (DWORD64)(uintptr_t)c, 9);
      CHECK_U64("mov eax,moffs value", ctx.Rax, 0xCAFEF00DULL); }
    /* mov word [rax], 0x1234 -- 66 C7 00 34 12 (imm16, not imm32) */
    { const uint8_t c[] = { 0x66, 0xC7, 0x00, 0x34, 0x12 };
      CHECK("mov m16,imm16 handled", run(c, sizeof c, &ctx));
      CHECK_U64("mov m16,imm16 value", dev.val, 0x1234);
      CHECK_U64("mov m16,imm16 size", dev.size, 2); }
    /* mov qword [rax], -1 -- 48 C7 00 FF FF FF FF (sign-extended) */
    { const uint8_t c[] = { 0x48, 0xC7, 0x00, 0xFF, 0xFF, 0xFF, 0xFF };
      CHECK("mov m64,imm32 handled", run(c, sizeof c, &ctx));
      CHECK_U64("mov m64,imm32 sign-extends", dev.val, ~0ULL); }
    /* mov eax, [rcx*4 + disp32] -- 8B 04 8D disp32 (SIB without base) */
    { const uint8_t c[] = { 0x8B, 0x04, 0x8D, 0x00, 0x00, 0x80, 0xFE };
      CHECK("SIB no-base disp32 handled", run(c, sizeof c, &ctx)); }

    /* And the one that must fail. An unknown opcode reported as handled steps
     * over an instruction nobody decoded. */
    { const uint8_t c[] = { 0xF7, 0x18 };  /* neg dword [rax] */
      memset(&dev, 0, sizeof dev);
      ctx.Rip = (DWORD64)(uintptr_t)c;
      CHECK("unknown opcode refused",
            mmio_emulate(&ctx, 0x54, NULL, t_read, t_write) == 0);
      CHECK("refused leaves Rip alone", ctx.Rip == (DWORD64)(uintptr_t)c); }

    if (failures == 0) {
        printf("mmio_decode: ALL PASS\n");
        return 0;
    }
    printf("mmio_decode: %d FAILURE(S)\n", failures);
    return 1;
}
