#pragma once

// This game's D3D and XDK library functions, by name (tools/find_d3d.py; the hooks and the
// runtime use only these names). Generated: check the report before trusting a line.
#include "ppc_recomp_shared.h"

#define XD3D_PASTE2(a, b) a##b
#define XD3D_PASTE(a, b) XD3D_PASTE2(a, b)
#define XD3D_IMP(name) XD3D_PASTE(__imp__, XD3D_##name)

#define XD3D_AcquireCommandScratch sub_830A1CC8  // by calls, 0.907: check it
// Xcompiler (Halo 4, 2026-12-05, recetas): read in the code, not found by find_d3d. The pair that
// records a command list: begin (device r3, list r4; sets the list's state nibble at +108 to 2)
// and end (device r3; the list being recorded at device+13920, whose pending dirty state it
// flushes into the list). Called in pairs by the mesh cache (sub_82646528 / sub_82648E38) and by
// sub_8262E770.
#define XD3D_BeginCommandList sub_830A2470  // by hand
#define XD3D_EndCommandList sub_830A38C8  // by hand
#define XD3D_BeginTiling sub_82219BF8  // by calls, 0.754: check it
#define XD3D_BeginVertices sub_82273BA0  // by hand: DrawPrimitiveUP (device, primitive, vertex count, stride): mullw count * stride, auto-index DRAW_INDX; find_d3d's 0.781 checked
#define XD3D_ClearRectangle sub_8229F458  // by hand: the 0xC01C2B00 / 0xC00A2B00 packets (8229F7A0 / 8229F7F8); its zero vector below
#define XD3D_CommandListBindFences sub_830A1BC0  // by calls, 1.0: check it
#define XD3D_CreateDevice sub_8309C088  // by calls, 0.925: check it
#define XD3D_CreatePixelShader sub_83097440  // alike, 0.859: check it
#define XD3D_CreateVertexShader sub_83097628  // alike, 1.0: check it
#define XD3D_DeleteCommandList sub_830A2220  // by calls, 0.878: check it
#define XD3D_DeviceClearFlagBit2 sub_82306AF0  // alike, 0.889: check it
#define XD3D_DeviceCpuPrefix sub_830AB578  // by calls, 0.744: check it
#define XD3D_DirtyAllState sub_822ECED0  // by calls, 0.869: check it
#define XD3D_DrawIndexedVertices sub_82274120  // by hand: (device, primitive, base vertex, start index, index count): li 8450 (0x2102 VGT_INDX_OFFSET) then stwu r5, DRAW_INDX (0xC0032201) at 82274480; count > 65535 is split
#define XD3D_DrawVertices sub_822746E8  // by hand: (device, primitive, start vertex, vertex count): DRAW_INDX auto-index (0xC0012201) at 822749D8; the same dirty-state flush (1920 / 6016) as DrawIndexedVertices
#define XD3D_EndTiling sub_822C3E00  // by calls, 0.944: check it
#define XD3D_GpuHangHandler sub_830AA428  // by calls, 0.822: check it
#define XD3D_InitDeviceCpuState sub_830AAD60  // by calls, 0.727: check it
#define XD3D_InitDisplay sub_830AB078  // by calls, 0.887: check it
#define XD3D_InitDisplayMode sub_830AA6A8  // by calls, 0.948: check it
#define XD3D_InitEngines sub_830AC800  // by calls, 0.692: check it
#define XD3D_InitVertexShader sub_83097530  // called by CreateVertexShader
#define XD3D_KickOff sub_822B0848  // by calls, 0.638: check it
#define XD3D_LockResource sub_82221748  // by hand: andi. 4112; find_d3d's 0.665 checked
#define XD3D_LockTextureRect sub_8309B2C0  // by hand: (texture, level, locked rect, rect, flags) -> 82304548 (texture, 0, 0, level, locked rect, rect, flags) by a tail call, as GTA IV's
#define XD3D_LzxCreateDecoder sub_83094308  // by calls, 0.909: check it
#define XD3D_LzxDecodeFrame sub_83093F50  // alike, 0.805: check it
#define XD3D_LzxDecodeInternal sub_83093A38  // by calls, 0.954: check it
#define XD3D_LzxParseBlock sub_83093AC0  // alike, 0.833: check it
#define XD3D_LzxResetDecoder sub_83093F08
#define XD3D_PhysicalAlloc sub_8309BEC0
#define XD3D_PresentWorker sub_830A8D88  // by calls, 0.675: check it
#define XD3D_QueryPerformanceFrequency sub_82257F20  // by calls, 0.889: check it
#define XD3D_ReleaseResource sub_822EAC70  // by hand: lwarx add -1
#define XD3D_Resolve sub_82242AD0  // by hand: public Resolve (device, flags, rects, texture, point, level, slice, clear color, f1 depth; stencil +92, parameters +100). It calls the internal 82280808 (2 extra args, only writer of RB_COPY_CONTROL)
#define XD3D_RunCommandList sub_822733E8  // by calls, 0.854: check it
#define XD3D_SetDepthStencilSurface sub_8225E748  // by calls, 0.929: check it
#define XD3D_SetDeviceBits10916 sub_822FBE00  // by calls, 0.929: check it
#define XD3D_SetIndices sub_822732C8  // by calls, 0.917: check it
#define XD3D_SetPixelShader sub_82272C48  // by calls, 0.901: check it
#define XD3D_SetPredication sub_8227DE38  // by calls, 0.973: check it
#define XD3D_SetRenderTarget sub_822696F0  // by hand: lis 2 / ori 263 (the 0x20107 mask), addi r4,3204 (GTA 3108, Gears 3 3172)
#define XD3D_SetScissorRect sub_82257768  // by calls, 0.72: check it
#define XD3D_SetShaderGprAllocation sub_822BF7C8  // by calls, 0.897: check it
#define XD3D_SetStreamSource sub_82271538  // by calls, 0.881: check it
#define XD3D_SetTexture sub_8227C150  // by hand: texture slot addi r4,3230 (GTA 3134, Gears 3 3198)
#define XD3D_SetVertexDeclaration sub_82280550  // by calls, 1.0: check it
#define XD3D_SetVertexShader sub_82272A18  // by calls, 0.922: check it
#define XD3D_Swap sub_830A00E8  // by hand: the only VdSwap (thunk 832F392C) caller; find_d3d's 0.703 checked
#define XD3D_TilingRestoreConstants sub_82257490  // by calls, 0.857: check it
#define XD3D_TilingRestoreState sub_82229AD0  // by calls, 0.905: check it
#define XD3D_UnlockResource sub_822C9890  // by hand: li -256 then lwarx / add / stwcx. on the lock count; find_d3d's 0.693 checked
// XD3D_EndVertices: not found
// XD3D_GuestFree: inlined in sub_83099858, sub_8309A2E8, sub_8309B2E0, sub_8309B400, sub_8309C088, sub_830A2220, sub_830A9440, sub_830AB2F8
// XD3D_InitRing: inlined in sub_830AB2F8
// XD3D_LzxDestroyDecoder: not found
// XD3D_QueryFrameSlot: not found
// XD3D_SetPresentBehaviorBit: not found
// XD3D_SetVertexDeclarationDirect: not found
// XD3D_LockTextureRectArray: none (find_d3d's 82304548 is the 7-argument worker (flags in r9), not it: only LockTextureRect and the surface's LockRect (8309B5D0) call it)

