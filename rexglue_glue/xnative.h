#pragma once

// the native renderer (LibertyRecomp's xnative, rexglue_glue/ + third_party/rexglue)
// as seen by the runtime. XPORT_GPU=native: the fake GPU keeps consuming the ring buffer (fences,
// interrupts, vblank) and the game's D3D calls, caught by the ported hooks (rexglue_glue/xd3d),
// are drawn by this renderer instead.
#include <cstdint>

struct ANativeWindow;

namespace xnative {

// Creates the renderer over the runtime's guest memory. False if Vulkan could not start.
bool Initialize(uint8_t* guest_base, uint8_t* physical_base);
bool IsActive();
// The activity's surface (Android); null when it goes away.
void SetSurface(ANativeWindow* window);
// The BUG button: saves the next frame's trace, pass dumps and image in bugs/<n>/ next to the
// saves; returns n (0 without the Vulkan native renderer).
// marks: mark_count taps (x, y pairs, touch view pixels of a view_width x view_height view): the
// zones the draw locator measures each draw in (probes.txt), also written to marks.txt.
uint32_t BugCapture(const float* marks, uint32_t mark_count, int view_width, int view_height);
// A tap on the bug (touch view pixels and size), to bugs/<n>/marks.txt.
void BugMark(uint32_t number, float x, float y, int width, int height);
// Occlusion queries the renderer answers (Halo 4): the fake GPU's EVENT_WRITE_ZPD to that
// physical slot is left to the renderer when this returns true; FlushOcclusionQueries (vblank)
// answers "visible" for the ones it has not answered in time.
bool DeferOcclusionZpd(uint32_t physical);
void FlushOcclusionQueries();
// Halo 4 (xnative_capture_thread): the fake GPU's ring thread calls it after reading
// CP_RB_WPTR, before running the packets: returns once the renderer's capture thread has
// captured every draw the title sent so far (the fences after them then tell the title the
// memory those draws read is free). Returns at once for other titles or with the switch off.
void WaitForCapture();

}  // namespace xnative

