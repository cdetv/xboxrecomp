/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#include "xbox_memory_layout.h"
#include "kernel.h"
#include "guest_vmem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#if !defined(_WIN32)
#include <unistd.h>   /* _exit */
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_TLS_ADDR_OFFSET     0x012C

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;
size_t g_xbox_map_size = 0;   /* 0 = same as RAM */

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}


void xbox_SetMapSize(size_t bytes)
{
    g_xbox_map_size = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
static void *g_mirror_views[XBOX_NUM_MIRRORS] = {0};

/* How many mirror views this run maps: XBOX_NUM_MIRRORS at 64 MB, fewer with more RAM, so the views
 * cover the same 1.75 GB of guest space (a devkit's 128 MB with 28 views reached 0xE8000000: the
 * extended-VMA tracker had nothing left above them and a title's address-space walk never ended). */
static int mirror_views(size_t ram)
{
    uint64_t n = ram ? (uint64_t)XBOX_NUM_MIRRORS * (64u * 1024u * 1024u) / ram : XBOX_NUM_MIRRORS;
    return n > XBOX_NUM_MIRRORS ? XBOX_NUM_MIRRORS : n < 1 ? 1 : (int)n;
}

/* The base view and its 28 mirrors occupy one contiguous span. Reserving that
 * span up front is what makes the mirrors placeable at all: each one sits at
 * base + N * 64 MB, and on a host that chose the base for us, those addresses
 * run through whatever the loader already owns. Placing them one at a time
 * means ~3 of 28 collide, and *which* three changes with ASLR. Claiming the
 * whole range first, then carving views out of ground we hold, removes the
 * question. */
static void *g_span_base = NULL;
static size_t g_span_size = 0;
static void *g_tiled_view = NULL;

/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. */
static void *g_contig_memory = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
static void *g_mcpx_memory = NULL;

/* Flash ROM. The console's 256 KB flash is mirrored through the top of the
 * address space, and the MCPX span above stops one page short of it -- so a
 * title that touches it faulted on an address that is perfectly ordinary on
 * hardware.
 *
 * The Xbox Dashboard does, from two directions at once: its XIP workers hash
 * 64 KB from 0xFF000000 (it verifies archives against digests), and its render
 * path writes to 0xFF000040. Both are hard faults today, and they kill the
 * process a few dozen lines after its first frame clears.
 *
 * Plain memory, like the other two apertures, and mapped for the same stated
 * reason: a read of zero is survivable, a fault is not. Zeros are not the
 * console's BIOS, so a digest taken over this will not match one taken over
 * real flash -- that is a separate question from whether the access should
 * fault, and this is the half that has an obviously right answer. */
#define XBOX_FLASH_BASE 0xFF000000u
#define XBOX_FLASH_SIZE (1u * 1024u * 1024u)
static void *g_flash_memory = NULL;
/* The contiguous window's backing section. It is a file mapping rather than
 * plain committed memory for one reason: the tiled aperture has to be a
 * second view of the very same bytes, and only a mapping can be mapped
 * twice. See the tiled aperture below for why that matters.
 */
static HANDLE g_contig_mapping = NULL;
/* How much of the tiled aperture can exist.
 *
 * Two ceilings, both below the mapped RAM size once that is large:
 *
 *   - it starts at 0xF0000000 in a 32-bit guest address space, so it can
 *     never reach past 0x100000000; and
 *   - the NV2A register aperture sits at 0xFD000000, which is where the
 *     window really ends on hardware.
 *
 * Asking for the full RAM size overlapped both and MapViewOfFileEx failed
 * with ERROR_INVALID_ADDRESS -- a warning at startup and then a fault on the
 * title's first surface write, with nothing connecting the two. */
/* How much guest address space is mapped.
 *
 * For anything that dereferences an address it read out of guest memory --
 * a descriptor pointer a device model follows, say. Those are attacker-ish
 * input in the only sense that matters here: the title can leave one
 * uninitialised, and 0xCCCCCCCC dereferenced is a crash in the runtime
 * rather than a fault the title would have taken. */
size_t xbox_GetMappedSize(void)
{
    return g_memory_size;
}

static size_t xbox_TiledApertureSize(void)
{
    uint64_t end = XBOX_NV2A_BASE < 0x100000000ULL
                 ? XBOX_NV2A_BASE : 0x100000000ULL;
    size_t max = (size_t)(end - XBOX_TILED_BASE);
    return g_memory_size < max ? g_memory_size : max;
}

static HANDLE g_nv2a_ack_thread = NULL;
static volatile LONG g_nv2a_ack_stop = 0;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * The same channel's pointers on the PFIFO side of the aperture.
 *
 * The USER area above is the window software writes through; PFIFO holds the
 * engine's own copy, and D3D reads it back on the path where the USER pointer
 * is not usable. The title's channel context switch saves and restores all
 * four of these as one block (DDS9 0x002FE2xx), which is what identifies them:
 *
 *   0x3240 CACHE1_DMA_PUT          0x3248 CACHE1_REF
 *   0x3244 CACHE1_DMA_GET          0x324C CACHE1_DMA_SUBROUTINE
 *
 * DMA_SUBROUTINE matters because it is not a flag: bits 31:1 are the offset
 * the engine returns to when a pushbuffer subroutine ends, and bit 0 says
 * whether one is running. DDS9's free-space calculation (sub_002F6CC0) reads
 * the USER GET first and falls back to this register's return offset when
 * that lands outside the ring -- i.e. "the GPU is off in a subroutine, so ask
 * where it will come back to". Zeroed RAM answers 0 to both, which is below
 * the ring base, and the free-space subtraction then goes negative and is
 * clamped to zero. The reserve wants 0x2000 bytes, gets 0, and spins.
 *
 * Not acknowledged here, only reported. DDS9 reads the USER pair and never
 * reaches the fallback, so every value in this block is zero for the one
 * title that was traced -- mirroring PUT to GET would be a guess dressed as
 * a handshake. The watchdog prints them so the next title to spin here is
 * diagnosed from data instead.
 */
#define NV2A_PFIFO_DMA_PUT        0x003240u
#define NV2A_PFIFO_DMA_GET        0x003244u
#define NV2A_PFIFO_REF            0x003248u
#define NV2A_PFIFO_DMA_SUBROUTINE 0x00324Cu

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
/*
 * AC'97 bus-master reset, modelled by trapping the write rather than by
 * clearing the bit afterwards.
 *
 * Each of the three DMA channels -- PCM In, PCM Out, Mic In -- has a one-byte
 * control register at NABM + 0x0B, and bit 1 is RR, "Reset Registers".
 * Software sets it and waits for the controller to clear it. DDS9 does that
 * inside DirectSoundCreate, and the wait is worth quoting because it is not a
 * poll:
 *
 *     mov  cl, [eax+0xFEC0010B]
 *     and  cl, 2
 *   L: test cl, cl
 *     jne  L
 *
 * MSVC hoisted the load out of the loop -- the pointer was not volatile -- so
 * the title reads the register exactly ONCE, a few instructions after writing
 * it, and spins forever on whatever that single read returned. On hardware
 * the reset has long completed by then.
 *
 * That rules out the NV2A_ACK approach. A thread that clears the bit
 * afterwards is racing a window a few instructions wide and gets only one
 * attempt; measured, it loses, and the title sits on a stale cl = 2 while the
 * register itself reads 0. The bit has to be clear at the moment of the read,
 * which means the write must never deposit it.
 *
 * So the page is PAGE_READONLY: reads run at full speed and see plain memory,
 * writes fault. The fault handler makes the page writable, single-steps the
 * faulting instruction, then masks RR out of the three control bytes and
 * re-protects. No instruction decoding, which matters because the write forms
 * a compiler emits here are not worth enumerating -- and being wrong about
 * one would corrupt a register rather than fail visibly.
 *
 * Only RR. Bit 0 is RPBM, run/pause bus master, which software owns.
 */
#define AC97_NABM_OFFSET  0x400000u   /* 0xFEC00000 within the MCPX aperture */
#define AC97_TRAP_BYTES   0x1000u
#define AC97_RR           0x02u

static void *g_ac97_page = NULL;      /* host address of the trapped page */
static void *g_ac97_veh  = NULL;
static RECOMP_TLS int s_ac97_stepping = 0;

static void ac97_clear_reset_bits(void)
{
    /* Every bus-master channel, not the three a PC AC'97 has.
     *
     * The generic controller has PCM In, PCM Out and Mic In at NABM +0x00,
     * +0x10 and +0x20; the MCPX has more, and DDS9 walks a table of channel
     * offsets rather than naming them. It reset the channel at +0x00 first
     * and then one at +0x60 -- which a three-entry list did not cover, so it
     * spun on the second exactly as it had on the first. Sweeping the whole
     * NABM block is both simpler and right: +0x0B is the control byte of
     * whatever channel lives there, and RR is the same bit in all of them. */
    uint32_t off;

    for (off = 0x10B; off < 0x180; off += 0x10) {
        volatile uint8_t *r = (volatile uint8_t *)((char *)g_ac97_page + off);
        if (*r & AC97_RR)
            *r = (uint8_t)(*r & ~AC97_RR);
    }
}

static LONG CALLBACK ac97_write_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    if (!g_ac97_page)
        return EXCEPTION_CONTINUE_SEARCH;

    /* Second half: the faulting write has now executed. Apply what the
     * controller would have done and close the page again. Thread-local,
     * because another thread must not mistake its own single-step for this
     * one -- and re-protecting from the wrong thread would strand this one
     * mid-step. */
    if (code == EXCEPTION_SINGLE_STEP && s_ac97_stepping) {
        s_ac97_stepping = 0;
        ac97_clear_reset_bits();
        VirtualProtect(g_ac97_page, AC97_TRAP_BYTES, PAGE_READONLY, &old);
        ep->ContextRecord->EFlags &= ~0x100u;   /* clear TF */
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_ac97_page
                && fault < (uintptr_t)g_ac97_page + AC97_TRAP_BYTES) {
            if (!VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                                PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_ac97_stepping = 1;
            ep->ContextRecord->EFlags |= 0x100u;   /* TF: step the write */
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* Arm the trap. Called once the MCPX aperture exists, and only alongside the
 * rest of RECOMP_AC97_READY: a title that never gets as far as resetting a
 * channel has nothing to gain from it, and the page fault costs something. */
static void ac97_arm_write_trap(void)
{
    DWORD old;

    if (!g_mcpx_memory || g_ac97_page)
        return;
    g_ac97_page = (char *)g_mcpx_memory + AC97_NABM_OFFSET;
    /* First, so it runs before the game target's own crash reporter, which
     * would otherwise print the write as an access violation. */
    g_ac97_veh = AddVectoredExceptionHandler(1, ac97_write_veh);
    if (!g_ac97_veh
            || !VirtualProtect(g_ac97_page, AC97_TRAP_BYTES,
                               PAGE_READONLY, &old)) {
        if (g_ac97_veh) {
            RemoveVectoredExceptionHandler(g_ac97_veh);
            g_ac97_veh = NULL;
        }
        g_ac97_page = NULL;
        fprintf(stderr, "  AC97: could not arm the bus-master write trap;"
                        " a channel reset will spin\n");
        return;
    }
    fprintf(stderr, "  AC97: bus-master writes trapped at 0x%08X"
                    " (channel reset completes on write)\n",
            XBOX_MCPX_BASE + AC97_NABM_OFFSET);
}

/*
 * Command words the DSP stub completes instantly. A bring-up probe, not a
 * model.
 *
 * The GP and EP DSPs in src/apu are stubs -- effects bypass, encode
 * passthrough -- and a stub that never completes is worse for a title than
 * one that completes at once, because the title cannot get past it at all.
 * DDS9 posts a command and waits for the DSP to clear it:
 *
 *     mov  [ebx], 3            ; ebx = scratch + 0x810
 *   L: cmp  dword [ebx], 0
 *     jne  L
 *
 * Unlike the AC'97 reset bit, this one re-reads every iteration, so clearing
 * it from here is a race this side wins rather than loses.
 *
 * Why an environment variable rather than a registration API: the word's
 * address is reached as *(*(*(this+8)+0x10)) + 0x810 from an object with no
 * global anchor, and the APU never sees that address directly -- it reaches
 * the block through the scatter-gather descriptors the title programmed. So
 * the honest fix is for the GP stub to follow those descriptors, which is DSP
 * work. This exists to answer, in one run and without that work, whether
 * completing the command is in fact all the title is waiting for.
 *
 * RECOMP_DSP_ACK=0x804A8810[,...] -- up to 8 words, zeroed whenever non-zero.
 */
#define XBOX_MAX_DSP_ACK 8
static uint32_t g_dsp_ack[XBOX_MAX_DSP_ACK];
static int g_dsp_ack_count = 0;

static void dsp_ack_init(void)
{
    const char *spec = getenv("RECOMP_DSP_ACK");
    char buf[128], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_dsp_ack_count < XBOX_MAX_DSP_ACK; ) {
        unsigned long va = strtoul(q, &end, 0);
        if (end == q)
            break;
        g_dsp_ack[g_dsp_ack_count++] = (uint32_t)va;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_dsp_ack_count)
        fprintf(stderr, "  DSP ack: %d command word(s) will be completed"
                        " immediately\n", g_dsp_ack_count);
}

static int fence_readable(uint32_t va, uint32_t bytes);  /* defined below */

/* Hold a guest global at a value. A bring-up probe, like the DSP ack.
 *
 * There is exactly one reason this exists: to answer "is the title waiting on
 * this?" in one run, before spending a day making the thing that would set it
 * honestly. It is not a fix and must not be mistaken for one -- whatever it
 * holds, nothing in the guest is producing, so the state it fakes is
 * inconsistent with everything downstream of it by construction.
 *
 * RECOMP_POKE=0x30F234:1,0x30F238:1
 */
#define XBOX_MAX_POKE 8
static struct { uint32_t va, value; } g_poke[XBOX_MAX_POKE];
static int g_poke_count;

static void poke_init(void)
{
    const char *spec = getenv("RECOMP_POKE");
    char buf[192], *q, *end;

    if (!spec || !*spec)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (q = buf; *q && g_poke_count < XBOX_MAX_POKE; ) {
        unsigned long va = strtoul(q, &end, 0);
        unsigned long val = 0;
        if (end == q)
            break;
        if (*end == ':')
            val = strtoul(end + 1, &end, 0);
        g_poke[g_poke_count].va    = (uint32_t)va;
        g_poke[g_poke_count].value = (uint32_t)val;
        g_poke_count++;
        q = (*end == ',') ? end + 1 : end;
    }
    if (g_poke_count)
        fprintf(stderr, "  POKE: holding %d guest global(s) -- bring-up probe,"
                        " not a fix\n", g_poke_count);
}

static void poke_tick(void)
{
    int i;

    for (i = 0; i < g_poke_count; i++) {
        if (!fence_readable(g_poke[i].va, 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_poke[i].va + g_memory_offset);
            if (*w != g_poke[i].value)
                *w = g_poke[i].value;
        }
    }
}

static void dsp_ack_tick(void)
{
    int i;

    for (i = 0; i < g_dsp_ack_count; i++) {
        /* fence_readable rather than a bare bounds test: these land in the
         * contiguous window, which a plain size check against the main map
         * rejects. */
        if (!fence_readable(g_dsp_ack[i], 4))
            continue;
        {
            volatile uint32_t *w = (volatile uint32_t *)
                ((uintptr_t)g_dsp_ack[i] + g_memory_offset);
            if (*w)
                *w = 0;
        }
    }
}

static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

static void *g_mcpx_regs = NULL;
/* Set when the APU's registers are unmapped so they can be routed to the
 * emulated APU. Once that happens they are no longer plain memory, and the
 * counter ticking below must leave them alone -- writing through the pointer
 * faults, and the emulated APU owns those registers anyway. */
static int g_apu_mmio_trapped = 0;

/*
 * GPU completion fences the title waits on in guest memory rather than in the
 * aperture. See xbox_Nv2aMirrorFence in the header for why this is the same
 * acknowledgement the NV2A_ACK table makes, and why the address has to be
 * followed through the device struct instead of being a constant.
 */
#define XBOX_MAX_FENCE_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t put_off;
    uint32_t get_ptr_off;
} g_fence_mirrors[XBOX_MAX_FENCE_MIRRORS];
static int g_fence_mirror_count = 0;

int xbox_Nv2aMirrorFence(uint32_t device_ptr_va,
                         uint32_t put_off, uint32_t get_ptr_off)
{
    if (g_fence_mirror_count >= XBOX_MAX_FENCE_MIRRORS)
        return -1;
    g_fence_mirrors[g_fence_mirror_count].device_ptr_va = device_ptr_va;
    g_fence_mirrors[g_fence_mirror_count].put_off = put_off;
    g_fence_mirrors[g_fence_mirror_count].get_ptr_off = get_ptr_off;
    g_fence_mirror_count++;
    fprintf(stderr, "  NV2A fence mirror: device at 0x%08X,"
            " PUT +0x%X -> *(GET +0x%X)\n",
            device_ptr_va, put_off, get_ptr_off);
    return 0;
}
/* A guest address is usable only once the window is mapped and it lands
 * inside it; the chain is followed fresh every poll because the title may not
 * have built it yet. */
static int fence_readable(uint32_t va, uint32_t bytes)
{
    /* Page zero is unmapped, so the bound is the first mapped page rather than
     * just "not null": the device pointer is zero until the title creates the
     * device, and this thread polls from before that. Rejecting only 0 let
     * dev + get_ptr_off through as 0x34 and faulted on the very first tick. */
    if (g_memory_base == NULL || va < XBOX_FS_BASE)
        return 0;
    /* The contiguous window is mapped separately and sits far above the main
     * range, so a size check against g_memory_size rejects it. The fence a
     * title waits on is exactly the kind of block that lives there --
     * MmAllocateContiguousMemory is where a GPU-written semaphore comes
     * from -- so a chain ending in that window has to be followed, not
     * discarded. */
    if (va >= XBOX_CONTIG_BASE
            && (uint64_t)va + bytes <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)
        return g_contig_memory != NULL;
    return (size_t)va + bytes <= g_memory_size;
}

/*
 * Two counters inside the device, one of which the GPU owns.
 *
 * D3D's swap throttle is a pair: the title bumps "frames submitted" itself and
 * waits for "frames completed", which on hardware only the GPU moves. The Xbox
 * dashboard's is exactly that, at guest 0x000AF121 --
 *
 *     eax = [esi+0x2518]        ; completed
 *     ecx = [esi+0x2B60]        ; submitted
 *     ecx = ecx - eax
 *     if (ecx < 2) proceed      ; else spin on a 400-iteration delay loop
 *
 * -- and with nothing moving completed it spins there forever once two frames
 * are outstanding. That delay loop was 99.8 million of the dashboard's calls,
 * against 35 thousand for the next function down.
 *
 * This differs from xbox_Nv2aFrameCounter, which advances a counter on a 60 Hz
 * clock, in the way that matters for this pair: a free-running counter can
 * pass submitted, and then submitted - completed underflows to about four
 * billion, which is >= 2, and the spin never ends again. Mirroring cannot do
 * that, because completed is only ever whatever submitted already is.
 *
 * It is also simply true here. The pushbuffer is executed at submit, so by the
 * time the title asks whether the frame is finished, it is.
 */
#define XBOX_MAX_COUNTER_MIRRORS 4

static struct {
    uint32_t device_ptr_va;
    uint32_t src_off, dst_off;
} g_counter_mirrors[XBOX_MAX_COUNTER_MIRRORS];
static int g_counter_mirror_count = 0;

int xbox_Nv2aMirrorCounter(uint32_t device_ptr_va,
                           uint32_t src_off, uint32_t dst_off)
{
    if (g_counter_mirror_count >= XBOX_MAX_COUNTER_MIRRORS)
        return -1;
    g_counter_mirrors[g_counter_mirror_count].device_ptr_va = device_ptr_va;
    g_counter_mirrors[g_counter_mirror_count].src_off = src_off;
    g_counter_mirrors[g_counter_mirror_count].dst_off = dst_off;
    g_counter_mirror_count++;
    fprintf(stderr, "  NV2A counter mirror: device at 0x%08X,"
            " +0x%X -> +0x%X\n", device_ptr_va, src_off, dst_off);
    return 0;
}

static void counter_mirrors_tick(void)
{
    for (int i = 0; i < g_counter_mirror_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_counter_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_counter_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_counter_mirrors[i].src_off, 4)
                || !fence_readable(dev + g_counter_mirrors[i].dst_off, 4))
            continue;
        {
            volatile uint32_t *dst =
                (volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].dst_off)
                                      + g_memory_offset);
            uint32_t src =
                *(volatile uint32_t *)((uintptr_t)(dev + g_counter_mirrors[i].src_off)
                                       + g_memory_offset);
            if (*dst != src)
                *dst = src;
        }
    }
}

/*
 * Frame counters the title polls to pace itself.
 *
 * D3D keeps a swap count inside the device and bumps it once per presented
 * frame; a title that wants to wait a frame reads it and spins until it moves.
 * Wreckless does exactly that at guest 0x000DC5E0 -- "loop while the counter
 * has advanced by less than 2" -- so a counter that never moves is not a
 * dropped frame, it is a hang with a full asset load behind it.
 *
 * Nothing here presents, so nothing would ever move it. Advancing it on a
 * clock is what makes the wait terminate, and 60 Hz is the rate the title
 * expects the display to run at. Followed through the device pointer for the
 * same reason the fence is: the device is allocated at runtime.
 */