#define XD3D_ADDR_NullClearColor 0x82139130
#define XD3D_ADDR_VdGlobalDevice 0x820009CC
// XD3D_ADDR_TilingRestoreArgument: not found

PPC_FUNC_IMPL(__imp__sub_830A1CC8);
PPC_FUNC_IMPL(__imp__sub_830A2470);
PPC_FUNC_IMPL(__imp__sub_830A38C8);
PPC_FUNC_IMPL(__imp__sub_82219BF8);
PPC_FUNC_IMPL(__imp__sub_82273BA0);
PPC_FUNC_IMPL(__imp__sub_8229F458);
PPC_FUNC_IMPL(__imp__sub_830A1BC0);
PPC_FUNC_IMPL(__imp__sub_8309C088);
PPC_FUNC_IMPL(__imp__sub_83097440);
PPC_FUNC_IMPL(__imp__sub_83097628);
PPC_FUNC_IMPL(__imp__sub_830A2220);
PPC_FUNC_IMPL(__imp__sub_82306AF0);
PPC_FUNC_IMPL(__imp__sub_830AB578);
PPC_FUNC_IMPL(__imp__sub_822ECED0);
PPC_FUNC_IMPL(__imp__sub_82274120);
PPC_FUNC_IMPL(__imp__sub_822746E8);
PPC_FUNC_IMPL(__imp__sub_822C3E00);
PPC_FUNC_IMPL(__imp__sub_830AA428);
PPC_FUNC_IMPL(__imp__sub_830AAD60);
PPC_FUNC_IMPL(__imp__sub_830AB078);
PPC_FUNC_IMPL(__imp__sub_830AA6A8);
PPC_FUNC_IMPL(__imp__sub_830AC800);
PPC_FUNC_IMPL(__imp__sub_83097530);
PPC_FUNC_IMPL(__imp__sub_822B0848);
PPC_FUNC_IMPL(__imp__sub_82221748);
PPC_FUNC_IMPL(__imp__sub_8309B2C0);
PPC_FUNC_IMPL(__imp__sub_83094308);
PPC_FUNC_IMPL(__imp__sub_83093F50);
PPC_FUNC_IMPL(__imp__sub_83093A38);
PPC_FUNC_IMPL(__imp__sub_83093AC0);
PPC_FUNC_IMPL(__imp__sub_83093F08);
PPC_FUNC_IMPL(__imp__sub_8309BEC0);
PPC_FUNC_IMPL(__imp__sub_830A8D88);
PPC_FUNC_IMPL(__imp__sub_82257F20);
PPC_FUNC_IMPL(__imp__sub_822EAC70);
PPC_FUNC_IMPL(__imp__sub_82242AD0);
PPC_FUNC_IMPL(__imp__sub_822733E8);
PPC_FUNC_IMPL(__imp__sub_8225E748);
PPC_FUNC_IMPL(__imp__sub_822FBE00);
PPC_FUNC_IMPL(__imp__sub_822732C8);
PPC_FUNC_IMPL(__imp__sub_82272C48);
PPC_FUNC_IMPL(__imp__sub_8227DE38);
PPC_FUNC_IMPL(__imp__sub_822696F0);
PPC_FUNC_IMPL(__imp__sub_82257768);
PPC_FUNC_IMPL(__imp__sub_822BF7C8);
PPC_FUNC_IMPL(__imp__sub_82271538);
PPC_FUNC_IMPL(__imp__sub_8227C150);
PPC_FUNC_IMPL(__imp__sub_82280550);
PPC_FUNC_IMPL(__imp__sub_82272A18);
PPC_FUNC_IMPL(__imp__sub_830A00E8);
PPC_FUNC_IMPL(__imp__sub_82257490);
PPC_FUNC_IMPL(__imp__sub_82229AD0);
PPC_FUNC_IMPL(__imp__sub_822C9890);
