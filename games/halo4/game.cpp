// Halo 4: what the runtime asks of the game (runtime/game.h). Started by tools/slot.py; the parts
// below the namespace are Halo 4's own, found the way Halo 3's were (games/halo3/game.cpp).
#include <stdafx.h>
#include <game.h>
#include <thread>
#include <chrono>
#include <cstring>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <os/logger.h>

namespace game
{
    const char* Title()
    {
        return "Halo 4";
    }

    void RegisterExtraFunctions(Memory& memory)
    {
        // Halo 4 loads no title DLLs (its disc has none, unlike Halo 3's Waves audio).
        (void)memory;
    }

    const char* ThreadName(uint32_t startAddress, uint32_t startContext, uint32_t& entry)
    {
        // The engine names its threads itself (THREADNAME_INFO), as Halo 3 does: RENDER and AUDIO
        // are placed by name in os/thread_policy.cpp. Wwise's (WWISE_IO_THREAD and its kin) are
        // not placed yet: to be measured on the phone first.
        (void)startAddress;
        (void)startContext;
        (void)entry;
        return nullptr;
    }

    void AfterImageLoad()
    {
    }

    const char* RendererOptions()
    {
        // Xcompiler (2026-12-07, rend68): the loading screen's glow blur (ps 55F63E3AA294D3D0, three
        // draws of 208 texture reads a pixel on a 320x180 target, drawn only on loading screens:
        // not in a 13,125-draw gameplay capture) is not drawn. User's decision ("quita el efecto de
        // desenfoque"): with it a loading frame took ~77 ms of GPU (~12 fps) even after rend67, without
        // it ~28 ms, and the game loads at the pace of its frames. The live file can set the cvar back
        // ("cvar xnative_skip_pixel_shaders=0000000000000000" draws it again).
#if defined(__ANDROID__)
        // Xcompiler (2026-12-12, GPU audit): Halo 4 runs its own FXAA every frame (FXAA 3.11 for
        // the 360: ps 30D9E8685E137437 reads the resolved 1280x720 image with exponent biases 0,
        // -1 and -2, bugs/22 cmd 323-324), before the HUD. The port's present-time FXAA (Android
        // default "fxaa", hdr_present_ps.glsl) filtered that image a second time, HUD included
        // (~1.4 ms GPU on the Mali, 2026-12-07). The console showed the game's FXAA only. Live A/B:
        // "cvar xnative_anti_aliasing=fxaa" in xnative_skip.txt turns it back on. PC unchanged.
        // Unified: without it a plain "off" falls back to the legacy xnative_msaa (default 4x) and
        // the scene was drawn with MSAA 4x (measured on the POCO 12-12 17:50, AAPolicy line).
        return "xnative_skip_pixel_shaders=55F63E3AA294D3D0,xnative_anti_aliasing_unified=true,"
               "xnative_anti_aliasing=off";
#else
        return "xnative_skip_pixel_shaders=55F63E3AA294D3D0";
#endif
    }

    bool PauseMenuOpen()
    {
        return false;
    }
}

// ---- XAPI fibers (runtime/cpu/guest_fiber.h) --------------------------------------------------
// Halo 4's statically linked XAPI has the same fibers as Halo 3's (games/halo3/game.cpp): a
// 2640-byte block per fiber, +0 parameter, +4/+8/+12 stack allocation/base/limit, +28 LR, +48 r1,
// +152..+288 r14-r31, +296 CR, +304 FPSCR, +1616.. v64-v127; TEB+356 is the current fiber. The
// switch, which loads another fiber's r1 and LR, cannot run as recompiled code and goes to host
// fibers. Addresses (2026-11-24):
//   83286E80 ConvertThreadToFiber(parameter)   (ERROR_ALREADY_FIBER 1280 when the thread is one)
//   83286F10 ConvertFiberToThread()             (ERROR_ALREADY_THREAD 1281 when it is not)
//   83286F60 CreateFiber(stack size, start, parameter): allocates the 2640 bytes, stores the
//            start thunk 83287120 as the fiber's LR
//   83287040 DeleteFiber(fiber)
//   83287130 SwitchToFiber(target)              (game.toml: hand_functions.toml gives it its entry)
//   832870B0 the start thunk's body: r3 = start, start(parameter)
#include <cpu/guest_fiber.h>

extern "C" PPC_FUNC(__imp__sub_83286E80); // ConvertThreadToFiber(parameter)
extern "C" PPC_FUNC(__imp__sub_83286F10); // ConvertFiberToThread()
extern "C" PPC_FUNC(__imp__sub_83286F60); // CreateFiber(stackSize, start, parameter)
extern "C" PPC_FUNC(__imp__sub_83287040); // DeleteFiber(fiber)
PPC_EXTERN_FUNC(sub_832870B0);            // the start thunk's body: r3 = start, start(parameter)