#define XBOX_MAX_FRAME_COUNTERS 4
#define XBOX_FRAME_PERIOD_MS    16      /* ~60 Hz */

static struct {
    uint32_t device_ptr_va;
    uint32_t counter_off;
} g_frame_counters[XBOX_MAX_FRAME_COUNTERS];
static int   g_frame_counter_count = 0;
static DWORD g_frame_counter_last_ms = 0;

int xbox_Nv2aFrameCounter(uint32_t device_ptr_va, uint32_t counter_off)
{
    if (g_frame_counter_count >= XBOX_MAX_FRAME_COUNTERS)
        return -1;
    g_frame_counters[g_frame_counter_count].device_ptr_va = device_ptr_va;
    g_frame_counters[g_frame_counter_count].counter_off   = counter_off;
    g_frame_counter_count++;
    fprintf(stderr, "  Frame counter: device at 0x%08X, count +0x%X @ %d Hz\n",
            device_ptr_va, counter_off, 1000 / XBOX_FRAME_PERIOD_MS);
    return 0;
}

/* A real swap happened: advance every registered counter, and remember when.
 *
 * The timer below exists for a title nothing presents for. Once the
 * pushbuffer executor is actually running flips, the timer is the wrong
 * clock and an actively harmful one: Half-Life 2's loader paces its intro on
 * this count, so a 62 Hz timer against an executor managing a fraction of a
 * frame per second ran the video forward in virtual time far faster than it
 * could be drawn. Only every few hundredth frame was ever presented, each one
 * sampled part way through its own decode -- which looks exactly like a
 * stalling, blocky video rather than a clock running away.
 */
static DWORD g_frame_counter_flip_ms;

void xbox_Nv2aFrameCounterFlip(void)
{
    int i;

    g_frame_counter_flip_ms = GetTickCount();
    if (!g_frame_counter_flip_ms)
        g_frame_counter_flip_ms = 1;          /* 0 means "never" */
    for (i = 0; i < g_frame_counter_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
            continue;
        *(volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                               + g_memory_offset) += 1;
    }
}

static void frame_counters_tick(void)
{
    DWORD now = GetTickCount();
    int i;

    if (!g_frame_counter_count)
        return;
    if (g_frame_counter_last_ms
            && (now - g_frame_counter_last_ms) < XBOX_FRAME_PERIOD_MS)
        return;
    /* Something is presenting: let it drive the count instead. Two seconds,
     * because the executor's flips are not evenly spaced and a title that
     * genuinely stops presenting still has to be got moving again. */
    if (g_frame_counter_flip_ms && (now - g_frame_counter_flip_ms) < 2000) {
        g_frame_counter_last_ms = now;
        return;
    }
    g_frame_counter_last_ms = now;

    for (i = 0; i < g_frame_counter_count; i++) {
        uint32_t dev;

        if (!fence_readable(g_frame_counters[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_frame_counters[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_frame_counters[i].counter_off, 4))
            continue;
        *(volatile uint32_t *)((uintptr_t)(dev + g_frame_counters[i].counter_off)
                               + g_memory_offset) += 1;
    }
}

/* GPU-time waits. D3D waits for a fence by spinning on the GPU-time word
 * (D3D_BlockOnTime), which on a PC keeps a whole core at 100% for as long as
 * the GPU is behind -- every frame. A title's own wait can sleep here instead:
 * read the generation, test the word, wait while the generation is the one it
 * read. fence_mirrors_tick bumps it (after writing the word) and wakes the
 * sleepers, so a sleeper sees a new time as soon as a spinner would have. */
static volatile LONG s_fence_gen;
#ifdef _WIN32
#pragma comment(lib, "synchronization.lib")   /* WaitOnAddress */
#endif
/* WaitOnAddress / WakeByAddress*: Windows' own, on Linux a futex
 * (platform/win32_compat.c). Elsewhere the waits below fall back to sleeps. */
#if defined(_WIN32) || defined(__linux__)
#define XBOX_HAVE_WAIT_ON_ADDRESS 1
#endif

uint32_t xbox_Nv2aFenceGeneration(void)
{
    return (uint32_t)s_fence_gen;
}

void xbox_Nv2aWaitFence(uint32_t seen, DWORD ms)
{
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
    WaitOnAddress((volatile VOID *)&s_fence_gen, &seen, sizeof seen, ms);
#else
    if ((uint32_t)s_fence_gen == seen)
        Sleep(ms ? 1 : 0);
#endif
}

static void fence_mirrors_tick(void)
{
    int moved = 0;

    /* Once the pushbuffer executor runs fences itself, the GPU time is the
     * last fence it actually reached, not the last one submitted: copying
     * the submitted time told the title the GPU was done with commands still
     * waiting in the ring, and it rewrote memory they read (Conker's fur
     * shells patch one recorded pushbuffer in place per shell, so most of
     * them drew with another shell's texture). Without the executor the
     * submitted time is all there is. */
    extern int nv2a_pb_exec_semaphore(uint32_t *value);
    uint32_t executed;
    int from_exec = nv2a_pb_exec_semaphore(&executed);

    for (int i = 0; i < g_fence_mirror_count; i++) {
        uint32_t dev, get_ptr;

        if (!fence_readable(g_fence_mirrors[i].device_ptr_va, 4))
            continue;
        dev = *(volatile uint32_t *)((uintptr_t)g_fence_mirrors[i].device_ptr_va
                                     + g_memory_offset);
        if (!fence_readable(dev + g_fence_mirrors[i].get_ptr_off, 4)
                || !fence_readable(dev + g_fence_mirrors[i].put_off, 4))
            continue;
        get_ptr = *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].get_ptr_off)
                                         + g_memory_offset);
        if (!fence_readable(get_ptr, 4))
            continue;
        {
            volatile uint32_t *fence =
                (volatile uint32_t *)((uintptr_t)get_ptr + g_memory_offset);
            uint32_t put = from_exec ? executed :
                *(volatile uint32_t *)((uintptr_t)(dev + g_fence_mirrors[i].put_off)
                                       + g_memory_offset);
            if (*fence != put) {
                *fence = put;
                moved = 1;
            }
        }
    }
    if (moved) {
        InterlockedIncrement(&s_fence_gen);
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
        WakeByAddressAll((PVOID)&s_fence_gen);
#endif
    }
}

static int s_nv2a_trace = 0;
/* The per-kick DMA_PUT and PCRTC_START lines: only with RECOMP_NV2A_TRACE
 * itself. RECOMP_PB_EXEC (a built-in default) arms the poll above too, and
 * with it these lines were ~150 unbuffered writes a second from the GPU
 * thread, ~5% of it in Conker's Spooky mansion (2026-10-16). */
static int s_nv2a_trace_lines = 0;

/* The display framebuffer, as reported by AvSetDisplayMode. Checksummed once a
 * second so a run can answer the only question that matters before building a
 * presenter: is the guest putting pixels anywhere at all, and do they change
 * from frame to frame. */
static uint32_t s_fb_va, s_fb_pitch, s_fb_height = 480;

void xbox_SetDisplayFramebuffer(uint32_t fb_va, uint32_t pitch)
{
    s_fb_va = fb_va;
    s_fb_pitch = pitch;
}

/* Where the title last said its framebuffer is, for anything that wants to read
 * guest pixels directly. There was only a setter, so every such reader carried
 * its own hardcoded address instead -- and a title that moves its framebuffer
 * (which is most of them, once it owns one) left that constant pointing at
 * uninitialised memory. A dump taken there is not empty, it is noise, which
 * reads as "the title drew garbage" rather than "you read the wrong page".
 *
 * This is the resolved address, not the physical one AvSetDisplayMode states:
 * the caller resolves before storing, because a physical framebuffer address
 * read directly lands in the loaded image. Getting that wrong is the same bug
 * twice over -- once in the probe below, once in a caller of this. */
uint32_t xbox_GetDisplayFramebuffer(uint32_t *pitch)
{
    if (pitch)
        *pitch = s_fb_pitch;
    return s_fb_va;
}

static void framebuffer_probe_tick(void)
{
    static DWORD last_ms;
    static uint32_t last_sum;
    DWORD now = GetTickCount();
    uint32_t sum = 0, nonzero = 0, i, n;
    const uint32_t *p;

    if (!s_nv2a_trace || !s_fb_va || !s_fb_pitch)
        return;
    if (last_ms && (now - last_ms) < 1000)
        return;
    last_ms = now;
    if ((size_t)s_fb_va + s_fb_pitch * s_fb_height > g_memory_size)
        return;
    p = (const uint32_t *)((uintptr_t)s_fb_va + g_memory_offset);
    n = (s_fb_pitch * s_fb_height) / 4;
    for (i = 0; i < n; i++) {
        sum = sum * 33u + p[i];
        if (p[i]) nonzero++;
    }
    fprintf(stderr, "  [FB] 0x%08X sum=%08X nonzero=%u/%u %s\n",
            s_fb_va, sum, nonzero, n,
            sum != last_sum ? "CHANGED" : "same");
    last_sum = sum;
    fflush(stderr);
}

/* A vblank the timer thread raised (kernel_bridge.c) and the title has not
 * acknowledged yet.
 *
 * Clearing the interrupt registers on sight is right for interrupts nothing
 * raises, but the vblank is raised, and this loop runs flat out: it cleared
 * PMC_INTR_0's PCRTC bit in the few microseconds between the timer thread
 * setting it and D3D's DPC reading it, so the DPC found nothing and the
 * vblank went uncounted. Conker's D3D counted about 110 of every 300.
 *
 * So the vblank bits are held while the timer thread is delivering, until the
 * title acknowledges -- PCRTC_INTR_0 is write-1-to-clear, and D3D writes 1.
 * The timer thread writes the vblank bit together with NV2A_VBLANK_RAISED; a
 * plain write of 1 replaces that marker, which is how the acknowledgement is
 * seen in plain memory. The hold also ends when the timer thread finishes the
 * delivery, or at its deadline.
 *
 * ponytail: a title that acknowledges by writing back what it read keeps the
 * marker and spins until the deadline on every vblank -- slow, not hung. */
#define NV2A_PMC_INTR_0_OFS      0x000100u
#define NV2A_PMC_INTR_PCRTC_BIT  (1u << 24)
#define NV2A_PCRTC_INTR_0_OFS    0x600100u
#define NV2A_VBLANK_RAISED       0x80000000u
extern volatile LONG64 g_nv2a_vblank_hold_until_ms;

static int nv2a_vblank_held(volatile uint32_t *regs)
{
    LONG64 until = InterlockedCompareExchange64(&g_nv2a_vblank_hold_until_ms,
                                                0, 0);
    uint32_t pcrtc = *(volatile uint32_t *)((char *)regs + NV2A_PCRTC_INTR_0_OFS);
    return until && (pcrtc & NV2A_VBLANK_RAISED)
        && (LONG64)GetTickCount64() < until;
}

/* One pass over the handshake tables. intr_regs = 0 leaves PGRAPH's
 * interrupt bits alone -- PGRAPH_INTR and its bit in PMC_INTR_0 -- because a
 * software-method trap is being delivered and they are its. Everything else
 * still has to be acknowledged meanwhile: D3D's DPC spins until a vblank's
 * PMC_INTR_0 bit clears, and holding all of PMC_INTR_0 left the timer thread
 * stuck in that DPC, never getting to the trap (run 109).
 *
 * Returns how many registers it cleared; each clear bumps s_ack_gen and wakes
 * the titles sleeping in xbox_Nv2aWaitHandshake. */
static volatile LONG s_ack_gen;

static int nv2a_handshake_pass(volatile uint32_t *regs, int intr_regs)
{
    int cleared = 0;

    for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
        uint32_t mask = NV2A_ACK[i].busy_mask;
        uint32_t v = *r;
        if (!(v & mask))
            continue;
        if (!intr_regs && NV2A_ACK[i].offset == 0x400100u)   /* PGRAPH_INTR */
            continue;
        if (!intr_regs && NV2A_ACK[i].offset == NV2A_PMC_INTR_0_OFS)
            mask &= ~(1u << 12);                             /* PGRAPH */
        /* Read, then ask about the hold, then clear only if the register
         * still holds what was read: the timer thread sets the hold before
         * it raises the bits, so a vblank raised after the read is either
         * seen as held or makes the exchange fail. */
        if (NV2A_ACK[i].offset == NV2A_PMC_INTR_0_OFS
            && nv2a_vblank_held(regs))
            mask &= ~NV2A_PMC_INTR_PCRTC_BIT;
        if (NV2A_ACK[i].offset == NV2A_PCRTC_INTR_0_OFS
            && nv2a_vblank_held(regs))
            mask = 0;
        if ((v & mask)
            && InterlockedCompareExchange((volatile LONG *)r,
                                          (LONG)(v & ~mask), (LONG)v) == (LONG)v)
            cleared++;
    }
    for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
        volatile uint32_t *r =
            (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
        if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
            *r |= NV2A_IDLE[i].idle_mask;
        }
    }
    if (cleared) {
        InterlockedIncrement(&s_ack_gen);
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
        WakeByAddressAll((PVOID)&s_ack_gen);
#endif
    }
    return cleared;
}

/*
 * RECOMP_TURN_PROFILE=<seconds>: who waits on whom, game or executor.
 *
 * A sampling profile shows each thread on its own: the game in D3D's PFB
 * flush 83% of the time and this thread idle a third of the time. Taken
 * together those say both wait at once for at least a fifth of it, but not
 * when or why. This says it directly. The ack thread publishes what it is
 * doing (a phase) and times its executed segments; a sampler thread reads that
 * phase together with the handshake bits the other side is spinning on, once
 * a millisecond, so every sample is one moment seen from both sides.
 *
 * Read-only: nothing here changes what any thread does. Off unless set.
 */
enum { TURN_TOP, TURN_EXEC, TURN_IDLE, TURN_YIELD, TURN_SWM, TURN_PHASES };
static const char *const TURN_PHASE_NAME[TURN_PHASES] = {
    "handshakes", "executing", "idle (no new PUT)", "yield after exec",
    "waiting on a trap"
};
static int s_turn_on;
static volatile LONG s_turn_phase;
static LARGE_INTEGER s_turn_freq;

/* Written by the ack thread only, read by the sampler as running totals. */
static struct {
    uint64_t exec_n, exec_ticks, exec_bytes;
    uint64_t exec_hist[6];            /* <0.25, <1, <4, <16, <50, >=50 ms */
    uint64_t idle_n;
    uint64_t flush_after_exec, flush_after_idle, flush_in_swm;
    uint64_t kick_n, kick_ticks;      /* flush answered -> PUT seen moved */
    uint64_t swm_n, swm_ticks;
    /* The same trap round trips by software method code (param & 31). */
    uint64_t swm_code_n[32], swm_code_ticks[32];
} s_turn;

extern void kernel_pgraph_swm_profile(int on);
extern void kernel_pgraph_swm_stats(uint32_t code, unsigned long long *n,
                                    unsigned long long *wake_ticks,
                                    unsigned long long *run_ticks);

static uint64_t turn_now(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}

static double turn_ms(uint64_t ticks)
{
    return (double)ticks * 1000.0 / (double)s_turn_freq.QuadPart;
}

static DWORD WINAPI turn_sampler_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    double every = atof(getenv("RECOMP_TURN_PROFILE"));
    /* [phase][game in flush][vblank DPC waiting][PUT ahead of GET] */
    static uint32_t joint[TURN_PHASES][2][2][2];
    uint64_t t0 = turn_now(), prev_hist[6] = {0};
    uint64_t prev_exec_n = 0, prev_exec_ticks = 0, prev_exec_bytes = 0;
    uint64_t prev_idle_n = 0, prev_fe = 0, prev_fi = 0, prev_fs = 0;
    uint64_t prev_kick_n = 0, prev_kick_ticks = 0, prev_swm_n = 0;
    uint64_t prev_swm_ticks = 0;
    uint64_t prev_code_n[32] = {0}, prev_code_ticks[32] = {0};
    unsigned long long prev_k_n[32] = {0}, prev_k_wake[32] = {0};
    unsigned long long prev_k_run[32] = {0};

    if (every < 1.0)
        every = 20.0;
    for (;;) {
        uint32_t flush = *(volatile uint32_t *)((char *)regs + 0x100410);
        uint32_t pmc   = *(volatile uint32_t *)((char *)regs + 0x000100);
        uint32_t put   = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
        uint32_t get   = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
        LONG ph = s_turn_phase;
        uint64_t now;
        double secs;

        if (ph < 0 || ph >= TURN_PHASES)
            ph = TURN_TOP;
        joint[ph][(flush >> 16) & 1][(pmc >> 24) & 1][put != get]++;
        Sleep(1);
        now = turn_now();
        secs = turn_ms(now - t0) / 1000.0;
        if (secs < every)
            continue;

        {
            uint32_t total = 0, by_phase[TURN_PHASES] = {0};
            uint32_t flush_by[TURN_PHASES] = {0}, vbl_by[TURN_PHASES] = {0};
            uint32_t ahead_by[TURN_PHASES] = {0};
            uint32_t flush_all = 0, vbl_all = 0;
            uint64_t en = s_turn.exec_n - prev_exec_n;
            uint64_t kn = s_turn.kick_n - prev_kick_n;
            uint64_t sn = s_turn.swm_n - prev_swm_n;
            int p, f, v, a;

            for (p = 0; p < TURN_PHASES; p++)
                for (f = 0; f < 2; f++)
                    for (v = 0; v < 2; v++)
                        for (a = 0; a < 2; a++) {
                            uint32_t c = joint[p][f][v][a];
                            total += c;
                            by_phase[p] += c;
                            if (f) { flush_by[p] += c; flush_all += c; }
                            if (v) { vbl_by[p] += c; vbl_all += c; }
                            if (a) ahead_by[p] += c;
                        }
            if (!total)
                total = 1;
            fprintf(stderr, "[TURN] %.1f s window, %u samples\n", secs, total);
            fprintf(stderr, "[TURN] executor phase     share  | game in flush"
                    " | vblank DPC waiting | PUT ahead of GET\n");
            for (p = 0; p < TURN_PHASES; p++)
                fprintf(stderr, "[TURN]   %-20s %5.1f%% | %5.1f%%        |"
                        " %5.1f%%             | %5.1f%%\n",
                        TURN_PHASE_NAME[p], 100.0 * by_phase[p] / total,
                        100.0 * flush_by[p] / total, 100.0 * vbl_by[p] / total,
                        100.0 * ahead_by[p] / total);
            fprintf(stderr, "[TURN]   %-20s %5.1f%% | %5.1f%%        |"
                    " %5.1f%%\n", "all", 100.0, 100.0 * flush_all / total,
                    100.0 * vbl_all / total);
            fprintf(stderr, "[TURN] segments: %llu (%.1f/s), mean %.2f ms,"
                    " %.1f KB each; ms <0.25:%llu <1:%llu <4:%llu <16:%llu"
                    " <50:%llu >=50:%llu\n",
                    (unsigned long long)en, en / secs,
                    en ? turn_ms(s_turn.exec_ticks - prev_exec_ticks) / en : 0.0,
                    en ? (s_turn.exec_bytes - prev_exec_bytes) / 1024.0 / en : 0.0,
                    (unsigned long long)(s_turn.exec_hist[0] - prev_hist[0]),
                    (unsigned long long)(s_turn.exec_hist[1] - prev_hist[1]),
                    (unsigned long long)(s_turn.exec_hist[2] - prev_hist[2]),
                    (unsigned long long)(s_turn.exec_hist[3] - prev_hist[3]),
                    (unsigned long long)(s_turn.exec_hist[4] - prev_hist[4]),
                    (unsigned long long)(s_turn.exec_hist[5] - prev_hist[5]));
            fprintf(stderr, "[TURN] idle passes %llu; flushes answered: after"
                    " exec %llu, after idle %llu, in trap wait %llu; flush ->"
                    " new PUT %llu x mean %.3f ms; trap waits %llu, %.1f ms"
                    " total\n",
                    (unsigned long long)(s_turn.idle_n - prev_idle_n),
                    (unsigned long long)(s_turn.flush_after_exec - prev_fe),
                    (unsigned long long)(s_turn.flush_after_idle - prev_fi),
                    (unsigned long long)(s_turn.flush_in_swm - prev_fs),
                    (unsigned long long)kn,
                    kn ? turn_ms(s_turn.kick_ticks - prev_kick_ticks) / kn : 0.0,
                    (unsigned long long)sn,
                    turn_ms(s_turn.swm_ticks - prev_swm_ticks));
            {
                /* Executor cheap wins, step 1: what a trap costs by code.
                 * "round trip" is the executor's wait from posting to being
                 * handed back; "wake" the timer thread's delay before it
                 * starts on it; "handler" the ISR + DPC it then runs (what
                 * a hook on the executor thread would still have to do). */
                int c, any = 0;
                for (c = 0; c < 32; c++) {
                    uint64_t cn = s_turn.swm_code_n[c] - prev_code_n[c];
                    unsigned long long kn2, kw, kr;
                    unsigned long long dn, dw, dr;
                    if (!cn)
                        continue;
                    kernel_pgraph_swm_stats((uint32_t)c, &kn2, &kw, &kr);
                    dn = kn2 - prev_k_n[c];
                    dw = kw - prev_k_wake[c];
                    dr = kr - prev_k_run[c];
                    if (!any)
                        fprintf(stderr, "[TURN] traps by code (per second;"
                                " round trip / wake / handler, mean us each):\n");
                    any = 1;
                    fprintf(stderr, "[TURN]   code %X: %6.1f/s, %6.1f us round"
                            " trip, %6.1f us wake, %6.1f us handler, %.1f ms"
                            " a second\n", c, cn / secs,
                            turn_ms(s_turn.swm_code_ticks[c] - prev_code_ticks[c])
                                * 1000.0 / cn,
                            dn ? turn_ms(dw) * 1000.0 / dn : 0.0,
                            dn ? turn_ms(dr) * 1000.0 / dn : 0.0,
                            turn_ms(s_turn.swm_code_ticks[c]
                                    - prev_code_ticks[c]) / secs);
                    prev_code_n[c] = s_turn.swm_code_n[c];
                    prev_code_ticks[c] = s_turn.swm_code_ticks[c];
                    prev_k_n[c] = kn2; prev_k_wake[c] = kw;
                    prev_k_run[c] = kr;
                }
            }
            fflush(stderr);

            memset(joint, 0, sizeof joint);
            memcpy(prev_hist, s_turn.exec_hist, sizeof prev_hist);
            prev_exec_n = s_turn.exec_n; prev_exec_ticks = s_turn.exec_ticks;
            prev_exec_bytes = s_turn.exec_bytes; prev_idle_n = s_turn.idle_n;
            prev_fe = s_turn.flush_after_exec; prev_fi = s_turn.flush_after_idle;
            prev_fs = s_turn.flush_in_swm;
            prev_kick_n = s_turn.kick_n; prev_kick_ticks = s_turn.kick_ticks;
            prev_swm_n = s_turn.swm_n; prev_swm_ticks = s_turn.swm_ticks;
            t0 = turn_now();
        }
    }
    return 0;
}

