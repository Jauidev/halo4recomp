// The PC window (pc_window.cpp, XPORT_PC_WINDOW=1): shows frames and reads the keyboard and pad.
#pragma once
#ifdef _WIN32

#include <cstdint>
#include <functional>
#include <vector>

// A frame for the window, R8G8B8X8 rows (both GPUs' presenters capture in that layout).
struct PcFrame {
  std::vector<uint8_t> data;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
};

// Runs the window until the process ends; grab fills the next frame, false when none is ready.
void PcWindowLoop(std::function<bool(PcFrame&)> grab);

#endif  // _WIN32