PPC_FUNC(sub_83286E80)
{
    __imp__sub_83286E80(ctx, base);
    if (ctx.r3.u32 != 0)
        GuestFiberConvertThread(ctx, ctx.r3.u32);
}

PPC_FUNC(sub_83286F10)
{
    const uint32_t thread = PPC_LOAD_U32(ctx.r13.u32 + 256);
    const uint32_t fiber = PPC_LOAD_U32(thread + 356);
    if (fiber != 0)
        GuestFiberDelete(fiber);
    __imp__sub_83286F10(ctx, base);
}

PPC_FUNC(sub_83286F60)
{
    __imp__sub_83286F60(ctx, base);
    const uint32_t fiber = ctx.r3.u32;
    // The console's first switch "returns" into the start thunk 0x83287120 (+28) with r1 = +48
    // and r31 = +288 (the start routine), which calls sub_832870B0(start).
    if (fiber != 0)
        GuestFiberCreate(fiber, sub_832870B0, uint32_t(PPC_LOAD_U64(fiber + 48)),
            uint32_t(PPC_LOAD_U64(fiber + 288)));
}

PPC_FUNC(sub_83287040)
{
    GuestFiberDelete(ctx.r3.u32);
    __imp__sub_83287040(ctx, base);
}

// SwitchToFiber(target) (832870A0 tail-calls it).
PPC_FUNC(sub_83287130)
{
    const uint32_t target = ctx.r3.u32;
    const uint32_t thread = PPC_LOAD_U32(ctx.r13.u32 + 256);
    PPC_STORE_U32(thread + 356, target);
    // What KeSetCurrentStackPointers records: the KTHREAD's stack allocation, base and limit.
    PPC_STORE_U32(thread + 208, PPC_LOAD_U32(target + 4));
    PPC_STORE_U32(thread + 92, PPC_LOAD_U32(target + 8));
    PPC_STORE_U32(thread + 96, PPC_LOAD_U32(target + 12));
    GuestFiberSwitch(ctx, target);
}

// ---- Utility drive (the hard disk's cache partitions) ------------------------------------------
// As Halo 3's: sub_82324EA8 unmounts a previous mount, mounts the utility drive with the
// statically linked XAPI's XMountUtilityDriveEx (sub_82B27E60(flags, 0x10000, 0xFF000)), which
// formats the title's cache slot through \Device\Harddisk0\Cache<n>, flushes it, writes a test
// file, flushes again and only then sets the byte at 0x8306D32E: the saves (cache1:\savegames,
// the exe's own path) live on the disk only with it. cache0: and cache1: are host folders in this
// runtime (kernel/io/nt_file.cpp), so the drive is reported as mounted and every flush as done.
// The mount state the three read is at 0x8357E1AC.
PPC_FUNC(sub_82B27E60) // XMountUtilityDriveEx: 0 = mounted
{
    LOGFN("utility drive: mounted (flags 0x{:X}; cache0:/cache1: are the save folder's cache0/cache1)", ctx.r3.u32);
    ctx.r3.u64 = 0;
}

PPC_FUNC(sub_82B27688) // XFlushUtilityDrive: each write is on the host disk already
{
    ctx.r3.u64 = 0;
}

PPC_FUNC(sub_82B27EB0) // XUnmountUtilityDrive
{
    ctx.r3.u64 = 0;
}

// ---- memcpy --------------------------------------------------------------------------------------
// Xcompiler (Halo 4, 2026-11-27, simpleperf): as Halo 3's (games/halo3/game.cpp). The title's two
// memcpy (r3 destination, r4 source, r5 bytes; r3 is returned): sub_82B33020 (the CRT's: byte, word
// and doubleword loops) and sub_822F8730 (copies of 256 bytes or more: aligns the destination to
// 128, then sub_83092540 / sub_830928D0 copy 128-byte lines with dcbz and VMX loads). Recompiled,
// sub_83092540 alone was 40% of MAIN_THREAD's samples. The bytes are the same either way, so the
// host copies them; overlapping ranges keep the guest's forward copy.
extern "C" PPC_FUNC(__imp__sub_82B33020);
extern "C" PPC_FUNC(__imp__sub_822F8730);

static bool HostGuestCopy(PPCContext& ctx, uint8_t* base)
{
    const uint32_t destination = ctx.r3.u32;
    const uint32_t source = ctx.r4.u32;
    const uint32_t bytes = ctx.r5.u32;
    if (bytes == 0)
        return true;
    const uint64_t destination_end = uint64_t(destination) + bytes;
    const uint64_t source_end = uint64_t(source) + bytes;
    if (destination_end > 0x100000000ull || source_end > 0x100000000ull)
        return false;
    if (destination < source_end && source < destination_end)
        return false;
    std::memcpy(base + destination, base + source, bytes);
    return true;
}

PPC_FUNC(sub_82B33020)
{
    if (!HostGuestCopy(ctx, base))
        __imp__sub_82B33020(ctx, base);
}