static void turn_exec_done(uint64_t t0, uint32_t bytes)
{
    uint64_t d = turn_now() - t0;
    double ms = turn_ms(d);
    int b = ms < 0.25 ? 0 : ms < 1 ? 1 : ms < 4 ? 2 : ms < 16 ? 3
          : ms < 50 ? 4 : 5;
    s_turn.exec_n++;
    s_turn.exec_ticks += d;
    s_turn.exec_bytes += bytes;
    s_turn.exec_hist[b]++;
}

static volatile uint32_t *s_ack_regs;

/* Executor idle sleep (RECOMP_EXEC_SLEEP, header). The executor ended every
 * pass with Sleep(0) and its waits with SwitchToThread; with a core to spare
 * both return at once, so it spun at ~90% of a core while the title had
 * nothing for it (GitHub issue 11, 2026-11-01). Now a pass that did nothing
 * sleeps up to 1 ms on s_exec_bell, and what brings work rings it: a title's
 * handshake wait (xbox_Nv2aWaitHandshake), a vblank raise and a finished
 * software-method trap (kernel_bridge.c). The 1 ms cap keeps the jobs that run
 * on the pass clock (KeTickCount, frame counters) going, and bounds anything
 * that does not ring. Stays awake meanwhile: while a vblank is raised (D3D's
 * DPC spins until this thread clears it) and between a flush answered for
 * a kick and that kick's DMA_PUT (the title writes it right after, unrung).
 * Only once a title waits through xbox_Nv2aWaitHandshake: before that
 * nothing would wake the executor for a kick, so it spins as it did. */
static volatile LONG s_exec_bell;
static volatile LONG s_exec_rung;           /* a title waits through us */
static volatile LONG s_kick_armed;          /* a DMA_PUT write is coming */
static volatile LONG s_kick_from;           /* DMA_PUT before it */
static int s_exec_sleep = -1;
static struct {                             /* RECOMP_EXEC_SLEEP_LOG=1 */
    LONG passes, sleeps, hot_vblank, hot_kick, kick_late;
} s_exec_stat;

static int exec_sleep_on(void)
{
    if (s_exec_sleep < 0) {
        const char *e = getenv("RECOMP_EXEC_SLEEP");
        s_exec_sleep = !(e && *e == '0');
    }
    return s_exec_sleep;
}

void xbox_Nv2aRing(void)
{
    InterlockedIncrement(&s_exec_bell);
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
    WakeByAddressSingle((PVOID)&s_exec_bell);
#endif
}

void xbox_Nv2aWaitHandshake(volatile uint32_t *reg, uint32_t mask,
                            int kick_follows)
{
    if (!exec_sleep_on() || !s_ack_regs) {
        while (*reg & mask)
            ;
        return;
    }
    if (kick_follows) {
        InterlockedExchange(&s_kick_from, (LONG)*(volatile uint32_t *)
                            ((char *)s_ack_regs + NV2A_USER_DMA_PUT));
        InterlockedExchange(&s_kick_armed, 1);
    }
    InterlockedExchange(&s_exec_rung, 1);
    xbox_Nv2aRing();
    {
        /* Spin briefly first: an executor already awake (in a trap wait, say:
         * D3D's trap handler flushes ~40 times a frame in busy scenes) answers
         * within microseconds, and a sleep's wake-up costs 20-50 us each. */
        LARGE_INTEGER f, t, end;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t);
        end.QuadPart = t.QuadPart + f.QuadPart / 10000;      /* 100 us */
        while (*reg & mask) {
            YieldProcessor();
            QueryPerformanceCounter(&t);
            if (t.QuadPart >= end.QuadPart)
                break;
        }
    }
    for (;;) {
        LONG gen = s_ack_gen;
        if (!(*reg & mask))
            return;
        xbox_Nv2aRing();
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
        WaitOnAddress((volatile VOID *)&s_ack_gen, &gen, sizeof gen, 2);
#else
        Sleep(0);
#endif
    }
}

void xbox_Nv2aAnswerVblank(void)
{
    volatile LONG *pmc;
    uint32_t v;

    if (!s_ack_regs || s_exec_sleep <= 0)
        return;
    pmc = (volatile LONG *)((char *)s_ack_regs + NV2A_PMC_INTR_0_OFS);
    v = (uint32_t)*pmc;
    if (!(v & NV2A_PMC_INTR_PCRTC_BIT) || nv2a_vblank_held(s_ack_regs))
        return;
    InterlockedCompareExchange(pmc, (LONG)(v & ~NV2A_PMC_INTR_PCRTC_BIT),
                               (LONG)v);
}

static int exec_vblank_raised(volatile uint32_t *regs)
{
    return (*(volatile uint32_t *)((char *)regs + NV2A_PMC_INTR_0_OFS)
            & NV2A_PMC_INTR_PCRTC_BIT) != 0;
}

/* A wait loop's pause (flip release, software-method trap): sleep until rung,
 * at most 1 ms; `bell` = s_exec_bell read before the loop's tests. */
static void exec_pause(volatile uint32_t *regs, LONG bell)
{
    if (!exec_sleep_on() || !s_exec_rung || exec_vblank_raised(regs)) {
        SwitchToThread();
        return;
    }
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
    WaitOnAddress((volatile VOID *)&s_exec_bell, &bell, sizeof bell, 1);
#else
    Sleep(1);
#endif
}

/* The end of a main-loop pass; worked = it executed or cleared something. */
static void exec_pass_end(volatile uint32_t *regs, LONG bell, int worked)
{
    static LARGE_INTEGER freq;
    static LONGLONG kick_since, report_at;
    static int log = -1;
    LARGE_INTEGER now;

    if (!exec_sleep_on() || !s_exec_rung) {
        Sleep(0);  /* yield; the waiter is spinning on another core */
        return;
    }
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        log = getenv("RECOMP_EXEC_SLEEP_LOG") != NULL;
    }
    s_exec_stat.passes++;
    if (log) {
        QueryPerformanceCounter(&now);
        if (!report_at)
            report_at = now.QuadPart + freq.QuadPart * 10;
        else if (now.QuadPart >= report_at) {
            report_at = now.QuadPart + freq.QuadPart * 10;
            fprintf(stderr, "[EXEC] 10 s: %ld passes, %ld slept, awake for a"
                    " vblank %ld, for a kick %ld (%ld kicks not seen in 2 ms)\n",
                    (long)s_exec_stat.passes, (long)s_exec_stat.sleeps,
                    (long)s_exec_stat.hot_vblank, (long)s_exec_stat.hot_kick,
                    (long)s_exec_stat.kick_late);
            fflush(stderr);
            memset(&s_exec_stat, 0, sizeof s_exec_stat);
        }
    }
    if (worked) {
        kick_since = 0;
        return;                       /* straight into the next pass */
    }
    if (exec_vblank_raised(regs)) {
        s_exec_stat.hot_vblank++;
        SwitchToThread();
        return;
    }
    if (s_kick_armed) {
        uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
        if (put == (uint32_t)s_kick_from) {
            QueryPerformanceCounter(&now);
            if (!kick_since)
                kick_since = now.QuadPart;
            if (now.QuadPart - kick_since < freq.QuadPart / 500) {
                s_exec_stat.hot_kick++;
                SwitchToThread();
                return;
            }
            s_exec_stat.kick_late++;
            InterlockedExchange(&s_kick_armed, 0);
        } else {
            /* It came after this pass read DMA_PUT: go and run it. */
            InterlockedExchange(&s_kick_armed, 0);
            kick_since = 0;
            return;
        }
    }
    kick_since = 0;
    s_exec_stat.sleeps++;
#ifdef XBOX_HAVE_WAIT_ON_ADDRESS
    WaitOnAddress((volatile VOID *)&s_exec_bell, &bell, sizeof bell, 1);
#else
    Sleep(1);
#endif
}

/* The pushbuffer executor reached a NOP with a parameter: a PGRAPH
 * software-method trap (kernel_bridge.c, kernel_pgraph_swm_tick). Like the
 * GPU, it stops until the driver has handled it. It runs on this thread, so
 * the handshakes have to go on while it waits -- D3D's handler ends in a
 * PFB flush that spins until bit 16 of 0x100410 is cleared, which is this
 * thread's job. A trap the timer thread has not taken up within two seconds
 * is withdrawn, so a stalled timer thread slows the executor instead of
 * hanging it. Never code 5: D3D's handler only sets the event its
 * D3D_BlockOnTime then waits for without a time limit, so a withdrawn one
 * froze the title for good (Conker, a PC under heavy load, 2026-12-22).
 * RECOMP_SWM_DROP5=1: withdrawn as before (test). */
void xbox_Nv2aSoftwareMethod(uint32_t subch, uint32_t param)
{
    extern int kernel_pgraph_swm_post(uint32_t subch, uint32_t param);
    extern int kernel_pgraph_swm_done(void);
    extern int kernel_pgraph_swm_cancel(void);
    ULONGLONG t0, warned = 0;
    LARGE_INTEGER spin_end;
    uint64_t turn_t0 = 0;
    LONG turn_prev = TURN_EXEC;
    static int drop5 = -1;

    if (drop5 < 0) {
        const char *e = getenv("RECOMP_SWM_DROP5");
        drop5 = e && *e == '1';
    }
    /* RECOMP_FLIP_PACE=title: a late frame flips at once. Software method 1
     * is D3D's flip (nv2a_pb_exec.c, flip_follow_title): param >> 5 is the
     * buffer address | the present interval in bits 0-2 | 8 = immediate.
     * D3D's handler (Conker 0x00541410) flips on last flip + interval, or,
     * when that vblank has already gone by, on the next one -- or on this one
     * if bit 8 is set. Hardware draws a frame in time; we do not always, and
     * a 36 ms frame in a 30 fps scene then waits for every third refresh and
     * shows at 20 instead of ~28. Frames on time are not affected.
     * =title_strict leaves the parameter alone, as the hardware would. */
    {
        static int late_now = -1;
        if (late_now < 0) {
            const char *e = getenv("RECOMP_FLIP_PACE");
            late_now = e && !_stricmp(e, "title");
        }
        if (late_now && (param & 0x1Fu) == 1)
            param |= 8u << 5;
    }
    if (!s_ack_regs || !kernel_pgraph_swm_post(subch, param))
        return;
    if (s_turn_on) {
        turn_t0 = turn_now();
        turn_prev = InterlockedExchange(&s_turn_phase, TURN_SWM);
    }
    t0 = GetTickCount64();
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&spin_end);
        spin_end.QuadPart += f.QuadPart / 4000;   /* 250 us */
    }
    for (;;) {
        ULONGLONG waited;
        LARGE_INTEGER now;
        LONG bell = s_exec_bell;      /* before the test: a ring after it wakes */
        if (kernel_pgraph_swm_done())
            break;
        if (s_turn_on && (*(volatile uint32_t *)((char *)s_ack_regs + 0x100410)
                          & 0x10000u))
            s_turn.flush_in_swm++;
        nv2a_handshake_pass(s_ack_regs, 0);
        waited = GetTickCount64() - t0;
        if (waited > 2000 && ((param & 0x1Fu) != 5 || drop5)
            && kernel_pgraph_swm_cancel()) {
            fprintf(stderr, "  [NV2A] software method %X (param %08X) not taken"
                    " up in 2 s; skipped\n", param & 0x1Fu, param);
            fflush(stderr);
            break;
        }
        if (waited > 5000 && waited - warned > 5000) {
            warned = waited;
            fprintf(stderr, "  [NV2A] software method %X (param %08X): ISR/DPC"
                    " not run or still running after %llu ms\n", param & 0x1Fu, param,
                    (unsigned long long)waited);
            fflush(stderr);
        }
        /* Traps take 0.03-0.06 ms and come ~40 a frame in busy scenes: a
         * sleep's wake-up each time cost ~1 fps there, so spin first. */
        QueryPerformanceCounter(&now);
        if (now.QuadPart < spin_end.QuadPart)
            SwitchToThread();
        else
            exec_pause(s_ack_regs, bell);
    }
    if (s_turn_on) {
        uint64_t d = turn_now() - turn_t0;
        s_turn.swm_n++;
        s_turn.swm_ticks += d;
        s_turn.swm_code_n[param & 0x1Fu]++;
        s_turn.swm_code_ticks[param & 0x1Fu] += d;
        InterlockedExchange(&s_turn_phase, turn_prev);
    }
}

/* NV_PGRAPH_INCREMENT, READ_3D: D3D's flip routine (Conker 0x00540EA0, run
 * from its vblank DPC and from software method 1) sets this bit once the
 * display has been pointed at a finished buffer. On hardware that advances
 * the 3D read index and lets a waiting FLIP_STALL go on; here nothing reads
 * it, so the bit just stays set in plain memory until taken.
 *
 * Take one release if one is pending; otherwise wait up to wait_ms for one,
 * keeping the handshakes going meanwhile -- the vblank DPC that would write it
 * spins until this thread clears the vblank's PMC_INTR_0 bit. 1 if a release
 * was taken, 0 if none came.
 *
 * ponytail: one bit, so two releases between two looks count as one. A
 * double-buffered title waits on every flip and never has two in flight. */
#define NV2A_PGRAPH_INCREMENT_OFS 0x40071Cu
int xbox_Nv2aTakeFlipRelease(DWORD wait_ms)
{
    volatile LONG *inc;
    ULONGLONG t0;

    if (!s_ack_regs)
        return 0;
    inc = (volatile LONG *)((char *)s_ack_regs + NV2A_PGRAPH_INCREMENT_OFS);
    t0 = GetTickCount64();
    for (;;) {
        LONG bell = s_exec_bell;      /* before the test: a ring after it wakes */
        if (InterlockedAnd(inc, ~2L) & 2L) {
            /* The vblank DPC releases the flip, then acknowledges and spins
             * until its PMC bit clears. Leaving now (to present, milliseconds
             * of driver calls) kept it spinning all that time: answer it
             * first, as long as the hold lasts (at most 2 ms here). */
            LARGE_INTEGER f, t, end;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t);
            end.QuadPart = t.QuadPart + f.QuadPart / 500;
            while (exec_sleep_on() && exec_vblank_raised(s_ack_regs)
                   && t.QuadPart < end.QuadPart) {
                nv2a_handshake_pass(s_ack_regs, 1);
                YieldProcessor();
                QueryPerformanceCounter(&t);
            }
            return 1;
        }
        if (GetTickCount64() - t0 >= wait_ms)
            return 0;
        nv2a_handshake_pass(s_ack_regs, 1);
        exec_pause(s_ack_regs, bell);  /* a vblank raise rings */
    }
}

/* Do nothing for about ms milliseconds on the executor thread, keeping the
 * handshakes going as every other wait here does: the GPU is stalled (a host
 * overlay holding a flip, nv2a_draw_d3d11.c), not gone, and D3D's vblank DPC
 * still spins until this thread clears the vblank's PMC_INTR_0 bit. Sleeps
 * between passes rather than spinning, since a held flip lasts seconds. */
void xbox_Nv2aIdle(DWORD ms)
{
    ULONGLONG t0 = GetTickCount64();
    do {
        if (s_ack_regs)
            nv2a_handshake_pass(s_ack_regs, 1);
        Sleep(1);
    } while (GetTickCount64() - t0 < ms);
}

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    int turn_ran = 0;                 /* last pass executed a segment */
    uint64_t turn_flush_at = 0;       /* when a flush was last answered */
    s_ack_regs = regs;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        LONG bell = s_exec_bell;      /* before the pass: a ring during it wakes */
        int worked;
        if (s_turn_on) {
            InterlockedExchange(&s_turn_phase, TURN_TOP);
            if (*(volatile uint32_t *)((char *)regs + 0x100410) & 0x10000u) {
                if (turn_ran) s_turn.flush_after_exec++;
                else          s_turn.flush_after_idle++;
                turn_flush_at = turn_now();
            }
        }
        worked = nv2a_handshake_pass(regs, 1);
        /* DMA_GET used to be set to DMA_PUT here, at the top of the tick,
         * before the scan below had executed anything.
         *
         * GET is what tells the title how far the GPU has consumed, and D3D
         * waits on it before reusing the ring. Reporting "all consumed"
         * while the commands were still unread gave the title permission to
         * overwrite them, and it took it: the executor then read whatever
         * part of the segment had survived, so each pass drew a different
         * subset of the frame. It looks like unstable geometry and is a
         * lost-command race.
         *
         * The advance now happens after the scan, further down, which is
         * also the only ordering that gives the title real back-pressure. */
        fence_mirrors_tick();
        dsp_ack_tick();
        poke_tick();
        counter_mirrors_tick();
        frame_counters_tick();
        framebuffer_probe_tick();
        {
            extern void nv2a_pb_exec_poll(void);
            nv2a_pb_exec_poll();      /* visibility reports the GPU has answered */
        }

        /* Which framebuffer the display would be scanning out.
         *
         * PCRTC_START holds the address the CRTC reads pixels from, so
         * whatever the title last set there is the frame it believes is on
         * screen. Nothing here scans out, so this is the one place that says
         * whether the guest is producing an image at all -- and where it is.
         * Gated, because it is a bring-up question, not a runtime one. */
        /* Not gated on the trace flag: nv2a_pb_scan is what drives the
         * executor, and it already returns unless RECOMP_PB_SCAN or
         * RECOMP_PB_EXEC asked for it. Gating the call as well meant
         * RECOMP_PB_EXEC on its own did nothing at all, and the executor
         * only ran when someone happened to also be tracing. */
        {
            /* Is the title submitting GPU work at all? PUT is where the
             * title's pushbuffer writer has got to; if it never moves, nothing
             * is being drawn and the missing piece is upstream of the GPU. */
            static DWORD  last_put_ms;
            static uint32_t last_put;
            DWORD now_ms = GetTickCount();
            uint32_t put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            {
                /* RECOMP_EXEC_LAG_MS=N, a test switch (Conker to-do 485):
                 * once PUT has moved, wait N ms before walking, handshakes
                 * still answered (xbox_Nv2aIdle), as an executor starved of
                 * CPU time does: the title submits on meanwhile, so the
                 * segment walked next holds several frames. */
                static int lag_ms = -1;
                if (lag_ms < 0) {
                    const char *e = getenv("RECOMP_EXEC_LAG_MS");
                    lag_ms = e ? atoi(e) : 0;
                }
                if (lag_ms > 0 && put != last_put) {
                    xbox_Nv2aIdle((DWORD)lag_ms);
                    put = *(volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
                }
            }
            {
                /* RECOMP_PB_IDLE_DUMP: PUT has not moved for 5 s -- what has
                 * the title written past it without kicking? */
                static int idle_dump = -1;
                static uint32_t idle_put, dumped_put;
                static DWORD idle_since;
                if (idle_dump < 0)
                    idle_dump = getenv("RECOMP_PB_IDLE_DUMP") != NULL;
                if (put != idle_put) {
                    idle_put = put;
                    idle_since = now_ms;
                } else if (idle_dump && put != dumped_put
                           && now_ms - idle_since > 5000) {
                    extern void nv2a_pb_peek_ahead(uint32_t va);
                    dumped_put = put;
                    nv2a_pb_peek_ahead(XBOX_CONTIG_BASE | (put & 0x0FFFFFFFu));
                }
            }
            uint64_t turn_t0 = 0;
            turn_ran = 0;
            if (put != last_put)
                worked = 1;
            if (s_turn_on && put != last_put) {
                turn_t0 = turn_now();
                turn_ran = 1;
                InterlockedExchange(&s_turn_phase, TURN_EXEC);
                if (turn_flush_at) {
                    s_turn.kick_n++;
                    s_turn.kick_ticks += turn_t0 - turn_flush_at;
                    turn_flush_at = 0;
                }
            }
            if (put != last_put || (now_ms - last_put_ms) > 2000) {
                /* Survey the segment the title just submitted, once. */
                {
                    extern void nv2a_pb_scan(uint32_t, uint32_t);
                    extern void nv2a_pb_scan_report(void);
                    static DWORD last_report;

                    /* DMA_PUT holds a PHYSICAL address -- Xbox D3D writes
                     * `VA & 0x0FFFFFFF` and reads the GPU's position back as
                     * `GET | 0x80000000`. nv2a_pb_scan reads guest VAs, so
                     * handing it the raw register value pointed it at low
                     * memory: for the Xbox Dashboard, whose pushbuffer is at
                     * 0x80001000, PUT reads 0x1000 and the survey walked the
                     * fake TIB. It reported a plausible-looking inventory of
                     * nothing, which is worse than reporting none -- the
                     * conclusion drawn was "the title submits no methods"
                     * while it was submitting them the whole time.
                     *
                     * The contiguous window IS the physical-address view, so
                     * OR-ing its base is the documented round trip, not a
                     * guess. */
                    /* The pushbuffer is a ring, so PUT coming back below
                     * where it was is a wrap, not a rewind. Scanning only
                     * forward segments dropped everything written across
                     * the seam -- one whole submission each time round.
                     *
                     * The ring's bounds are not published anywhere this
                     * code can read, so they are learned: the lowest and
                     * highest PUT seen bracket it. That is approximate on
                     * the first lap and exact afterwards, and scanning a
                     * little short of the true end costs the same commands
                     * that were being lost anyway. */
                    static uint32_t put_lo, put_hi;
                    if (!put_lo || put < put_lo) put_lo = put;
                    if (put > put_hi) put_hi = put;
                    {
                        /* The walker needs the same bounds to tell the ring
                         * wrapping from a jump out to a recorded pushbuffer. */
                        extern void nv2a_pb_scan_ring(uint32_t, uint32_t);
                        nv2a_pb_scan_ring(XBOX_CONTIG_BASE | (put_lo & 0x0FFFFFFFu),
                                          XBOX_CONTIG_BASE | (put_hi & 0x0FFFFFFFu));
                    }
                    if (last_put && put > last_put) {
                        nv2a_pb_scan(XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu),
                                     XBOX_CONTIG_BASE | (put      & 0x0FFFFFFFu));
                        /* PUT moving on by more than the walker's 4 MB
                         * window is D3D leaving one buffer for another, not
                         * a frame's work: Conker's boot pushbuffer at 0x3000
                         * for the ring at 0xA03000, whose first PUT is the
                         * ring's base. The lowest PUT was the boot buffer's,
                         * and a first-lap wrap whose start was not found
                         * fell back to it: the walker re-ran the boot
                         * commands and the 4 MB of memory after them
                         * (coloured polygons), their fixed-function mode
                         * stuck (black) and the GPU time went back to the
                         * boot's (Conker to-do 485: its walk-in started with
                         * the CPU busy). The bounds are learned afresh. */
                        if (put - last_put > 0x400000u) {
                            extern void nv2a_pb_scan_ring(uint32_t, uint32_t);
                            fprintf(stderr, "  [NV2A] pushbuffer moved "
                                    "(0x%08X -> 0x%08X): the ring's bounds"
                                    " learned from here\n", last_put, put);
                            put_lo = put_hi = put;
                            nv2a_pb_scan_ring(XBOX_CONTIG_BASE | (put & 0x0FFFFFFFu),
                                              XBOX_CONTIG_BASE | (put & 0x0FFFFFFFu));
                        }
                    } else if (last_put && put < last_put) {
                        /* The lowest PUT is not the ring's start when D3D
                         * began on a different buffer. Conker's boot
                         * pushbuffer sits at 0x3000, far below the ring at
                         * 0xA03000, so every wrap re-ran the stale boot
                         * commands -- which end by switching the GPU to
                         * fixed-function, leaving the whole front end's
                         * vertex-program draws untransformed. The JUMP
                         * that wraps the ring names the true start. */
                        extern uint32_t nv2a_pb_scan_wrap(uint32_t);
                        uint32_t start = nv2a_pb_scan_wrap(
                            XBOX_CONTIG_BASE | (last_put & 0x0FFFFFFFu));
                        int guessed = 0;   /* 1 walked from put_lo, 2 skipped */
                        if (start && (start & 0x0FFFFFFFu) <= put) {
                            extern void nv2a_pb_scan_ring(uint32_t, uint32_t);
                            put_lo = start & 0x0FFFFFFFu;
                            nv2a_pb_scan_ring(start,
                                XBOX_CONTIG_BASE | (put_hi & 0x0FFFFFFFu));
                            nv2a_pb_scan(start,
                                XBOX_CONTIG_BASE | (put & 0x0FFFFFFFu));
                        } else if (put - put_lo > 0x400000u) {
                            /* (put_lo <= put: it took this PUT above.) A
                             * guess further back than one walk can be is in
                             * another buffer: walking it runs stale commands
                             * and whatever memory follows them. Losing this
                             * segment's draws costs a frame. */
                            guessed = 2;
                        } else if (put > put_lo) {
                            guessed = 1;
                            nv2a_pb_scan(
                                XBOX_CONTIG_BASE | (put_lo & 0x0FFFFFFFu),
                                XBOX_CONTIG_BASE | (put    & 0x0FFFFFFFu));
                        }
                        /* RECOMP_PB_WRAP_TRACE=all: every wrap, not the
                         * first eight. A wrap whose start was not found
                         * or lies past PUT is always shown: the segment
                         * after it was walked from a guess. */
                        /* Read once: a wrap comes every few frames and a
                         * getenv walks the whole environment block
                         * (executor cheaper wins step 2). */
                        static int wt_read;
                        static const char *wt;
                        if (!wt_read) {
                            wt = getenv("RECOMP_PB_WRAP_TRACE");
                            wt_read = 1;
                        }
                        if (wt || !start || (start & 0x0FFFFFFFu) > put) {
                            static unsigned wraps;
                            if (wraps++ < 8 || (wt && !strcmp(wt, "all"))
                                    || !start || (start & 0x0FFFFFFFu) > put)
                            {
                                char how[80] = "";
                                if (guessed == 1)
                                    snprintf(how, sizeof how, ": walked from"
                                             " the lowest PUT 0x%08X", put_lo);
                                else if (guessed == 2)
                                    snprintf(how, sizeof how, ": not walked,"
                                             " the lowest PUT 0x%08X is too far"
                                             " back", put_lo);
                                fprintf(stderr, "  [NV2A] pushbuffer wrapped "
                                        "(0x%08X -> 0x%08X, ring starts"
                                        " 0x%08X)%s\n", last_put, put, start,
                                        how);
                            }
                        }
                    }
                    /* Periodic, because what the title submits at init is not
                     * what it submits once it is drawing a menu, and the
                     * question the survey answers is about the latter. */
                    /* RECOMP_PB_REPORT_MS shortens it: the report is also
                     * when RECOMP_FB_DUMP writes a frame, and stepping a
                     * scripted pad through a menu needs a picture per
                     * press rather than one every ten seconds. */
                    static long report_ms = -1;
                    if (report_ms < 0) {
                        const char *e = getenv("RECOMP_PB_REPORT_MS");
                        report_ms = e ? atol(e) : 10000;
                        if (report_ms < 100) report_ms = 100;
                    }
                    if (s_nv2a_trace && now_ms - last_report > (uint64_t)report_ms) {
                        last_report = now_ms;
                        nv2a_pb_scan_report();
                    }
                }
                /* Consumed, now that it has actually been executed. */
                {
                    volatile uint32_t *get =
                        (volatile uint32_t *)((char *)regs
                                              + NV2A_USER_DMA_GET);
                    *get = put;
                }
                if (turn_ran)   /* bytes: a ring wrap counts as 0 */
                    turn_exec_done(turn_t0, put > last_put ? put - last_put : 0);
                last_put = put; last_put_ms = now_ms;
                /* GET as well as PUT. A title that stops submitting has either
                 * finished or is spinning on the GPU catching up, and only GET
                 * tells those apart -- D3D waits for GET to reach PUT before it
                 * reuses the buffer, so GET stuck behind PUT is the shape of a
                 * pushbuffer-full hang. Also show the same pair as the Xbox
                 * Dashboard reads them: its D3D holds a register-block pointer
                 * in its device struct rather than assuming 0xFD800000, and
                 * mirroring the wrong block leaves it spinning on a GET that
                 * never moves. */
                if (s_nv2a_trace_lines) {
                    uint32_t g = *(volatile uint32_t *)
                                 ((char *)regs + NV2A_USER_DMA_GET);
                    fprintf(stderr, "  [NV2A] DMA_PUT = 0x%08X  DMA_GET = "
                            "0x%08X%s\n", put, g,
                            g == put ? "" : "  (GPU behind)");
                }
                fflush(stderr);
            }
        }
        if (s_nv2a_trace_lines) {
            static uint32_t last_start = 0xFFFFFFFFu;
            uint32_t start = *(volatile uint32_t *)((char *)regs + 0x600800);
            if (start != last_start) {
                last_start = start;
                fprintf(stderr, "  [NV2A] PCRTC_START = 0x%08X\n", start);
                fflush(stderr);
            }
        }

        if (g_mcpx_regs && !g_apu_mmio_trapped) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
        }

        /* Advance KeTickCount. It was written once at init and left frozen,
         * which silently breaks every timeout that polls it: Halo's DHCP setup
         * waits on a tick deadline that never arrives and spins forever bringing
         * up XNet. A live clock is also just the truth -- KeTickCount ticks on
         * hardware whether or not anyone is asleep. GetTickCount() shares the
         * millisecond unit, so the rate matches. */
        *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                               + g_memory_offset) = GetTickCount();

        if (s_turn_on) {
            if (!turn_ran) s_turn.idle_n++;
            InterlockedExchange(&s_turn_phase,
                                turn_ran ? TURN_YIELD : TURN_IDLE);
        }
        exec_pass_end(regs, bell, worked);
    }
    return 0;
}

static void xbox_Nv2aAckStart(void)
{
    dsp_ack_init();
    poke_init();
    g_nv2a_ack_stop = 0;
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread && getenv("RECOMP_TURN_PROFILE")) {
        QueryPerformanceFrequency(&s_turn_freq);
        s_turn_on = 1;
        kernel_pgraph_swm_profile(1);
        CloseHandle(CreateThread(NULL, 0, turn_sampler_thread,
                                 g_nv2a_memory, 0, NULL));
        fprintf(stderr, "  [TURN] game/executor turn profile on, report every"
                " %s s\n", getenv("RECOMP_TURN_PROFILE"));
    }
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Bounds of the title's executable sections, from its own XBE section table.
 *
 * RECOMP_ICALL uses these to decide whether an indirect-call target is code
 * before dispatching it. This used to be a hardcoded "0x00400000..0xFE000000 is
 * not code" test, which is true for Burnout 3 -- its .text ends at 0x002CC200,
 * so everything above 0x400000 really is data -- and false for any title with
 * more code than that. Half-Life 2's .text runs to 0x005F4A6C, so the constant
 * silently discarded every indirect call into the top two thirds of the game,
 * including the one that enters its main. No log, no crash: eax = 0 and carry
 * on, which looks exactly like a function that returned early.
 *
 * Zero until the layout is initialised, which the macro treats as "allow" so
 * nothing breaks before the title is loaded. */
uint32_t g_xbox_image_lo = 0;
uint32_t g_xbox_image_hi = 0;
uint32_t g_xbox_code_lo = 0;
uint32_t g_xbox_code_hi = 0;

/* Global registers for recompiled code (via recomp_types.h) */
/* Each guest thread's TIB. The first thread uses the one the loader built;
 * a spawned thread gets its own from xbox_AllocThreadTib(). */
RECOMP_TLS uint32_t g_fs_base = XBOX_TIB_MAIN;

/* The shape of the TLS block the loader built, so a new thread can be
 * given one just like it: where the initialised image data starts, how
 * big the block is, and how big the per-thread structure slot 0 points
 * at is. Zero total means the image had no TLS directory. */
static uint32_t g_tls_template_va, g_tls_total, g_tls_thread_size = 64;

RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

#ifdef RECOMP_ABI_CHECK
/* Report a lifted function that returned without restoring ebx/esi/edi.
 *
 * Those are callee-saved on x86, and the recompiler keeps them in globals, so
 * a function whose epilogue was never lifted corrupts its caller rather than
 * itself -- an error with no crash and no message, just less work silently
 * done. Ranked by hit count so the routine breaking a hot loop stands out from
 * the one-offs; -DRECOMP_ABI_CHECK only, since it costs three compares on
 * every indirect call.
 */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;

void recomp_abi_violation_log(uint32_t va, uint32_t ebx0, uint32_t esi0,
                              uint32_t edi0, uint32_t esp0)
{
    enum { SLOTS = 32 };
    static uint32_t seen[SLOTS];
    static uint64_t hits[SLOTS];
    static int count;
    int i;

    for (i = 0; i < count; i++)
        if (seen[i] == va)
            break;
    if (i == count) {
        if (count == SLOTS)
            return;
        seen[count] = va;
        hits[count] = 0;
        count++;
        fprintf(stderr, "[ABI] sub_%08X:%s%s%s%s\n"
                        "      ebx %08X->%08X esi %08X->%08X"
                        " edi %08X->%08X esp %08X->%08X\n",
                va,
                g_ebx != ebx0 ? " ebx" : "",
                g_esi != esi0 ? " esi" : "",
                g_edi != edi0 ? " edi" : "",
                g_esp < esp0 + 4 ? " esp(epilogue never ran)" : "",
                ebx0, g_ebx, esi0, g_esi, edi0, g_edi, esp0, g_esp);
        /* esp coming back too HIGH means some callee popped arguments that
         * were never pushed -- a convention mismatch the one-sided invariant
         * above cannot see. The most recent indirect targets are the usual
         * suspects, so name them. */
        {
            int t;
            fprintf(stderr, "      esp delta %+d, recent icall targets:",
                    (int)(g_esp - esp0));
            for (t = 4; t >= 1; t--)
                fprintf(stderr, " %08X",
                        g_icall_trace[(g_icall_trace_idx - t) & 15]);
            fputc('\n', stderr);
        }
        fflush(stderr);
    }
    hits[i]++;
}
#endif

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;

/* Set once at startup. The generated code reads it at the ret of every
 * --force-return function, so it has to be cheap and it has to default to
 * off: a build carrying forced functions behaves normally until the
 * variable is set. */
int g_force_return = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS int g_fp_cmp = 0;
RECOMP_TLS uint16_t g_fp_cc = 0x4000;

/* Defined below, with the other guest registers. */
extern RECOMP_TLS uint32_t g_ebp;
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_ebx, g_esi, g_edi;

/* ---- non-local jumps ---------------------------------------------------
 *
 * The native half of the guest's setjmp/longjmp. See recomp_types.h for why a
 * guest-only longjmp is not enough; in short, the recompiled frames are C
 * frames and something has to unwind them.
 *
 * Keyed by guest buffer address, per thread. Buffers nest, so jumping to an
 * outer one discards every inner entry -- those frames are gone.
 */
#define RECOMP_JMPBUF_SLOTS 32

typedef struct {
    uint32_t buf_va;
    jmp_buf  native;
} recomp_jmp_slot;

static RECOMP_TLS recomp_jmp_slot s_jmp[RECOMP_JMPBUF_SLOTS];
static RECOMP_TLS int             s_jmp_used;

jmp_buf *recomp_setjmp_slot(uint32_t buf_va)
{
    int i;

    for (i = 0; i < s_jmp_used; i++)
        if (s_jmp[i].buf_va == buf_va)
            return &s_jmp[i].native;      /* the same buffer, re-armed */
    if (s_jmp_used >= RECOMP_JMPBUF_SLOTS)
        s_jmp_used = RECOMP_JMPBUF_SLOTS - 1;   /* keep the deepest */
    s_jmp[s_jmp_used].buf_va = buf_va;
    return &s_jmp[s_jmp_used++].native;
}

int recomp_guest_longjmp(uint32_t buf_va, uint32_t value)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int i;

    for (i = s_jmp_used - 1; i >= 0; i--) {
        if (s_jmp[i].buf_va != buf_va)
            continue;

        /* The callee-saved registers and the stack, exactly as the CRT's
         * longjmp restores them: esp is the setjmp-time esp plus the return
         * address that setjmp's own ret would have popped. */
        g_ebx = *(const uint32_t *)(mem + buf_va + 0x04);
        g_edi = *(const uint32_t *)(mem + buf_va + 0x08);
        g_esi = *(const uint32_t *)(mem + buf_va + 0x0C);
        g_esp = *(const uint32_t *)(mem + buf_va + 0x10) + 4;

        /* ebp is a C local in every translated function, and a local modified
         * after setjmp is indeterminate once longjmp lands. Hand the resumed
         * frame its saved value back through the globals it already reads. */
        g_seh_ebp = *(const uint32_t *)(mem + buf_va + 0x00);
        g_ebp     = g_seh_ebp;

        s_jmp_used = i + 1;   /* the inner buffers died with their frames */
        longjmp(s_jmp[i].native, value ? (int)value : 1);
    }
    return 0;
}

/* Watchdog: dump the guest call stack if the title stops making progress.
 *
 * A hang gives nothing to work from -- no crash, no last log line, no native
 * stack that means anything, because the guest frames live in guest memory and
 * the native one only shows whichever translated function is spinning. Sampling
 * the guest stack from a second thread is the one view that says where the
 * title actually is. Same GS format the crash handler uses, so tools/
 * stackwalk.py reads either.
 *
 * Off unless RECOMP_WATCHDOG_SECS is set, so it costs a getenv in normal runs.
 */
/* Defined below, after the watchdog. */
extern volatile uint32_t g_icall_trace[16];
extern volatile uint32_t g_icall_trace_idx;
extern volatile uint64_t g_icall_count;

/* Every thread that runs guest code, for xbox_WatchdogDump. The guest registers
 * are thread-local, so the watchdog has to be handed each thread's copies
 * rather than reading its own -- which are always zero, and read as "every
 * register is null" at exactly the moment the registers are the thing being
 * asked about. A slot is taken with `claimed` and readable once `esp` is set. */
#define WD_MAX_THREADS 32
typedef struct {
    volatile LONG claimed;
    uint32_t * volatile esp;
    uint32_t *regs[6];
    const char *name;
    DWORD tid;
    uint32_t stack_top;
} WdThread;
static WdThread  s_wd_threads[WD_MAX_THREADS];
static unsigned  s_watchdog_secs;
static const char *s_watchdog_file;   /* RECOMP_WATCHDOG_FILE */

/* Can RECOMP_PEEK dereference this guest address?
 *
 * It used to accept only the first 64 MB, which reads as "RAM" but is not the
 * question -- every window this file maps is mapped at va + g_memory_offset,
 * so the register apertures are just as dereferenceable as RAM is. Rejecting
 * them silently printed nothing for an address that was perfectly readable,
 * and a hang spinning on a GPU register is exactly the case where the value
 * that matters lives at 0xFD......  Peeking one is how the busy-wait in
 * DDS9's pushbuffer reserve was pinned to a DMA pointer rather than a flag.
 *
 * Every window is checked against its own pointer, because they are mapped
 * independently and any of them can be absent for this run. The 4 is the
 * width of the read below: an address one or two bytes short of the end is
 * inside the window and still faults.
 *
 * The low 64 KB below the image is mapped too, and the main thread's TIB lives
 * there (XBOX_TIB_MAIN). Leaving it out made RECOMP_WATCH refuse fs:[4] -- the
 * one word a stray write destroys to make SetLastError fault far from the
 * cause (Conker: "0x00004004 is not in a mapped window; not armed"). Page
 * zero stays out: RECOMP_TRAP_NULL may have made it PAGE_NOACCESS. */
static int peek_readable(uint32_t va)
{
    struct { const void *mapped; uint32_t base; uint64_t size; } win[] = {
        { XBOX_MAP_START <= XBOX_TIB_MAIN ? g_memory_base : NULL,
          XBOX_TIB_MAIN, XBOX_BASE_ADDRESS - XBOX_TIB_MAIN },
        { g_memory_base,   XBOX_BASE_ADDRESS, (uint64_t)g_memory_size },
        { g_contig_memory, XBOX_CONTIG_BASE,  XBOX_CONTIG_SIZE },
        { g_nv2a_memory,   XBOX_NV2A_BASE,    XBOX_NV2A_SIZE },
        { g_mcpx_memory,   XBOX_MCPX_BASE,    XBOX_MCPX_SIZE },
        { g_flash_memory,  XBOX_FLASH_BASE,   XBOX_FLASH_SIZE },
    };
    size_t i;

    for (i = 0; i < sizeof(win) / sizeof(win[0]); i++) {
        if (!win[i].mapped || !win[i].size)
            continue;
        if (va >= win[i].base
                && (uint64_t)va + 4 <= (uint64_t)win[i].base + win[i].size)
            return 1;
    }
    /* RECOMP_EXT_VMA pages above the mirrors, where committed. Conker keeps
     * its camera object there (0x7403CB40), and peeking it printed "??". */
    return guest_vmem_committed(va, 4);
}