PPC_FUNC(sub_822F8730)
{
    if (!HostGuestCopy(ctx, base))
        __imp__sub_822F8730(ctx, base);
}

// ---- Swap / flip counters (2026-11-24) -------------------------------------------------------------
// Swap (830A00E8) waits while presented (device+16968) - flipped (device+16976) >= 15, unsigned. Only
// the vblank handler (8309F1E8, a queued flip each) and the swap callback (8309F318, an immediate flip)
// count flips, yet flipped ran ahead (8 for 6 presented): the difference wrapped and Swap waited
// forever, a black screen after the first frames. On the console flipped never passes presented; until
// the double count is found it is held there after each vblank, and each time is logged.
extern "C" PPC_FUNC(__imp__sub_8309F1E8);
PPC_FUNC(sub_8309F1E8)
{
    const uint32_t device = ctx.r3.u32;
    __imp__sub_8309F1E8(ctx, base);
    const uint32_t presented = PPC_LOAD_U32(device + 16968);
    const uint32_t flipped = PPC_LOAD_U32(device + 16976);
    // 2026-11-25: off by default. The double count was the renderer writing its frame number into
    // this field (SignalGuestFrameComplete, DeviceOffset(16552) = device+16976 here; it no longer
    // does for Halo 4). Holding flipped back desynchronised the flip queue from the write-back the
    // GPU's Swap waits on (WAIT_REG_MEM on [device+11028]+4): an intermittent hang in the intro.
    // XPORT_H4_FLIP_CLAMP=1 brings the old clamp back for comparison.
    static const bool s_clamp = [] { const char* v = getenv("XPORT_H4_FLIP_CLAMP"); return v && v[0] == '1'; }();
    if (s_clamp && int32_t(flipped - presented) > 0)
    {
        static std::atomic<uint32_t> s_clamped{ 0 };
        if (s_clamped.fetch_add(1) < 20)
            LOGFN_WARNING("h4-swap: flipped {} > presented {}: held at {}", flipped, presented, presented);
        PPC_STORE_U32(device + 16976, presented);
    }
}

// ---- Mesh command buffer cache (2026-11-25) -----------------------------------------------------
// As in Halo 3 (games/halo3/game.cpp, sub_82171508): Halo 4 keeps each mesh part's draws in a D3D
// command buffer and replays it with RunCommandList (~4000 replays a second in the first mission).
// The native renderer sees the D3D calls, not the GPU command lists, so the level and its objects
// were missing (only the HUD and a flare drawn; Xenia's GPU showed the whole corridor).
// sub_822779D8 (draws a mesh part) calls sub_822726E0, the cache path (non-zero = drawn from the
// cached list); 0 makes it draw the part directly, through the hooked D3D calls.
// Xcompiler (2026-12-05, recetas): with "cvar xnative_title_command_lists=true" (live) the native
// renderer captures each list as the title builds it (rexglue_glue/xd3d/d3d_hooks.cpp) and both
// cache paths run again.
extern "C" bool XportTitleCommandListsEnabled();
extern "C" PPC_FUNC(__imp__sub_822726E0);
extern "C" PPC_FUNC(__imp__sub_82270A00);
PPC_FUNC(sub_822726E0)
{
    if (XportTitleCommandListsEnabled())
    {
        __imp__sub_822726E0(ctx, base);
        return;
    }
    ctx.r3.u64 = 0;
}

// The second cache path: sub_82270A00 replays a part's list built by an async job (82645FD8 /
// 82649438) through sub_82272E08 -> RunCommandList (~1100 replays a second after the bypass above).
// Its callers (sub_8227F668 -> 8260C6xx, and sub_82296450) draw the part directly when it returns
// 0, the same branch taken when the cache is off.
PPC_FUNC(sub_82270A00)
{
    if (XportTitleCommandListsEnabled())
    {
        __imp__sub_82270A00(ctx, base);
        return;
    }
    ctx.r3.u64 = 0;
}

// Xcompiler (Halo 4, 2026-11-27, simpleperf on the phone): MAIN_THREAD spent 9.5% of all the
// process's CPU in sub_82206538, a busy wait: up to 33 ms (the kernel's TickCount) it re-reads
// a slot of the frame queue at 0x8422FDA0 + 12940 until the render thread frees it, calling
// sub_82306AE0 (TickCount, KeTimeStampBundle + 16) on every turn. On the console's six hardware
// threads that cost nothing; on the phone it held a big core the RENDER thread and the renderer
// needed. The loop's own call (the one returning to 0x822065DC) now sleeps 150 us before reading
// the time, so the wait, its condition and its 33 ms limit are the game's own, minus the spinning.
extern "C" PPC_FUNC(__imp__sub_82306AE0);
PPC_FUNC(sub_82306AE0)
{
    if (ctx.lr == 0x822065DC)
        std::this_thread::sleep_for(std::chrono::microseconds(150));
    __imp__sub_82306AE0(ctx, base);
}