/* ---- RECOMP_WATCH: name the guest code that changes a guest dword -------
 *
 * A peek says a value changed between two samples. It does not say who
 * changed it, and for a value produced deep inside a middleware layer that
 * is the only question that matters -- reading the lifted C outwards from
 * the write is guesswork, and reading it inwards from the caller is worse.
 *
 * Same mechanism as the AC'97 trap above: make the page read-only, catch the
 * write, single-step it, then report. What it adds is the guest call chain,
 * scanned off the guest stack the way the watchdog does, which turns "the
 * mask became 4" into a list of addresses to go and read.
 *
 * Off unless RECOMP_WATCH is set. Costs a page fault per write to that page,
 * so it is a bring-up tool and says so.
 */
static uint32_t g_watch_va;
static void    *g_watch_page;
static void    *g_watch_old_page;   /* the page before xbox_WatchStop / Set */
static uint32_t g_watch_last;
static void    *g_watch_veh;
static RECOMP_TLS int s_watch_stepping;

/* A plausible guest code address: inside the image's executable sections,
 * as recorded from the section headers at load. */
static int watch_is_code(uint32_t va)
{
    return va >= g_xbox_code_lo && va < g_xbox_code_hi;
}

static RECOMP_TLS uintptr_t s_watch_rip;    /* host instruction that wrote */

/* The guest function whose lifted body holds a host address: the one whose
 * entry is the nearest at or below it. The return addresses on the guest
 * stack are only a lead -- stale slots from earlier calls look the same --
 * while the faulting instruction is the writer itself. Linear in the code
 * range, which is fine once per reported write. Lifted functions are laid out
 * by the linker, not by guest address, so near folded or reordered code this
 * is a strong guess, not a proof. */
typedef void (*watch_fn_t)(void);
extern watch_fn_t recomp_lookup(uint32_t xbox_va);

static uint32_t watch_host_owner(uintptr_t rip)
{
    uintptr_t best = 0;
    uint32_t va, best_va = 0;

    for (va = g_xbox_code_lo; va < g_xbox_code_hi; va++) {
        uintptr_t f = (uintptr_t)recomp_lookup(va);
        if (f && f <= rip && f > best) {
            best = f;
            best_va = va;
        }
    }
    return best_va;
}

static void watch_report(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t now = *(const uint32_t *)(mem + g_watch_va);
    uint32_t esp = g_esp, i, shown = 0;

    if (now == g_watch_last)
        return;
    fprintf(stderr, "[WATCH] [%08X] %08X -> %08X  (esp=%08X)\n",
            g_watch_va, g_watch_last, now, esp);
    g_watch_last = now;
    if (s_watch_rip)
        fprintf(stderr, "         written in sub_%08X (host %p)\n",
                watch_host_owner(s_watch_rip), (void *)s_watch_rip);

    /* Return addresses the recompiled code pushed, innermost first. Values
     * that merely look like code get printed too -- the chain is a lead, not
     * a proof, and saying so is cheaper than a stack walk that cannot be
     * done without frame information the lift does not keep. */
    for (i = 0; esp && i < 256u && shown < 12u; i++) {
        uint32_t slot = esp + i * 4u;
        uint32_t v;
        if (!peek_readable(slot))
            break;
        v = *(const uint32_t *)(mem + slot);
        if (watch_is_code(v)) {
            fprintf(stderr, "         [esp+%-4u] %08X\n", i * 4u, v);
            shown++;
        }
    }

    /* RECOMP_WATCH_RAW also prints the frame unfiltered. The filtered chain
     * answers "who wrote this"; the raw frame answers "to what object", which
     * is the next question every time -- saved registers and pointer
     * arguments live there and look nothing like code. */
    if (getenv("RECOMP_WATCH_RAW")) {
        for (i = 0; esp && i < 24u; i++) {
            uint32_t slot = esp + i * 4u;
            if (!peek_readable(slot))
                break;
            fprintf(stderr, "         raw[esp+%-4u] %08X\n", i * 4u,
                    *(const uint32_t *)(mem + slot));
        }
    }
    fflush(stderr);
}

static LONG CALLBACK watch_veh(PEXCEPTION_POINTERS ep)
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    DWORD old;

    /* A step that began before xbox_WatchStop ends here too: its trap flag
     * is ours to clear whatever the watch does now. */
    if (code == EXCEPTION_SINGLE_STEP && s_watch_stepping) {
        void *page = g_watch_page;
        s_watch_stepping = 0;
        if (page) {
            watch_report();
            VirtualProtect(page, 4096, PAGE_READONLY, &old);
        }
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    /* A write that faulted just before a stop made its page writable
     * again: tried once more, it goes through. */
    if (!g_watch_page) {
        if (code == EXCEPTION_ACCESS_VIOLATION && g_watch_old_page
                && ep->ExceptionRecord->ExceptionInformation[0] == 1
                && ep->ExceptionRecord->ExceptionInformation[1]
                       >= (uintptr_t)g_watch_old_page
                && ep->ExceptionRecord->ExceptionInformation[1]
                       < (uintptr_t)g_watch_old_page + 4096)
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (code == EXCEPTION_ACCESS_VIOLATION
            && ep->ExceptionRecord->ExceptionInformation[0] == 1) {
        uintptr_t fault = ep->ExceptionRecord->ExceptionInformation[1];

        if (fault >= (uintptr_t)g_watch_page
                && fault < (uintptr_t)g_watch_page + 4096) {
            if (!VirtualProtect(g_watch_page, 4096, PAGE_READWRITE, &old))
                return EXCEPTION_CONTINUE_SEARCH;
            s_watch_stepping = 1;
            s_watch_rip = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* The target, which may be reached through pointers that do not exist yet.
 *
 * "[[0x006DF414]]+0x14" is two dereferences and an offset: the interesting
 * field of a heap object whose address changes run to run, but which is
 * always reachable from a static one. Without this the only way to watch such
 * a field is to learn its address from one run and hope the allocator repeats
 * it, which it does not. */
static unsigned g_watch_derefs;
static uint32_t g_watch_root;
static uint32_t g_watch_off;
static volatile LONG g_watch_gen;   /* xbox_WatchSet / Stop: old resolvers quit */

static int watch_resolve(uint32_t *out)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    uint32_t a = g_watch_root;
    unsigned k;

    for (k = 0; k < g_watch_derefs; k++) {
        if (!peek_readable(a))
            return 0;
        a = *(const uint32_t *)(mem + a);
        if (!a)
            return 0;
    }
    a += g_watch_off;
    if (!peek_readable(a))
        return 0;
    *out = a;
    return 1;
}

static int watch_arm(uint32_t va);

/* Poll until the chain resolves, then arm. Twenty milliseconds, because the
 * object appears once during bring-up and never again -- this thread exists
 * for a few seconds and then does nothing for the rest of the run. */
static DWORD WINAPI watch_resolver(LPVOID unused)
{
    unsigned tries;
    LONG gen = g_watch_gen;

    (void)unused;
    for (tries = 0; tries < 15000u && !g_watch_page; tries++) {
        uint32_t va;
        if (gen != g_watch_gen)
            return 0;
        if (watch_resolve(&va) && watch_arm(va))
            return 0;
        Sleep(20);
    }
    if (!g_watch_page)
        fprintf(stderr, "  WATCH: %u-deep chain from 0x%08X never resolved\n",
                g_watch_derefs, g_watch_root);
    return 0;
}

/* "[[root]]+off": 1 = armed, 2 = waiting for the chain or the page, 0 =
 * not armed. */
static int watch_start(const char *spec)
{
    const char *q;
    char *endp;

    g_watch_derefs = 0;
    g_watch_off = 0;
    for (q = spec; *q == '['; q++)
        g_watch_derefs++;
    g_watch_root = (uint32_t)strtoul(q, &endp, 0);
    while (*endp == ']')
        endp++;
    if (*endp == '+')
        g_watch_off = (uint32_t)strtoul(endp + 1, NULL, 0);

    /* A plain address that is not mapped yet -- RECOMP_EXT_VMA memory the
     * title commits later -- is waited for the same way as a chain. */
    if (g_watch_derefs || !peek_readable(g_watch_root + g_watch_off)) {
        fprintf(stderr, "  WATCH: resolving %u-deep chain from 0x%08X "
                        "+0x%X\n", g_watch_derefs, g_watch_root, g_watch_off);
        CloseHandle(CreateThread(NULL, 0, watch_resolver, NULL, 0, NULL));
        return 2;
    }
    return watch_arm(g_watch_root + g_watch_off);
}

void xbox_WatchInit(void)
{
    const char *spec = getenv("RECOMP_WATCH");

    if (!spec || !*spec || g_memory_base == NULL || g_watch_page)
        return;
    watch_start(spec);
}

void xbox_WatchStop(void)
{
    void *page = g_watch_page;
    DWORD old;

    InterlockedIncrement(&g_watch_gen);
    if (!page)
        return;
    g_watch_old_page = page;
    VirtualProtect(page, 4096, PAGE_READWRITE, &old);
    g_watch_page = NULL;
    fprintf(stderr, "  WATCH: 0x%08X no longer watched\n", g_watch_va);
    fflush(stderr);
}

int xbox_WatchSet(const char *spec)
{
    if (!spec || !*spec || g_memory_base == NULL)
        return 0;
    xbox_WatchStop();
    return watch_start(spec);
}

uint32_t xbox_WatchAddress(void)
{
    return g_watch_page ? g_watch_va : 0;
}

int xbox_GuestReadable(uint32_t va, uint32_t n)
{
    if (n <= 4)
        return peek_readable(va);
    return (uint64_t)va + n <= 0x100000000ull && peek_readable(va)
        && peek_readable(va + n - 4);
}

static int watch_arm(uint32_t va)
{
    DWORD old;

    g_watch_va = va;
    if (!peek_readable(g_watch_va)) {
        fprintf(stderr, "  WATCH: 0x%08X is not in a mapped window; "
                        "not armed\n", g_watch_va);
        return 0;
    }
    g_watch_last = *(const uint32_t *)((const uint8_t *)g_memory_offset
                                       + g_watch_va);
    /* The page holding the guest dword, in host terms. */
    g_watch_page = (void *)(((uintptr_t)((const uint8_t *)g_memory_offset
                                         + g_watch_va)) & ~(uintptr_t)4095);
    if (!g_watch_veh)
        g_watch_veh = AddVectoredExceptionHandler(1, watch_veh);
    if (!g_watch_veh
            || !VirtualProtect(g_watch_page, 4096, PAGE_READONLY, &old)) {
        if (g_watch_veh) {
            RemoveVectoredExceptionHandler(g_watch_veh);
            g_watch_veh = NULL;
        }
        g_watch_page = NULL;
        fprintf(stderr, "  WATCH: cannot trap 0x%08X; not armed\n",
                g_watch_va);
        return 0;
    }
    fprintf(stderr, "  WATCH: writes to the page of 0x%08X are trapped "
                    "(current %08X)\n", g_watch_va, g_watch_last);
    fflush(stderr);
    return 1;
}

/* Print the RECOMP_PEEK globals. Shared, because the two moments worth
 * sampling are a hang and an early exit, and only the first had it: a title
 * whose main() returns during init never reaches the watchdog, so the one
 * question that mattered -- which of its init calls failed -- was the one the
 * tooling could not answer. Silent unless RECOMP_PEEK is set. */
void xbox_PeekSample(const char *label)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    const char *spec = getenv("RECOMP_PEEK");
    char buf[1024], *q, *end;

    if (!spec || !*spec || g_memory_base == NULL)
        return;
    strncpy(buf, spec, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    fprintf(stderr, "  %s:", label ? label : "peek");
    for (q = buf; *q; ) {
        /* "[[0x006DF414]]+0x14" follows two pointers and adds an offset.
         * The fields worth watching during bring-up are usually inside heap
         * objects whose addresses change run to run but which are always
         * reachable from a static one, and a peek that cannot follow a
         * pointer cannot see them at all. */
        unsigned derefs = 0, k;
        unsigned long va;
        uint32_t a;
        int ok = 1;

        while (*q == '[') { derefs++; q++; }
        va = strtoul(q, &end, 0);
        if (end == q)
            break;
        while (*end == ']')
            end++;
        a = (uint32_t)va;
        for (k = 0; k < derefs && ok; k++) {
            if (!peek_readable(a) || !(a = *(const uint32_t *)(mem + a)))
                ok = 0;
        }
        if (*end == '+')
            a += (uint32_t)strtoul(end + 1, &end, 0);
        if (*end == ':') {
            /* "0x01CCC030:0x180" dumps a block, eight dwords per line: when
             * the question is which field of a structure changed between two
             * snapshots, naming the fields first is guessing. */
            uint32_t len = (uint32_t)strtoul(end + 1, &end, 0), off;
            if (len > 0x1000)
                len = 0x1000;
            for (off = 0; ok && off < len; off += 4) {
                if (off % 32 == 0)
                    fprintf(stderr, "\n    %08X:", a + off);
                if (peek_readable(a + off))
                    fprintf(stderr, " %08X", *(const uint32_t *)(mem + a + off));
                else
                    fprintf(stderr, " ????????");
            }
            fprintf(stderr, "\n   ");
        } else if (ok && peek_readable(a))
            fprintf(stderr, " [%08X]=%08X", a, *(const uint32_t *)(mem + a));
        else
            fprintf(stderr, " [%08X]=??", a);
        q = (*end == ',') ? end + 1 : end;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* Called on the thread: `name` must outlive it. */
void xbox_WatchdogAddThread(const char *name, uint32_t stack_top)
{
    int i;

    for (i = 0; i < WD_MAX_THREADS; i++) {
        WdThread *t = &s_wd_threads[i];
        if (InterlockedCompareExchange(&t->claimed, 1, 0))
            continue;
        t->name = name;
        t->tid = GetCurrentThreadId();
        t->stack_top = stack_top;
        t->regs[0] = &g_eax; t->regs[1] = &g_ecx;
        t->regs[2] = &g_edx; t->regs[3] = &g_ebx;
        t->regs[4] = &g_esi; t->regs[5] = &g_edi;
        t->esp = &g_esp;
        return;
    }
}

/* Called on the thread before it ends: its registers go with it. */
void xbox_WatchdogRemoveThread(void)
{
    int i;
    DWORD me = GetCurrentThreadId();

    for (i = 0; i < WD_MAX_THREADS; i++) {
        WdThread *t = &s_wd_threads[i];
        if (t->esp && t->tid == me) {
            t->esp = NULL;
            InterlockedExchange(&t->claimed, 0);
            return;
        }
    }
}

/* Is the guest address readable right now? The stack dump must not fault: a
 * dump of a game that merely froze would become a crash. */
static int wd_readable(const void *p)
{
    MEMORY_BASIC_INFORMATION m;

    return VirtualQuery(p, &m, sizeof m) == sizeof m && m.State == MEM_COMMIT
           && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

void xbox_WatchdogDump(void)
{
    const uint8_t *mem = (const uint8_t *)g_memory_offset;
    int t;

    /* The recent indirect-call targets name whatever is spinning: a stuck loop
     * inside a function reached through a pointer leaves no clue on the stack
     * beyond the return address of the call that entered it. */
    {
        uint32_t k;
        /* The running indirect-call total separates a hang from mere
         * slowness. Kernel calls cannot: a pure CPU loop makes none, so
         * "same count at 20s and 60s" proves nothing about it. */
        fprintf(stderr, "  icalls so far: %llu\n",
                (unsigned long long)g_icall_count);
        fprintf(stderr, "  recent ICALL targets:");
        for (k = 0; k < 16; k++)
            fprintf(stderr, " %08X",
                    g_icall_trace[(g_icall_trace_idx + k) & 15]);
        fprintf(stderr, "\n");
    }
    /* Guest globals worth seeing at the moment of the hang.
     *
     * RECOMP_PEEK is otherwise only sampled by the pushbuffer reporter, which
     * a title that hangs before rendering never reaches -- and a spin that
     * makes no kernel calls is invisible to RECOMP_KERNEL_WATCH too. A pure
     * CPU loop polling a global is exactly the case neither of those covers.
     */
    xbox_PeekSample("peek");
    /* The pushbuffer pointers, unconditionally.
     *
     * "Extend the table as more handshakes turn up -- run the title and the
     * watchdog sample will name the register" is only true if the sample
     * actually shows them. It did not: a title spinning on a DMA pointer made
     * no kernel calls and no indirect calls, so every other line the watchdog
     * prints was identical between two samples taken 40 seconds apart, and the
     * register that was stuck did not appear at all.
     *
     * Both sides of the channel, because which one the title consults is a
     * property of its D3D and not of the hardware: Halo waits on the USER
     * pair, DDS9 reads USER first and falls back to PFIFO's DMA_SUBROUTINE.
     * Printing only the pair that some other title used is how this stayed
     * invisible. */
    if (g_nv2a_memory) {
        const char *r = (const char *)g_nv2a_memory;
#define WD_NV2A(off) (*(const volatile uint32_t *)(r + (off)))
        fprintf(stderr, "  NV2A USER  PUT=%08X GET=%08X\n"
                        "  NV2A PFIFO PUT=%08X GET=%08X REF=%08X SUBR=%08X\n",
                WD_NV2A(NV2A_USER_DMA_PUT), WD_NV2A(NV2A_USER_DMA_GET),
                WD_NV2A(NV2A_PFIFO_DMA_PUT), WD_NV2A(NV2A_PFIFO_DMA_GET),
                WD_NV2A(NV2A_PFIFO_REF), WD_NV2A(NV2A_PFIFO_DMA_SUBROUTINE));
#undef WD_NV2A
    }

    /* Each guest thread: its registers and its stack, in the GS format
     * tools/stackwalk.py reads. */
    for (t = 0; t < WD_MAX_THREADS; t++) {
        const WdThread *w = &s_wd_threads[t];
        uint32_t * const *regs = w->regs;
        uint32_t esp, i;

        if (!w->esp)
            continue;
        esp = *w->esp;
        fprintf(stderr, "[WATCHDOG] thread \"%s\" (id %lu): guest esp=0x%08X\n"
                "  regs: eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X\n",
                w->name, (unsigned long)w->tid, esp, *regs[0], *regs[1],
                *regs[2], *regs[3], *regs[4], *regs[5]);
        for (i = 0; i < 400 && esp; i++) {
            uint32_t a = esp + i * 4;
            if (a >= w->stack_top)
                break;
            if ((i == 0 || !(a & 0xFFFu)) && !wd_readable(mem + a))
                break;
            fprintf(stderr, "    GS %08X %08X\n", a,
                    *(const uint32_t *)(mem + a));
        }
    }
    fflush(stderr);
}

static DWORD WINAPI xbox_watchdog_thread(LPVOID unused)
{
    const uint8_t *mem;

    (void)unused;
    if (s_watchdog_file) {
        /* RECOMP_WATCHDOG_FILE: dump when the file appears, not after a
         * fixed time. A hang that comes at an unpredictable point -- while a
         * level loads, minutes in, with someone at the pad -- is caught when
         * it is seen, which a timer set at launch cannot do. */
        ULONGLONG t0 = GetTickCount64();
        while (GetFileAttributesA(s_watchdog_file) == INVALID_FILE_ATTRIBUTES)
            Sleep(500);
        s_watchdog_secs = (unsigned)((GetTickCount64() - t0) / 1000u);
        fprintf(stderr, "[WATCHDOG] %s appeared\n", s_watchdog_file);
    } else {
        Sleep(s_watchdog_secs * 1000u);
    }

    mem = (const uint8_t *)g_memory_offset;
    fprintf(stderr, "[WATCHDOG] no exit after %us\n", s_watchdog_secs);
    xbox_WatchdogDump();
    /* RECOMP_WATCHDOG_RAM=<file>: write the contiguous window (file offset =
     * physical address) so it can be compared byte for byte with an xemu RAM
     * dump of the same scene. A peek answers "what is at this address"; it
     * cannot answer "where else is this data", and when the two runs lay
     * memory out differently, the second question is the one that matters. */
    {
        const char *ram = getenv("RECOMP_WATCHDOG_RAM");
        FILE *f;
        if (ram && *ram && g_contig_memory && (f = fopen(ram, "wb")) != NULL) {
            size_t n = fwrite(mem + XBOX_CONTIG_BASE, 1, XBOX_CONTIG_SIZE, f);
            fclose(f);
            fprintf(stderr, "[WATCHDOG] wrote %zu bytes of 0x%08X.. to %s\n",
                    n, (unsigned)XBOX_CONTIG_BASE, ram);
        }
    }
    fflush(stderr);
    _exit(3);
    return 0;
}

void xbox_WatchdogStart(void)
{
    const char *secs = getenv("RECOMP_WATCHDOG_SECS");
    const char *file = getenv("RECOMP_WATCHDOG_FILE");
    HANDLE h;

    /* Taken on the guest thread: g_esp is thread-local, so the dump has to be
     * handed the address of the one that matters rather than reading its own,
     * which is always zero. Always: xbox_WatchdogDump works without the timer. */
    xbox_WatchdogAddThread("main", XBOX_STACK_TOP);

    if (file && *file) {
        s_watchdog_file = file;
    } else {
        if (!secs || !*secs)
            return;
        s_watchdog_secs = (unsigned)atoi(secs);
        if (!s_watchdog_secs)
            return;
    }

    h = CreateThread(NULL, 0, xbox_watchdog_thread, NULL, 0, NULL);
    if (h)
        CloseHandle(h);
}

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS RecompMmx g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* EFLAGS.DF. Zero means the string instructions walk forwards, which is the
 * ABI's resting state and what almost every one of them does -- so this is
 * almost always 0 and costs a predictable branch. The exceptions are the ones
 * that matter: MSVC's strrchr/wcsrchr scan backwards from the terminator with
 * `std; repne scasb`, and memmove goes backwards when its regions overlap the
 * wrong way. Thread-local, because `std` and the `cld` that undoes it can land
 * in different lifted bodies of the same guest routine. */
RECOMP_TLS int g_df = 0;

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

/* Host [lo, lo + size) is free address space (nothing mapped or reserved). */
static int host_range_free(uintptr_t lo, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t p = lo, hi = lo + size;

    while (p < hi) {
        if (!VirtualQuery((LPCVOID)p, &mbi, sizeof mbi) || mbi.State != MEM_FREE)
            return 0;
        if (!mbi.RegionSize)        /* POSIX shim: a gap it can't size */
            return 1;
        p = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

/* A base view at host `base` puts the contiguous window and the tiled
 * aperture at fixed host addresses (guest + offset); both are needed, a
 * failed map there is a crash at the first draw. Under Wine something small
 * of Wine's own sat at host 0x10002A000 at start, inside the tiled aperture
 * of base 0x10000000 (the first base free there): the game faulted at guest
 * 0xF0000000 (Linux track, run in WSL2 2026-11-14). So a base is taken only
 * when those ranges are free too; mirrors, the EXT_VMA heap and the
 * apertures above adapt or only warn. 0 names the range that is taken. */
static const char *base_ranges_taken(uintptr_t base)
{
    uintptr_t off = base - XBOX_MAP_START;
    size_t tiled = xbox_TiledApertureSize();

    if (tiled > XBOX_CONTIG_SIZE)
        tiled = XBOX_CONTIG_SIZE;
    if (!host_range_free(XBOX_CONTIG_BASE + off, XBOX_CONTIG_SIZE))
        return "contiguous window";
    if (!host_range_free(XBOX_TILED_BASE + off, tiled))
        return "tiled aperture";
    return 0;
}

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    g_force_return = getenv("RECOMP_FORCE_RETURN") != NULL;
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    /* The mapped range, which is not necessarily RAM. Mirrors are placed
     * at multiples of this, so growing it is what stops a title's
     * above-RAM allocations from aliasing low memory. */
    g_memory_size = g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                (unsigned long)GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0x20000000,             /* 512 MB: Wine / Proton fill the low */
            0x40000000,             /* 1 GB    range bottom-up before us */
            0,                      /* sentinel - let OS choose */
        };

        /* Iterate the whole array, sentinel included. The old condition
         * (try_bases[i] != 0 || i == 0) stopped *at* the zero rather than
         * using it, so the "let the OS choose" fallback never ran: the loop
         * tried the fixed addresses and gave up. Invisible on Windows, where
         * one of the low bases succeeds -- fatal on arm64 macOS, where all of
         * them sit inside the 4 GB __PAGEZERO segment and none can. */
        /* Reserve base + mirrors as one range, and map the base at its head.
         * VirtualFree releases just the slice about to be used, so each view
         * replaces our own reservation rather than racing for free space.
         *
         * POSIX only. Win32 VirtualFree cannot release part of a reservation:
         * MEM_RELEASE with a nonzero size is ERROR_INVALID_PARAMETER, so both
         * frees below fail, the base view never maps, and the whole span stays
         * reserved. At a 64 MB map that is 1.8 GB the OS tends to place at
         * 0x80000000 -- exactly the host range the contiguous window (guest
         * 0x80000000) needs, which then fails with error 487 and the first
         * touch of the kernel page faults. Larger map sizes push the span
         * above 4 GB, which is why Half-Life 2 (768 MB) never saw it. Doing
         * this on Windows needs placeholder reservations (VirtualAlloc2). */
        /* RECOMP_MEM_BASE=<hex>: map the base there and skip the lower bases,
         * to play another guest-to-host offset on Windows. Proton places its
         * own allocations upward from 0x10000 before we run, so there the
         * first bases are likely taken (r-linux-proton.md R1); this tries
         * that layout (e.g. 0x10000000) before any Linux run. */
        uintptr_t want_base = 0;
        {
            const char *e = getenv("RECOMP_MEM_BASE");
            if (e && *e)
                want_base = (uintptr_t)strtoull(e, NULL, 16) & ~(uintptr_t)0xFFFF;
        }
        if (want_base) {
            g_memory_base = MapViewOfFileEx(g_mapping_handle, FILE_MAP_ALL_ACCESS,
                                            0, 0, g_memory_size, (LPVOID)want_base);
            if (g_memory_base && ((uintptr_t)g_memory_base != want_base
                                  || base_ranges_taken(want_base))) {
                UnmapViewOfFile(g_memory_base);
                g_memory_base = NULL;
            }
            fprintf(stderr, "xbox_MemoryLayoutInit: RECOMP_MEM_BASE=0x%llX %s\n",
                    (unsigned long long)want_base,
                    g_memory_base ? "used"
                                  : "not free: trying the higher bases");
        }
#ifndef _WIN32
        g_span_size = g_memory_size * (size_t)(1 + mirror_views(g_memory_size));
        /* RECOMP_EXT_VMA: hold the whole 4 GB guest window, not just RAM and
         * the mirrors (idea from upstream sp00nznet/xboxrecomp, Txukie's patch
         * 0001). Linux maps top-down, so the host range right above the span
         * is usually taken (libc, SDL): guest_vmem's fixed reservation there
         * failed. The shim hands each fixed window's slice back as it is
         * mapped (w32_hold_span). */
        if (getenv("RECOMP_EXT_VMA") && g_span_size < GUEST_VMEM_TOP)
            g_span_size = (size_t)1 << 32;
        g_span_base = want_base || g_memory_base ? NULL
                    : VirtualAlloc(NULL, g_span_size, MEM_RESERVE, PAGE_NOACCESS);
        if (g_span_base) {
            VirtualFree(g_span_base, g_memory_size, MEM_RELEASE);
            g_memory_base = MapViewOfFileEx(g_mapping_handle,
                                            FILE_MAP_ALL_ACCESS, 0, 0,
                                            g_memory_size, g_span_base);
            if (!g_memory_base) {
                VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
                g_span_base = NULL;
                g_span_size = 0;
            } else if (g_span_size == ((size_t)1 << 32)) {
                w32_hold_span(g_span_base, g_span_size);
            }
        }
#endif

        const size_t n_bases = sizeof(try_bases) / sizeof(try_bases[0]);
        for (size_t i = 0; !g_memory_base && i < n_bases; i++) {
            LPVOID hint = try_bases[i] ? (LPVOID)try_bases[i] : NULL;
            if (want_base && try_bases[i] && try_bases[i] <= want_base)
                continue;
            g_memory_base = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,           /* offset into mapping */
                g_memory_size,  /* size */
                hint            /* desired base address */
            );
            if (g_memory_base) {
                const char *taken;
                if (try_bases[i] != 0 && (uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                taken = base_ranges_taken((uintptr_t)g_memory_base);
                if (taken && try_bases[i] != 0) {
                    fprintf(stderr, "xbox_MemoryLayoutInit: base 0x%llX skipped:"
                            " its %s range is taken\n",
                            (unsigned long long)try_bases[i], taken);
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;

    /* Guest page zero: no access.
     *
     * Nothing legitimate lives there -- every XBE's image base is 0x00010000
     * and the TIB now sits at XBOX_FS_BASE -- so any access is a null pointer
     * the title dereferenced. Left readable it did quiet damage: a null check
     * of the form `cmp byte [ecx], 0` read whatever happened to be at 0 and
     * decided the pointer was fine, and a store through a null pointer landed
     * on real memory and surfaced as corruption somewhere unrelated. Faulting
     * here turns both into one access violation at the instruction that made
     * the mistake, which the crash handler can name.
     *
     * Opt-in through RECOMP_TRAP_NULL, because it converts a class of bug the
     * title currently survives into a hard stop: a guest that dereferences null
     * and ignores the result keeps running while page zero reads as zero, and
     * stops dead once it faults. That is the right default for hunting one of
     * these and the wrong one for making progress past the rest, so it is a
     * switch rather than a policy.
     *
     * Note this is separate from moving the TIB off page zero, which is not
     * optional: with the TIB gone, address 0 reads as plain zero, so a null
     * check written as a load through the pointer now gets the answer it
     * expects whether or not the page is trapped.
     *
     * Best-effort: failing to protect it costs only the diagnostic. */
    if (XBOX_MAP_START == 0 && getenv("RECOMP_TRAP_NULL")) {
        DWORD old_protect;
        /* Protection is applied at host page granularity, and the host page
         * is not always the guest's 4 KB -- Apple Silicon uses 16 KB, so this
         * 0x1000 request actually covers guest 0..0x3FFF. That is why
         * XBOX_TIB_MAIN sits at 0x4000: the widest page any supported host
         * uses fits below the TIB, so the rounding costs nothing and the
         * guard installs everywhere.
         *
         * The check below is what remains of an earlier bug rather than dead
         * code. With the TIB at 0x1000 the rounding reached it, init wrote the
         * TIB moments later, and every run that asked for the guard died at
         * startup -- so the guard disabled itself on all of Apple Silicon and
         * the diagnostic silently did nothing. It stays as a floor for a host
         * with pages wider than the TIB offset, where skipping really is
         * better than breaking the run. */
#if defined(_WIN32)
        SYSTEM_INFO si;
        long host_page;
        GetSystemInfo(&si);
        host_page = (long)si.dwPageSize;
#else
        long host_page = sysconf(_SC_PAGESIZE);
#endif
        if (host_page > 0 && (uint32_t)host_page > XBOX_TIB_MAIN) {
            fprintf(stderr, "  RECOMP_TRAP_NULL: not available -- the host page "
                    "is %ld bytes, so trapping guest page zero would also trap "
                    "the TIB at 0x%08X\n", host_page, XBOX_TIB_MAIN);
        } else {
            if (VirtualProtect(g_memory_base, 0x1000, PAGE_NOACCESS, &old_protect)) {
                fprintf(stderr, "  guest page 0 is PAGE_NOACCESS"
                                " (null dereferences fault)\n");
            }
        }
    }

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
         * the framebuffer window's title bar. */
        DWORD cert_off = *(const DWORD *)(xbe + 0x118) - base_addr;
        if (cert_off + 0x0C + 80 <= xbe_size) {
            extern void xbox_FramebufferWindowSetTitle(const uint16_t *, int);
            xbox_FramebufferWindowSetTitle(
                (const uint16_t *)(xbe + cert_off + 0x0C), 40);
        }
        int sections_short = 0;
        size_t total_bytes = 0;

        if (num_sections > 64) num_sections = 64;  /* sanity cap */

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            /* Zero the full virtual size first (handles BSS) */
            memset(XBOX_VA(sec_va), 0, sec_vsize);

            /*
             * Copy initialized data from XBE.
             *
             * A section whose raw data runs past the end of the buffer is a
             * truncated or corrupt image, not a BSS section, and it must not
             * be counted among the sections loaded. Reporting it as loaded is
             * how a 4MB title read through a 1MB buffer produced "Loaded
             * 17/17 sections" with every byte of every section still zero --
             * including the kernel thunk table, which then resolved 0 imports
             * and looked like a title that calls no kernel functions.
             */
            int have_data = (copy_size == 0) ||
                            (sec_raw_off + copy_size <= xbe_size);
            if (copy_size > 0 && have_data) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            } else if (!have_data) {
                fprintf(stderr,
                        "  WARNING: section %u (%s) raw data 0x%08X+%u runs past "
                        "the %zu-byte image -- left zeroed\n",
                        si, sec_name, sec_raw_off, copy_size, xbe_size);
                sections_short++;
            }

            /* Every loaded section, executable or not. Anything that writes
             * guest memory from outside the title -- the pushbuffer executor
             * clearing a surface, say -- needs to know where the title itself
             * lives, because scribbling on it is not a rendering artefact, it
             * is the title's code and globals gone. */
            if (!g_xbox_image_lo || sec_va < g_xbox_image_lo)
                g_xbox_image_lo = sec_va;
            if (sec_va + sec_vsize > g_xbox_image_hi)
                g_xbox_image_hi = sec_va + sec_vsize;

            /* Executable sections define the range indirect calls may target.
             * XBE section flag 0x04 is EXECUTABLE. */
            if (*(const DWORD *)(sh + SECTHDR_FLAGS) & 0x00000004u) {
                if (!g_xbox_code_lo || sec_va < g_xbox_code_lo)
                    g_xbox_code_lo = sec_va;
                if (sec_va + sec_vsize > g_xbox_code_hi)
                    g_xbox_code_hi = sec_va + sec_vsize;
            }

            if (have_data) {
                sections_loaded++;
                total_bytes += copy_size;
            }

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "");
        }

        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);
        if (sections_short) {
            fprintf(stderr,
                    "  ERROR: %d section(s) had no data in the image -- the XBE "
                    "is truncated or was read short; the title will not run\n",
                    sections_short);
        }
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /*
     * Populate the fake Thread Information Block (TIB) at Xbox VA 0x0.
     *
     * The original Xbox code uses fs:[offset] to read per-thread data,
     * but the recompiler drops the fs: segment prefix and generates
     * MEM32(offset) instead. Since we mapped low memory (0x0-0xFFFF),
     * we populate the TIB fields that game code accesses:
     *
     *   fs:[0x00] = SEH exception list (-1 = end of chain)
     *   fs:[0x04] = stack base (top of stack)
     *   fs:[0x08] = stack limit (bottom of stack)
     *   fs:[0x18] = self pointer (TIB address)
     *   fs:[0x20] = KPCR Prcb pointer (→ fake structure)
     *   fs:[0x28] = TLS / RW engine context pointer
     *
     * The fake structures come from the guest heap, which starts above the
     * image. They used to sit at fixed addresses (0x00700000, 0x00760000,
     * 0x00761000, 0x00770000) on the assumption that this was free BSS, but
     * it is only free for small images: Conker: Live & Reloaded's .data runs
     * to 0x00881A64 and keeps its own globals at 0x00770000, right where the
     * main thread's TLS block was. The title then wrote its globals over TLS
     * slot 0 (what SetLastError writes through) and started with TLS bytes in
     * globals it expected to be zero. Nothing faults; the pages are mapped
     * and writable. Same failure as the worker stacks in xbox_AllocThreadStack.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))

        /* Fake TIB at address 0x0 */
        MEM32_INIT(XBOX_FS_BASE + 0x00, 0xFFFFFFFF);       /* SEH: end of chain */
        MEM32_INIT(XBOX_FS_BASE + 0x04, XBOX_STACK_TOP);   /* Stack base (high address) */
        MEM32_INIT(XBOX_FS_BASE + 0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
        MEM32_INIT(XBOX_FS_BASE + 0x18, XBOX_FS_BASE);     /* Self pointer */

        /*
         * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer.
         * Game code reads [fs:[0x20] + 0x250] which on the real Xbox
         * accesses a D3D cache structure. We set it to 0 so the read
         * at offset 0x250 returns 0, causing the cache init to be skipped.
         */
        /* A zeroed block rather than a null pointer. The read is
         * [fs:[0x20] + 0x250], and this used to be left at 0 so that read
         * landed on guest address 0x250 and returned zero by accident -- which
         * only worked while page zero was mapped. Pointing at real zeroed
         * memory says the same thing to the title and survives that page being
         * unmapped, which is what makes a genuine null dereference visible. */
        /* Zeroed KPCR Prcb stand-in (xbox_HeapAlloc zero-fills). */
        uint32_t fake_prcb_va = xbox_HeapAlloc(0x400, 16);
        MEM32_INIT(XBOX_FS_BASE + 0x20, fake_prcb_va);

        /*
         * fs:[0x28] - Thread local storage / RW engine context.
         * The RW engine reads [fs:[0x28] + 0x28] to get a pointer
         * to its data area. We allocate a fake structure and a 256 KB
         * data buffer for it.
         */
        uint32_t fake_tls_va    = xbox_HeapAlloc(0x1000, 16);
        uint32_t fake_rwdata_va = xbox_HeapAlloc(0x40000, 4096);
        #define FAKE_TLS_VA     fake_tls_va
        #define FAKE_RWDATA_VA  fake_rwdata_va

        MEM32_INIT(XBOX_FS_BASE + 0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        /*
         * XBE TLS directory.
         *
         * An image with __declspec(thread) data carries one, and on hardware
         * the loader acts on it. Nothing here did, so thread-local access read
         * whatever memory happened to be under fs:[4].
         *
         * Xbox reaches thread-local data through NtTib.StackBase -- fs:[4] --
         * not Win32's fs:[0x2C], and the block sits BELOW that pointer: the
         * image's entry point computes its own index, negative, as
         * -(blocksize/4). Wreckless does this at guest 0x000EB57E and arrives
         * at -5 for its 20-byte block, so [fs:[4] + index*4] is the block's
         * first dword. The rounding below mirrors that arithmetic exactly,
         * because fs:[4] has to land where the title's own index says it is.
         *
         * The index itself is deliberately NOT written here: the title
         * computes and stores it. What the loader owes it is a block in the
         * right place.
         *
         * Slot 0 holds a pointer to per-thread data -- XAPI's SetLastError is
         * [[fs:[4] + index*4] + 4] = err -- so it gets a zeroed block rather
         * than being left NULL, which had SetLastError writing the error code
         * over fs:[4] itself and the next call faulting at guest 0xFFFFFFEF.
         *
         * ponytail: one block for the whole process, not one per thread.
         * Every guest thread therefore shares LastError. Give this a per-thread
         * allocation when a title is observed to care.
         */
        {
            DWORD tls_dir_va = *(const DWORD *)(xbe + XBE_TLS_ADDR_OFFSET);

            if (tls_dir_va) {
                const uint32_t *tls = (const uint32_t *)XBOX_VA(tls_dir_va);
                uint32_t data_start = tls[0];
                uint32_t data_end   = tls[1];
                uint32_t zero_fill  = tls[4];
                uint32_t init_size  = (data_end > data_start)
                                    ? data_end - data_start : 0;
                uint32_t total      = ((init_size + zero_fill + 0xF) & ~0xFu) + 4;
                /* Image TLS data, then what slot 0 points at (64 bytes), in
                 * one zeroed block -- the same shape xbox_AllocThreadTib
                 * gives worker threads. */
                uint32_t block_va   = xbox_HeapAlloc(((total + 0xF) & ~0xFu) + 64, 16);
                #define FAKE_TLS_BLOCK_VA  block_va
                #define FAKE_TLS_THREAD_VA (block_va + ((total + 0xF) & ~0xFu))

                if (init_size)
                    memcpy(XBOX_VA(FAKE_TLS_BLOCK_VA),
                           XBOX_VA(data_start), init_size);

                MEM32_INIT(FAKE_TLS_BLOCK_VA, FAKE_TLS_THREAD_VA);
                MEM32_INIT(XBOX_FS_BASE + 0x04, FAKE_TLS_BLOCK_VA + total);

                g_tls_template_va = FAKE_TLS_BLOCK_VA;
                g_tls_total       = total;

                fprintf(stderr, "  TLS: %u-byte block at 0x%08X,"
                        " fs:[4] = 0x%08X (index will be %d)\n",
                        total, FAKE_TLS_BLOCK_VA, FAKE_TLS_BLOCK_VA + total,
                        -(int)(total / 4));
            }
        }
        #undef FAKE_TLS_BLOCK_VA
        #undef FAKE_TLS_THREAD_VA

        fprintf(stderr, "  TIB: fake TIB at VA 0x%X, TLS at 0x%08X, RW data at 0x%08X\n",
                XBOX_FS_BASE, FAKE_TLS_VA, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly; nothing here depends on the aliasing.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingW(
            INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
            0, (DWORD)XBOX_CONTIG_SIZE, NULL);
        g_contig_memory = g_contig_mapping
            ? MapViewOfFileEx(g_contig_mapping, FILE_MAP_ALL_ACCESS,
                              0, 0, XBOX_CONTIG_SIZE, (LPVOID)contig_native)
            : NULL;
        if (!g_contig_memory)
            g_contig_memory = VirtualAlloc(
                (LPVOID)contig_native,
                XBOX_CONTIG_SIZE,
                MEM_RESERVE | MEM_COMMIT,
                PAGE_READWRITE
            );
        if (g_contig_memory) {
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE);
        } else {
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X failed "
                    "(error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, (unsigned long)GetLastError());
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        g_nv2a_memory = VirtualAlloc(
            (LPVOID)nv2a_native,
            XBOX_NV2A_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        /* The pushbuffer survey rides on the same poll, so either
         * variable arms it. */
        s_nv2a_trace_lines = getenv("RECOMP_NV2A_TRACE") != NULL;
        s_nv2a_trace = s_nv2a_trace_lines
                    || getenv("RECOMP_PB_SCAN") != NULL
                    || getenv("RECOMP_PB_EXEC") != NULL;
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, (unsigned long)GetLastError());
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = VirtualAlloc(
            (LPVOID)mcpx_native,
            XBOX_MCPX_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            /* AC'97 codec ready.
             *
             * DirectSound resets the codec by setting a bit in 0xFEC0012C and
             * then polls 0xFEC00130 for bit 8 a thousand times waiting for the
             * codec to come up. On zeroed registers that bit never appears, so
             * the wait times out and DirectSoundCreate returns DSERR_NODRIVER
             * (0x88780078).
             *
             * That failure is not confined to audio. Wreckless initialises its
             * whole engine object behind `if (DirectSoundCreate() >= 0)`, so a
             * failed create skips the initialisation, leaves the object's table
             * pointer null, and the null propagates: a null-derived divisor
             * produces a NaN transform matrix, which produces a garbage index,
             * which crashes. Reporting the codec as present is what lets the
             * engine initialise at all.
             *
             * The aperture is plain memory, so setting the bit once is enough:
             * nothing clears it, and the poll reads it on the first pass. */
            #define MCPX_AC97_CODEC_STATUS 0x00400130u   /* 0xFEC00130 */
            #define MCPX_AC97_CODEC_READY  0x00000100u
            /* Opt-in, and not because it is wrong.
             *
             * Reporting the codec is the correct answer -- DSERR_NODRIVER is
             * not what hardware returns -- but it is only correct as far as it
             * goes. DirectSound then hands the audio DSP a command block in
             * RAM and spins until the DSP clears it, and there is no DSP here,
             * so the title trades a late crash for an early hang: 44 assets
             * loaded and then a fault, versus one asset and a stall in audio
             * init. Until the DSP handshake is answered, the honest default is
             * the failure that gets further, with the correct behaviour one
             * variable away. */
            if (getenv("RECOMP_AC97_READY")) {
                /* The APU's registers have to fault so they can be routed to
                 * the emulated APU, which is the half that answers the DSP
                 * handshake. Backed as plain memory the guest's writes go
                 * nowhere the APU can see, so it initialises and then waits
                 * forever. Only the APU's own 512K is unmapped: AC'97 above it
                 * stays plain memory, which is what the codec-ready bit needs.
                 *
                 * Enabled by the same variable, because neither half is any
                 * use without the other. */
                /* Registers and the VP only (0x00000-0x2FFFF). The GP and EP
                 * windows above them (0x30000-0x7FFFF) are the DSPs' own
                 * X/Y/P memories, which behave as RAM on hardware and which
                 * the APU model does not implement -- it drops writes there
                 * and reads back 0. Trapping them bought nothing, and cost a
                 * fault on any access the MMIO decoder cannot emulate:
                 * Burnout 3's DirectSound bulk-copies DSP memory with
                 * rep movsd, which the lifter lowers to a host memcpy, and
                 * that faulted at 0xFE830B78 with no way to resume. Plain
                 * memory keeps what the title writes. */
                enum { APU_TRAP_BYTES = 0x00030000 };
                DWORD old_protect;
                if (VirtualProtect((char *)g_mcpx_memory, APU_TRAP_BYTES,
                                   PAGE_NOACCESS, &old_protect))
                    g_apu_mmio_trapped = 1;
                /* Except each DSP window's last page (GP +0x3F000, EP
                 * +0x5F000): control registers, not DSP memory. GPRST/EPRST
                 * at +0xFFFC must reach the APU, whose boot ROM then loads
                 * program memory from scratch (apu_dsp.c). DirectSound reads
                 * EP program memory back and resets both DSPs on every
                 * DoWork while it holds 0. */
                int dsp_ctl_trapped = 0;
                if (g_apu_mmio_trapped
                    && VirtualProtect((char *)g_mcpx_memory + 0x3F000, 0x1000,
                                      PAGE_NOACCESS, &old_protect)
                    && VirtualProtect((char *)g_mcpx_memory + 0x5F000, 0x1000,
                                      PAGE_NOACCESS, &old_protect))
                    dsp_ctl_trapped = 1;
                if (g_apu_mmio_trapped)
                    fprintf(stderr, "  APU: 0x%08X..0x%08X trapped for MMIO"
                                    " (GP/EP DSP memory left as RAM%s)\n",
                            XBOX_MCPX_BASE, XBOX_MCPX_BASE + APU_TRAP_BYTES,
                            dsp_ctl_trapped ? ", their control pages trapped" : "");
                *(volatile uint32_t *)((char *)g_mcpx_memory
                                       + MCPX_AC97_CODEC_STATUS)
                    |= MCPX_AC97_CODEC_READY;
                /* Before the trap is armed: this write would otherwise be
                 * the first thing to fault. */
                ac97_arm_write_trap();
                fprintf(stderr, "  AC97: codec reported ready at 0x%08X"
                                " (DirectSound will initialise)\n",
                        XBOX_MCPX_BASE + MCPX_AC97_CODEC_STATUS);
            }
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, (unsigned long)GetLastError());
        }
    }

    /* Flash ROM aperture -- see XBOX_FLASH_BASE for why. */
    {
        uintptr_t flash_native = XBOX_FLASH_BASE + g_memory_offset;

        g_flash_memory = VirtualAlloc(
            (LPVOID)flash_native,
            XBOX_FLASH_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        if (g_flash_memory) {
            fprintf(stderr, "  Flash ROM aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, not a real BIOS image)\n",
                    XBOX_FLASH_SIZE / (1024 * 1024), XBOX_FLASH_BASE);
        } else {
            fprintf(stderr, "  WARNING: flash aperture at 0x%08X failed "
                    "(error %lu); a title reading flash will fault\n",
                    XBOX_FLASH_BASE, (unsigned long)GetLastError());
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : VirtualAlloc((LPVOID)kernel_native, KERNEL_PAGE_SIZE,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0;
        /* The tiled aperture is a specific architectural alias -- physical RAM
         * a second time at 0xF0000000, which is where titles render -- while
         * these mirrors are a generic emulation of the address wrap. When the
         * mapped size is large enough that a mirror would cover 0xF0000000,
         * the mirror wins the address and the tiled mapping fails with
         * ERROR_INVALID_ADDRESS; Half-Life 2 then faults on its first surface
         * write. The specific alias is worth more than one wrap mirror, so
         * skip any that would overlap it.
         *
         * Guest addresses, not host: mirror m covers guest
         * (m + 1) * g_memory_size. */
        uint64_t tiled_lo = XBOX_TILED_BASE;
        uint64_t tiled_hi = tiled_lo + xbox_TiledApertureSize();

        for (int m = 0; m < mirror_views(g_memory_size); m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t guest_lo = (uint64_t)(m + 1) * g_memory_size;
            uint64_t guest_hi = guest_lo + g_memory_size;

            if (guest_lo < tiled_hi && tiled_lo < guest_hi) {
                fprintf(stderr, "  Mirror %d: skipped, overlaps the tiled"
                                " aperture at 0x%08X\n",
                        m + 1, (unsigned)XBOX_TILED_BASE);
                continue;
            }
            /* Inside the reservation this hands back the slice we are about
             * to use; outside it (no reservation) this is a no-op on an
             * address we never held. */
            if (g_span_base)
                VirtualFree((LPVOID)mirror_base, g_memory_size, MEM_RELEASE);
            g_mirror_views[m] = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,
                g_memory_size,
                (LPVOID)mirror_base
            );
            if (g_mirror_views[m]) {
                mirrors_ok++;
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base,
                        (unsigned long)GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)\n",
                mirrors_ok, mirror_views(g_memory_size),
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)));
    }

    /* Guest address space above the mirrors, for titles that ask for a specific
     * high address. RECOMP_EXT_VMA; a no-op without it. Straight after the
     * mirrors, while a fixed host address is still likely to be free. */
    guest_vmem_init(g_memory_offset, g_memory_size,
                    (uint64_t)g_memory_size * (1u + (unsigned)mirror_views(g_memory_size)));

    /*
     * Tiled / write-combined aperture at 0xF0000000.
     *
     * The NV2A exposes physical RAM a second time here and titles render
     * through it. Wreckless's first surface write goes to guest 0xF1954000 --
     * the tiled alias of physical 0x01954000, already inside our RAM -- and
     * faulted because nothing was mapped there.
     *
     * A view of the same section rather than fresh storage: the title writes a
     * surface through the tiled address and reads it back through the normal
     * one, so the two have to be the same bytes. That is the whole reason the
     * RAM lives in a file mapping.
     */
    {
        uintptr_t tiled_native = XBOX_TILED_BASE + g_memory_offset;
        size_t tiled_size = xbox_TiledApertureSize();
        /* A view of the CONTIGUOUS window, not of RAM.
         *
         * On hardware all three -- physical P, 0x80000000+P and 0xF0000000+P
         * -- are one and the same memory. Here they cannot be: the XBE image
         * is loaded at its own VA in the RAM mapping, so aliasing the
         * contiguous window onto RAM would drop a title's pinned physical
         * pools on top of its own code (Halo pins 3.4 MB at 0x61000, which is
         * inside its image). The contiguous window therefore has separate
         * storage, and the question becomes which of the two the tiled
         * aperture should be a view of.
         *
         * It is the contiguous one. A tiled address is a GPU surface address
         * by construction, and GPU surfaces come from
         * MmAllocateContiguousMemory -- so the pairing that has to hold is
         * tiled to contiguous. Against RAM instead, Half-Life 2's loader wrote
         * every decoded video frame through 0xF1C63000 while D3D sampled the
         * texture at 0x81C63000, and the sampler read zeros: 1.8 billion black
         * pixels rasterised, perfectly, from an empty texture.
         */
        if (tiled_size > XBOX_CONTIG_SIZE)
            tiled_size = XBOX_CONTIG_SIZE;
        g_tiled_view = g_contig_mapping
            ? MapViewOfFileEx(
                g_contig_mapping,
                FILE_MAP_ALL_ACCESS,
                0, 0,
                tiled_size,
                (LPVOID)tiled_native)
            : NULL;
        if (g_tiled_view) {
            /* Prove the alias rather than assert it. Everything the title
             * renders goes through this window and is read back through the
             * physical address, so if the two are not the same bytes the GPU
             * sees empty buffers and the screen stays black -- with nothing
             * anywhere to say why. One write and one read turns that into a
             * startup line. */
            {
                volatile uint32_t *via_tiled =
                    (volatile uint32_t *)((uintptr_t)(XBOX_TILED_BASE + 0x1000)
                                          + g_memory_offset);
                volatile uint32_t *via_contig =
                    (volatile uint32_t *)((uintptr_t)(XBOX_CONTIG_BASE + 0x1000)
                                          + g_memory_offset);
                uint32_t saved = *via_contig;

                *via_tiled = 0xA5C30F17u;
                if (*via_contig != 0xA5C30F17u)
                    fprintf(stderr, "  WARNING: tiled aperture does NOT alias"
                            " the contiguous window (wrote A5C30F17, read"
                            " %08X) -- the GPU will sample empty textures\n",
                            *via_contig);
                else
                    fprintf(stderr, "  Tiled aperture alias verified"
                            " (tiled 0x%08X == contiguous 0x%08X)\n",
                            XBOX_TILED_BASE, XBOX_CONTIG_BASE);
                *via_contig = saved;
            }
            fprintf(stderr, "  Tiled aperture: %u MB at Xbox VA 0x%08X"
                    " (aliases the contiguous window)\n",
                    (unsigned)(g_memory_size / (1024 * 1024)),
                    XBOX_TILED_BASE);
        } else {
            fprintf(stderr, "  WARNING: tiled aperture at 0x%08X failed"
                    " (error %lu); rendering writes will fault\n",
                    XBOX_TILED_BASE, (unsigned long)GetLastError());
        }
    }

    xbox_WatchInit();
    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* The apertures. Left mapped, a second init cannot place them: the first
     * run still owns 0x80000000, 0xFD000000, 0xFE800000, 0xFF000000 and the
     * tiled alias, and every one of those comes back as "failed" while init
     * still returns TRUE because they are best-effort. The result is a layout
     * that looks initialised and has no device apertures at all. */
    if (g_tiled_view) {
        UnmapViewOfFile(g_tiled_view);
        g_tiled_view = NULL;
    }
    if (g_contig_memory) {
        VirtualFree(g_contig_memory, 0, MEM_RELEASE);
        g_contig_memory = NULL;
    }
    if (g_mcpx_memory) {
        VirtualFree(g_mcpx_memory, 0, MEM_RELEASE);
        g_mcpx_memory = NULL;
    }
    if (g_flash_memory) {
        VirtualFree(g_flash_memory, 0, MEM_RELEASE);
        g_flash_memory = NULL;
    }

    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }

    guest_vmem_shutdown();

    /* Whatever is left of the base+mirrors reservation. The views carved out
     * of it are already unmapped above; this releases the range itself. */
    if (g_span_base) {
        VirtualFree(g_span_base, g_span_size, MEM_RELEASE);
        g_span_base = NULL;
        g_span_size = 0;
    }
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

/* Bump allocator for pure address-space reservations, above RAM.
 *
 * A MEM_RESERVE costs no memory on real hardware -- it takes address space out
 * of a 4 GB range, not pages out of the 64 MB the console has -- so titles
 * reserve far more than exists and commit a fraction. Satisfying that out of
 * the RAM heap does not work: Half-Life 2 asks for 128 MB and then 200 MB, and
 * clamping those to what the heap can back left it sub-allocating across a
 * range it believed it owned, walking past the top of RAM and aliasing low
 * memory through the mirrors.
 *
 * So reservations come from the mapped space *above* RAM instead. Those pages
 * are already backed and distinct, nothing else hands them out, and a commit
 * inside one is a no-op because it is real memory already.
 *
 * Returns 0 when the mapping is no larger than RAM -- the default for titles
 * that never call xbox_SetMapSize -- which leaves the old behaviour untouched.
 *
 * ponytail: a bump allocator with no free. A reservation is address space, the
 * range is large, and a title that reserves and releases repeatedly would need
 * a real allocator; none has yet.
 */
static uint32_t g_reserve_next;

uint32_t xbox_ReserveAlloc(uint32_t size, uint32_t align)
{
    uint32_t base;

    if (g_memory_size <= g_xbox_total_ram || size == 0)
        return 0;
    if (!align)
        align = 4096;
    if (!g_reserve_next)
        g_reserve_next = (uint32_t)g_xbox_total_ram;

    base = (g_reserve_next + align - 1) & ~(align - 1);
    if ((size_t)base + size > g_memory_size)
        return 0;
    g_reserve_next = base + size;
    return base;
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
static uint32_t g_heap_next = XBOX_HEAP_BASE;

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/* Guest threads allocate at once (audio, movie and streaming threads next to
 * the main one), and the table above is shared state. */
static SRWLOCK g_heap_lock = SRWLOCK_INIT;

/* RECOMP_HEAP_RECLAIM: give memory back properly.
 *
 * Reuse below hands a whole freed block to whatever asks next, however small,
 * and freeing skips over the empty slots that merging leaves behind, so a
 * title that allocates and frees a lot drains the heap far faster than it
 * uses it. Fixing that changes which address every later allocation gets, in
 * every title that ever frees, so it is off unless asked for. Read once: the
 * heap is hit constantly and the answer does not change. */
int xbox_HeapReclaimEnabled(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_HEAP_RECLAIM") != NULL;
    return on;
}

/* Insert a free block at index `at`, keeping address order. Reuses an empty
 * slot (size 0, left behind by coalescing) when one is already there. */
static int heap_insert_free(int at, uint32_t addr, uint32_t size)
{
    if (!(at < g_heap_block_count && g_heap_blocks[at].size == 0)) {
        if (g_heap_block_count >= XBOX_HEAP_MAX_BLOCKS)
            return 0;
        memmove(&g_heap_blocks[at + 1], &g_heap_blocks[at],
                (size_t)(g_heap_block_count - at) * sizeof g_heap_blocks[0]);
        g_heap_block_count++;
    }
    g_heap_blocks[at].addr = addr;
    g_heap_blocks[at].size = size;
    g_heap_blocks[at].free = 1;
    return 1;
}

/* Take exactly `size` bytes, aligned, out of the first free block that has room
 * for them; what is left in front of and behind the piece stays free. Returns 0
 * when no free block fits. Caller holds g_heap_lock. */
static uint32_t heap_carve_free(uint32_t size, uint32_t alignment)
{
    for (int i = 0; i < g_heap_block_count; i++) {
        uint32_t a, start, end, front, back;
        if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size)
            continue;
        a = g_heap_blocks[i].addr;
        start = (a + alignment - 1) & ~(alignment - 1);
        end = a + g_heap_blocks[i].size;
        if (start + size > end || start + size < start)
            continue;   /* not enough room once aligned */
        front = start - a;
        back = end - (start + size);
        if (front && !heap_insert_free(i, a, front))
            continue;   /* table full: leave this block alone */
        if (front)
            i++;        /* the taken piece moved up one slot */
        g_heap_blocks[i].addr = start;
        g_heap_blocks[i].size = size;
        g_heap_blocks[i].free = 0;
        if (back && !heap_insert_free(i + 1, start + size, back))
            g_heap_blocks[i].size += back;   /* table full: keep it attached */
        memset((void *)((uintptr_t)start + g_memory_offset), 0, size);
        return start;
    }
    return 0;
}

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; worker
 * stacks are carved from the bottom upward so the two cannot meet until the
 * whole 8 MB is gone. Xbox VAs, not host memory: recompiled code addresses its
 * stack through MEM32() like any other Xbox pointer.
 */
uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment);

#define XBOX_THREAD_STACK_SIZE  (512 * 1024)
#define XBOX_MAX_THREAD_STACKS  8

static int g_thread_stacks_used = 0;

/* A TIB and TLS block for a newly spawned guest thread.
 *
 * A TIB is per-thread on the console and was per-process here: one address,
 * 0x1000, for everyone. Two things live in it that must not be shared. fs:[0]
 * is the SEH chain head, so two threads unwinding at once walk each other's
 * frames. fs:[4] points at the image's TLS block, whose slot 0 is the CRT's
 * per-thread data -- errno, the locale, and the bookkeeping _lock() uses to
 * decide who owns which lock.
 *
 * Half-Life 2 deadlocked on the last of those: two threads inside _lock(),
 * each holding the CRT lock the other was waiting for, because "which thread
 * am I" was a single shared answer.
 *
 * The new block is a copy of the template the loader built, so a thread starts
 * with the image's initialised thread-local data rather than zeros, and its
 * own per-thread structure behind slot 0.
 */
uint32_t xbox_AllocThreadTib(void)
{
    /* XBOX_VA is scoped to the loader; the same arithmetic, spelled here. */
    #define TIB_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
    const uint32_t tib_size = 0x40;
    uint32_t tib, block, thread_data, total;

    if (!g_tls_total)
        return 0;                    /* image has no TLS; nothing to copy */

    total = g_tls_total;
    tib = xbox_HeapAlloc(tib_size + total + g_tls_thread_size, 16);
    if (!tib)
        return 0;
    block       = tib + tib_size;
    thread_data = block + total;

    /* The TIB itself, copied so stack bounds and the fields the title filled
     * in are inherited, then the two that must not be. */
    memcpy(TIB_VA(tib), TIB_VA(XBOX_TIB_MAIN), tib_size);
    memcpy(TIB_VA(block), TIB_VA(g_tls_template_va), total);
    memset(TIB_VA(thread_data), 0, g_tls_thread_size);

    *(uint32_t *)TIB_VA(tib + 0x00) = 0xFFFFFFFFu;   /* own SEH chain    */
    *(uint32_t *)TIB_VA(block)      = thread_data;   /* slot 0           */
    *(uint32_t *)TIB_VA(tib + 0x04) = block + total; /* fs:[4], see above*/

    return tib;
    #undef TIB_VA
}

uint32_t xbox_AllocThreadStack(void)
{
    uint32_t base;

    if (g_thread_stacks_used >= XBOX_MAX_THREAD_STACKS) {
        return 0;
    }

    /* From the heap, not from XBOX_STACK_BASE.
     *
     * The stack region begins at 0x00780000, which is fine only while the
     * title's image ends below that. Half-Life 2's image runs to 0x009B68C0,
     * so the first thread stack (0x00780000..0x00800000) landed inside its
     * .rdata and .data: the worker spawned during engine init wrote its
     * frames over the game's own static data. Nothing faults -- the pages are
     * mapped and writable -- so it shows up later as globals that were
     * correct when written and wrong when read.
     *
     * The heap already starts above the image and knows how big it is, so
     * taking slices from it is correct for any image size instead of only
     * for small ones.
     */
    base = xbox_HeapAlloc(XBOX_THREAD_STACK_SIZE, 4096);
    if (!base)
        return 0;
    g_thread_stacks_used++;

    /* Top of the slice, 16-byte aligned, growing down. */
    return base + XBOX_THREAD_STACK_SIZE - 16;
}

/* Give a worker's stack back when the worker ends.
 *
 * The counter used to only ever go up, so a title that creates and destroys
 * threads ran the pool dry no matter how few were alive at once. The Xbox
 * Dashboard spawns one worker per ambient WAV and terminates it before loading
 * the next; after XBOX_MAX_THREAD_STACKS files the pool was empty and
 * PsCreateSystemThreadEx fell back to running the worker inline. That fallback
 * is a deadlock here rather than a slowdown: the worker ran to completion
 * before the caller reached its wait, so the main thread then waited forever on
 * events whose only signaller had already finished. It looked like an audio
 * hang, three layers away from the cause.
 *
 * Takes the value AllocThreadStack returned, so callers never do the arithmetic.
 */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (!stack_top)
        return;
    xbox_HeapFree(stack_top + 16 - XBOX_THREAD_STACK_SIZE);
    if (g_thread_stacks_used > 0)
        g_thread_stacks_used--;
}

/* Bump allocator over the contiguous window mapped at XBOX_CONTIG_BASE.
 *
 * MmAllocateContiguousMemory hands back physical memory, and on Xbox physical
 * page P is visible at 0x80000000 + P. Drivers rely on that being an exact
 * round trip: Xbox D3D writes its pushbuffer position to the NV2A as
 * `VA & 0x0FFFFFFF` and reads the GPU's position back as `GET | 0x80000000`,
 * then compares the two. That holds for any address in this window and for
 * nothing in the general heap, whose position depends on what the title
 * reserved first -- Half-Life 2 reserves 128 MB and then 200 MB before D3D
 * allocates its pushbuffer, which put the buffer at 0x15782000 and left the
 * engine comparing 0x857844C0 against it forever.
 *
 * Grows up from the base; XBOX_GPU_INSTANCE_DEFAULT is carved off the top by
 * the GPU-instance bridge, so the two do not meet until the window is full.
 * Without RECOMP_HEAP_RECLAIM never freed: contiguous blocks are framebuffers
 * and pushbuffers, which a title allocates once. */
/* Starts one page in. Physical page 0 is never handed out by the real
 * kernel, and the XDK's USB stack relies on that: XPP carves its host
 * controller structures from a private 0xFE0-byte arena ending at
 * 0x80001000 (sub_00365454 in Burnout 3), with no allocation call at all.
 * Starting at the base gave that same page to the title's first
 * MmAllocateContiguousMemory -- XAPI's launch data page -- and whichever
 * wrote last won. The symptom was timing-dependent: enumeration worked
 * when logging slowed the title down and otherwise stopped in the root
 * port reset, walking a device whose parent pointer had been overwritten. */
static uint32_t g_contig_next = XBOX_CONTIG_BASE + 0x1000u;

/* Under RECOMP_HEAP_RECLAIM, blocks handed out in address order, so
 * MmFreeContiguousMemory can give them back. "Allocated once" holds for
 * framebuffers and pushbuffers but not for titles that keep textures and
 * vertex data here: one title (T()NY) frees its title-screen scene and
 * allocates the first mission's, and with a bump allocator the 64 MB window
 * ran out on the first character model.
 * Freed blocks are reused first-fit and merge with free neighbours; the bump
 * pointer only grows, so xbox_ContiguousAllocatedBytes keeps its meaning.
 * Without the switch nothing is tracked and the arena is the bump allocator.
 * ponytail: linear scan over at most CONTIG_MAX_BLOCKS; a size-bucketed free
 * list if a title ever allocates here thousands of times a frame. */
#define CONTIG_MAX_BLOCKS 16384
static struct { uint32_t addr, size; int free; } g_contig_blocks[CONTIG_MAX_BLOCKS];
static int g_contig_block_count;
static SRWLOCK g_contig_lock = SRWLOCK_INIT;

static void contig_insert(int at, uint32_t addr, uint32_t size, int is_free)
{
    if (g_contig_block_count >= CONTIG_MAX_BLOCKS || size == 0)
        return;                        /* table full: the piece is simply not tracked */
    memmove(&g_contig_blocks[at + 1], &g_contig_blocks[at],
            (g_contig_block_count - at) * sizeof g_contig_blocks[0]);
    g_contig_blocks[at].addr = addr;
    g_contig_blocks[at].size = size;
    g_contig_blocks[at].free = is_free;
    g_contig_block_count++;
}

/* Does [a, a + size) lie within physical [low, high]? */
static int contig_in_range(uint32_t a, uint32_t size, uint32_t low, uint32_t high)
{
    uint64_t p = (uint64_t)a - XBOX_CONTIG_BASE;
    return p >= low && p + size - 1 <= high;
}

/* Take [a, a + size) out of free block i; what is left either side stays free. */
static void contig_carve(int i, uint32_t a, uint32_t size)
{
    uint32_t start = g_contig_blocks[i].addr;
    uint32_t end = start + g_contig_blocks[i].size;

    g_contig_blocks[i].addr = a;
    g_contig_blocks[i].size = size;
    g_contig_blocks[i].free = 0;
    if (end > a + size) contig_insert(i + 1, a + size, end - (a + size), 1);
    if (a > start)      contig_insert(i, start, a - start, 1);
}

/* The highest aligned piece of a free block inside physical [low, high], or 0.
 * Highest, as the console's kernel searches: it serves contiguous memory from
 * the top down, so low pages stay free for exactly these requests. */
static uint32_t contig_fit_top(uint32_t size, uint32_t alignment,
                               uint32_t low, uint32_t high, int *block)
{
    uint64_t lo = (uint64_t)XBOX_CONTIG_BASE + low;
    uint64_t hi = (uint64_t)XBOX_CONTIG_BASE + high + 1;
    uint32_t best = 0;
    int i;

    for (i = 0; i < g_contig_block_count; i++) {
        uint64_t start = g_contig_blocks[i].addr;
        uint64_t end = start + g_contig_blocks[i].size, a;
        if (!g_contig_blocks[i].free)
            continue;
        if (start < lo) start = lo;
        if (end > hi) end = hi;
        if (end < start + size)
            continue;
        a = (end - size) & ~(uint64_t)(alignment - 1);
        if (a >= start && a > best) {
            best = (uint32_t)a;
            *block = i;
        }
    }
    return best;
}

/* Contiguous memory with the physical range MmAllocateContiguousMemoryEx asks
 * for. low/high are physical; 0 and 0xFFFFFFFF mean anywhere.
 *
 * The arena counts upwards, so a request whose highest acceptable address is
 * below where it has got to cannot be served the normal way. Xbox D3D asks
 * exactly that for its visibility-test result pages: XMemAlloc(0x1000,
 * 0xA1800000), highest 0x00800000, because NV097_GET_REPORT carries only 24
 * bits of address and D3D sends (page & 0x0EFFFFFF) | type << 24. Served at
 * physical 0x02A73000, every report Conker's intro asked for landed 16 MB
 * lower, at 0x00A73000 -- in the middle of D3D's own pushbuffer -- and each
 * one replaced four command words with a report. When the executor reached
 * them it ran off into stale words and junk: surface pitch, front face,
 * blend state all wrong for the rest of the scene (Berri's room black,
 * objects see-through, run 20261014_021145).
 *
 * Such a request takes the highest fitting piece of memory the title has
 * freed (Conker frees a 10 MB block at the bottom early on), as the console
 * would. Freed blocks are therefore always tracked; without
 * RECOMP_HEAP_RECLAIM they serve only these requests, so every other
 * allocation lands exactly where it did before. */
uint32_t xbox_ContiguousAllocEx(uint32_t size, uint32_t alignment,
                                uint32_t low, uint32_t high)
{
    uint32_t result = 0, bump;
    int reclaim = xbox_HeapReclaimEnabled();
    int i;

    if (alignment < 4096) alignment = 4096;
    if (high == 0 || high < low)       /* no usable range given: anywhere */
        low = 0, high = 0xFFFFFFFFu;
    /* A retail title's "below 64 MB" means all of the console's RAM. On a guest given a devkit's RAM
     * (xbox_SetTotalRam) it gets all of that: Conker's package loads ask for physical memory up to
     * 0x03FFFFFF and halted with no memory although the upper 64 MB was free. */
    if (g_xbox_total_ram > XBOX_TOTAL_RAM && (high == XBOX_TOTAL_RAM - 1u || high == XBOX_TOTAL_RAM))
        high = (uint32_t)g_xbox_total_ram - 1u;
    size = (size + 4095u) & ~4095u;
    if (size == 0) size = 4096;
    AcquireSRWLockExclusive(&g_contig_lock);

    if (reclaim) {
        /* A freed block first: carve the aligned piece, keep what is left free. */
        for (i = 0; i < g_contig_block_count; i++) {
            uint32_t a, end;
            if (!g_contig_blocks[i].free || g_contig_blocks[i].size < size)
                continue;
            a = (g_contig_blocks[i].addr + alignment - 1) & ~(alignment - 1);
            end = g_contig_blocks[i].addr + g_contig_blocks[i].size;
            if ((uint64_t)a + size > end || !contig_in_range(a, size, low, high))
                continue;
            contig_carve(i, a, size);
            result = a;
            break;
        }
    }

    bump = (g_contig_next + alignment - 1) & ~(alignment - 1);
    if (!result && !contig_in_range(bump, size, low, high)) {
        int blk = -1;
        result = contig_fit_top(size, alignment, low, high, &blk);
        if (result)
            contig_carve(blk, result, size);
        else
            fprintf(stderr, "  [CONTIG] nothing free in physical 0x%08X-0x%08X"
                    " for %u bytes; given 0x%08X, outside it\n",
                    low, high, size, bump);
    }

    if (!result) {
        result = bump;

        /* Leave the top of the window for GPU instance memory. */
        if ((uint64_t)result + size >
                (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE
                    - XBOX_GPU_INSTANCE_DEFAULT) {
            fprintf(stderr, "  [CONTIG] arena exhausted (%u requested, %u of %u used)\n",
                    size, g_contig_next - XBOX_CONTIG_BASE,
                    (unsigned)XBOX_CONTIG_SIZE);
            fflush(stderr);
            ReleaseSRWLockExclusive(&g_contig_lock);
            return 0;
        }
        if (result > g_contig_next)    /* the alignment gap stays usable */
            contig_insert(g_contig_block_count, g_contig_next,
                          result - g_contig_next, 1);
        contig_insert(g_contig_block_count, result, size, 0);
        g_contig_next = result + size;
    }
    ReleaseSRWLockExclusive(&g_contig_lock);

    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
    return result;
}

uint32_t xbox_ContiguousAlloc(uint32_t size, uint32_t alignment)
{
    return xbox_ContiguousAllocEx(size, alignment, 0, 0xFFFFFFFFu);
}

/* Give a block back. Returns 0 when the address is not one this arena
 * tracks, so the caller can try the general heap. Without
 * RECOMP_HEAP_RECLAIM a freed block is only reused for a request with a
 * highest address (xbox_ContiguousAllocEx). */
int xbox_ContiguousFree(uint32_t addr)
{
    int i, found = 0;

    AcquireSRWLockExclusive(&g_contig_lock);
    for (i = 0; i < g_contig_block_count; i++) {
        if (g_contig_blocks[i].addr != addr || g_contig_blocks[i].free)
            continue;
        g_contig_blocks[i].free = 1;
        found = 1;
        if (i + 1 < g_contig_block_count && g_contig_blocks[i + 1].free
                && g_contig_blocks[i].addr + g_contig_blocks[i].size == g_contig_blocks[i + 1].addr) {
            g_contig_blocks[i].size += g_contig_blocks[i + 1].size;
            memmove(&g_contig_blocks[i + 1], &g_contig_blocks[i + 2],
                    (g_contig_block_count - i - 2) * sizeof g_contig_blocks[0]);
            g_contig_block_count--;
        }
        if (i > 0 && g_contig_blocks[i - 1].free
                && g_contig_blocks[i - 1].addr + g_contig_blocks[i - 1].size == g_contig_blocks[i].addr) {
            g_contig_blocks[i - 1].size += g_contig_blocks[i].size;
            memmove(&g_contig_blocks[i], &g_contig_blocks[i + 1],
                    (g_contig_block_count - i - 1) * sizeof g_contig_blocks[0]);
            g_contig_block_count--;
        }
        break;
    }
    ReleaseSRWLockExclusive(&g_contig_lock);
    return found;
}

/* Size of the block at addr (MmQueryAllocationSize), 0 if not tracked. */
uint32_t xbox_ContiguousBlockSize(uint32_t addr)
{
    uint32_t r = 0;
    int i;

    if (!xbox_HeapReclaimEnabled())
        return 0;
    AcquireSRWLockShared(&g_contig_lock);
    for (i = 0; i < g_contig_block_count; i++)
        if (g_contig_blocks[i].addr == addr && !g_contig_blocks[i].free) {
            r = g_contig_blocks[i].size;
            break;
        }
    ReleaseSRWLockShared(&g_contig_lock);
    return r;
}

/* How much of the window has been handed out.
 *
 * Lets a caller holding a physical address decide whether it names contiguous
 * memory this runtime allocated. The pushbuffer executor needs exactly that:
 * a surface offset is physical, and only the window makes it addressable. */
uint32_t xbox_ContiguousAllocatedBytes(void)
{
    return g_contig_next - XBOX_CONTIG_BASE;
}


static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment);

/* Large blocks the title released (NtFreeVirtualMemory), kept for its next large
 * requests. Without RECOMP_HEAP_RECLAIM such a release did nothing, so a title
 * that takes a level's packages this way lost them with every load (Conker: 6 MB
 * a multiplayer match, the heap full at the fifth). Only requests of HEAP_PARK_MIN
 * and more look here, so every other allocation lands exactly where it did before.
 * A block released since the last large request was served waits one round: two
 * levels in a row never get the same address, by which a port may know the new one
 * from the old, and what still points into the old one reads what was there.
 * RECOMP_HEAP_PARK=0 turns it off. */
#define HEAP_PARK_MIN  (64u * 1024u)
#define HEAP_PARK_MAX  1024
static struct { uint32_t addr, size; int round; } g_heap_parked[HEAP_PARK_MAX];
static int g_heap_nparked;
static int g_heap_round, g_heap_round_used;    /* counts the releases that follow a large request */

static int heap_park_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_HEAP_PARK");
        on = !(e && *e == '0') && !xbox_HeapReclaimEnabled();
    }
    return on;
}

/* 1 = the block at this address (its start) is large and now waits for a new owner. */
int xbox_HeapPark(uint32_t xbox_va)
{
    int i, done = 0;
    if (!xbox_va || !heap_park_on())
        return 0;
    AcquireSRWLockExclusive(&g_heap_lock);
    for (i = 0; i < g_heap_block_count; i++)
        if (g_heap_blocks[i].addr == xbox_va && !g_heap_blocks[i].free)
            break;
    if (i < g_heap_block_count && g_heap_blocks[i].size >= HEAP_PARK_MIN && g_heap_nparked < HEAP_PARK_MAX) {
        int k;
        for (k = 0; k < g_heap_nparked && g_heap_parked[k].addr != xbox_va; k++)
            ;
        if (k == g_heap_nparked) {
            if (g_heap_round_used) {
                g_heap_round_used = 0;
                g_heap_round++;
            }
            g_heap_parked[k].round = g_heap_round;
            g_heap_parked[k].addr = xbox_va;
            g_heap_parked[k].size = g_heap_blocks[i].size;
            g_heap_nparked++;
        }
        done = 1;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
    return done;
}

/* The smallest parked block that holds the request; one more than twice as large only when `any`. */
static uint32_t heap_park_take(uint32_t size, uint32_t alignment, int any)
{
    int i, best = -1;
    uint32_t r;
    if (size < HEAP_PARK_MIN)
        return 0;
    g_heap_round_used = 1;
    for (i = 0; i < g_heap_nparked; i++)
        if ((any || g_heap_parked[i].round != g_heap_round) && g_heap_parked[i].size >= size && !(g_heap_parked[i].addr & (alignment - 1)) && (any || g_heap_parked[i].size / 2 <= size)
            && (best < 0 || g_heap_parked[i].size < g_heap_parked[best].size))
            best = i;
    if (best < 0)
        return 0;
    r = g_heap_parked[best].addr;
    g_heap_parked[best] = g_heap_parked[--g_heap_nparked];
    memset((void *)((uintptr_t)r + g_memory_offset), 0, size);
    return r;
}

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t r;

    AcquireSRWLockExclusive(&g_heap_lock);
    r = heap_alloc_locked(size, alignment);
    ReleaseSRWLockExclusive(&g_heap_lock);
    return r;
}

static int heap_parked_at(uint32_t addr)
{
    int k;
    for (k = 0; k < g_heap_nparked; k++)
        if (g_heap_parked[k].addr == addr)
            return k;
    return -1;
}

/* The heap is full and no parked block is large enough: neighbours that are all parked, joined into one (the first keeps the block's place in the table).
 * Blocks are recorded in address order; a gap of less than a page between two is what the next one's alignment left. */
static uint32_t heap_park_join(uint32_t size, uint32_t alignment)
{
    int i, j, k, from = -1;
    uint32_t end = 0;
    if (size < HEAP_PARK_MIN)
        return 0;
    for (i = 0; i < g_heap_block_count; i++) {
        const uint32_t at = g_heap_blocks[i].addr;
        if (!g_heap_blocks[i].size)
            continue;
        if (g_heap_blocks[i].free || heap_parked_at(at) < 0 || (from >= 0 && at - end >= 0x1000u))
            from = -1;
        if (g_heap_blocks[i].free || heap_parked_at(at) < 0)
            continue;
        if (from < 0) {
            if (at & (alignment - 1))
                continue;
            from = i;
        }
        end = at + g_heap_blocks[i].size;
        if (end - g_heap_blocks[from].addr < size)
            continue;
        for (j = from; j <= i; j++) {
            if (!g_heap_blocks[j].size)
                continue;
            k = heap_parked_at(g_heap_blocks[j].addr);
            g_heap_parked[k] = g_heap_parked[--g_heap_nparked];
            if (j != from)
                g_heap_blocks[j].addr = g_heap_blocks[j].size = 0;
        }
        g_heap_blocks[from].size = end - g_heap_blocks[from].addr;
        memset((void *)((uintptr_t)g_heap_blocks[from].addr + g_memory_offset), 0, size);
        return g_heap_blocks[from].addr;
    }
    return 0;
}

static uint32_t heap_alloc_locked(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    if (xbox_HeapReclaimEnabled()) {
        /* Take only what the request needs; see xbox_HeapReclaimEnabled(). */
        size = (size + 15) & ~15u;
        result = heap_carve_free(size, alignment);
        if (result)
            return result;
    } else {
        for (int i = 0; i < g_heap_block_count; i++) {
            if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
                continue;
            }
            if (g_heap_blocks[i].addr & (alignment - 1)) {
                continue;   /* wrong alignment for this request */
            }
            g_heap_blocks[i].free = 0;
            result = g_heap_blocks[i].addr;
            memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
            return result;
        }
    }

    if ((result = heap_park_take(size, alignment, 0)) != 0)
        return result;

    /* Align the next pointer */
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    if (result + size > XBOX_HEAP_TOP) {
        uint32_t kept = heap_park_take(size, alignment, 1);
        if (!kept)
            kept = heap_park_join(size, alignment);
        if (kept)
            return kept;
        fprintf(stderr, "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

/* How big is the block at this guest address?
 *
 * MmQueryAllocationSize and ExQueryPoolBlockSize both ask this, and both used
 * to answer 0 -- ExQueryPoolBlockSize by returning a literal, and
 * MmQueryAllocationSize by having no bridge at all. The host cannot answer it:
 * VirtualQuery on the translated address reports the size of the whole 64 MB
 * guest mapping, which is a worse answer than none. The block table already
 * has the real one, and it is the same table xbox_HeapFree matches against.
 *
 * Interior addresses count: a title that asks about a pointer it has walked
 * forward is asking about the block that contains it. Returns 0 for an address
 * this heap never handed out, which is what "not one of mine" has to look like.
 */
uint32_t xbox_HeapBlockSize(uint32_t xbox_va)
{
    int i;
    uint32_t r = 0;

    if (!xbox_va)
        return 0;
    AcquireSRWLockShared(&g_heap_lock);
    for (i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].free)
            continue;
        if (xbox_va >= g_heap_blocks[i].addr &&
            xbox_va <  g_heap_blocks[i].addr + g_heap_blocks[i].size) {
            r = g_heap_blocks[i].size - (xbox_va - g_heap_blocks[i].addr);
            break;
        }
    }
    ReleaseSRWLockShared(&g_heap_lock);
    return r;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    AcquireSRWLockExclusive(&g_heap_lock);
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. Under RECOMP_HEAP_RECLAIM the neighbour search steps
         * over the empty slots (size 0) earlier merges leave behind; without
         * that, one merge stops every later one dead. */
        {
            int n = i + 1, p = i - 1;
            if (xbox_HeapReclaimEnabled()) {
                while (n < g_heap_block_count && g_heap_blocks[n].size == 0) n++;
                while (p >= 0 && g_heap_blocks[p].size == 0) p--;
            }
            if (n < g_heap_block_count && g_heap_blocks[n].free &&
                g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[n].addr) {
                g_heap_blocks[i].size += g_heap_blocks[n].size;
                g_heap_blocks[n].size = 0;
                g_heap_blocks[n].addr = 0;
            }
            if (p >= 0 && g_heap_blocks[p].free &&
                g_heap_blocks[p].addr + g_heap_blocks[p].size == g_heap_blocks[i].addr) {
                g_heap_blocks[p].size += g_heap_blocks[i].size;
                g_heap_blocks[i].size = 0;
                g_heap_blocks[i].addr = 0;
            }
        }
        ReleaseSRWLockExclusive(&g_heap_lock);
        return;
    }
    ReleaseSRWLockExclusive(&g_heap_lock);
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}
