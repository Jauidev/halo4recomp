// XPORT_PC_WINDOW=1 shows the game in a window on the PC and plays it with the keyboard or
// an Xbox pad. The PC build has no surface of its own (it exists to test the renderer), so this
// copies the presented frame to the window with GDI, about 30 times a second: good for judging the
// picture, not for measuring fps. Not built into the Android app.
//
// Movement and triggers go by key position: on AZERTY Z Q S D move, E is RT and A is LT.
// W A S D: left stick. Arrows: right stick (camera). E: RT (accelerate). Q: LT (brake). F: Y (enter
// or leave a car). Space: A. Ctrl: X (jump). C: B. R: RB (handbrake). Tab: LB. Enter: START.
// Backspace: BACK. I J K L: d-pad.
// B: the BUG button (bugs/<n>/, as on the phone). Left clicks in the window before it mark the
// spots to measure (marks.txt / probes.txt, like taps on the phone's BUG screen).
#ifdef _WIN32

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>
#include <vector>

#include <rex/ui/presenter.h>

#include "../runtime/os/touch_pad.h"
#include "pc_window.h"
#include "xnative.h"

#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")

namespace {

using XInputGetStateFunction = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

constexpr int kStickFull = 32767;
constexpr int kLeftDeadzone = XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE;
constexpr int kRightDeadzone = XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE;

struct KeyButton {
  int key;
  uint16_t button;
};
constexpr KeyButton kKeyButtons[] = {
    {'F', XINPUT_GAMEPAD_Y},
    {VK_SPACE, XINPUT_GAMEPAD_A},
    {VK_CONTROL, XINPUT_GAMEPAD_X},
    {'C', XINPUT_GAMEPAD_B},
    {'R', XINPUT_GAMEPAD_RIGHT_SHOULDER},
    {VK_TAB, XINPUT_GAMEPAD_LEFT_SHOULDER},
    {VK_RETURN, XINPUT_GAMEPAD_START},
    {VK_BACK, XINPUT_GAMEPAD_BACK},
    {'I', XINPUT_GAMEPAD_DPAD_UP},
    {'K', XINPUT_GAMEPAD_DPAD_DOWN},
    {'J', XINPUT_GAMEPAD_DPAD_LEFT},
    {'L', XINPUT_GAMEPAD_DPAD_RIGHT},
};

bool Held(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }

// The key at a physical position (scan code) in the current layout: W A S D Q E of a QWERTY
// keyboard are Z Q S D A E on an AZERTY one.
int KeyAt(UINT scan_code) { return int(MapVirtualKeyW(scan_code, MAPVK_VSC_TO_VK)); }
constexpr UINT kScanW = 0x11, kScanA = 0x1E, kScanS = 0x1F, kScanD = 0x20, kScanQ = 0x10,
               kScanE = 0x12;

int16_t Axis(int negative, int positive) {
  return int16_t((Held(positive) ? kStickFull : 0) - (Held(negative) ? kStickFull : 0));
}

int16_t PadAxis(SHORT value, int deadzone) { return std::abs(int(value)) < deadzone ? 0 : value; }

void UpdatePad(HWND window, XInputGetStateFunction get_state) {
  os::touch_pad::State pad;
  if (GetForegroundWindow() == window) {
    for (const KeyButton& mapping : kKeyButtons) {
      if (Held(mapping.key)) pad.buttons |= mapping.button;
    }
    pad.thumbLX = Axis(KeyAt(kScanA), KeyAt(kScanD));
    pad.thumbLY = Axis(KeyAt(kScanS), KeyAt(kScanW));
    pad.thumbRX = Axis(VK_LEFT, VK_RIGHT);
    pad.thumbRY = Axis(VK_DOWN, VK_UP);
    pad.rightTrigger = Held(KeyAt(kScanE)) ? 255 : 0;
    pad.leftTrigger = Held(KeyAt(kScanQ)) ? 255 : 0;
  }
  XINPUT_STATE state{};
  if (get_state && get_state(0, &state) == ERROR_SUCCESS) {
    const XINPUT_GAMEPAD& gamepad = state.Gamepad;
    pad.buttons |= gamepad.wButtons;
    pad.leftTrigger = std::max(pad.leftTrigger, gamepad.bLeftTrigger);
    pad.rightTrigger = std::max(pad.rightTrigger, gamepad.bRightTrigger);
    if (!pad.thumbLX) pad.thumbLX = PadAxis(gamepad.sThumbLX, kLeftDeadzone);
    if (!pad.thumbLY) pad.thumbLY = PadAxis(gamepad.sThumbLY, kLeftDeadzone);
    if (!pad.thumbRX) pad.thumbRX = PadAxis(gamepad.sThumbRX, kRightDeadzone);
    if (!pad.thumbRY) pad.thumbRY = PadAxis(gamepad.sThumbRY, kRightDeadzone);
  }
  os::touch_pad::Set(pad);
}

// Left clicks since the last BUG capture (client pixels, x y pairs).
std::vector<float> g_bug_marks;
// The text shown over the picture after B ("BUG n guardado"), until g_bug_message_until.
char g_bug_message[64] = {};
std::chrono::steady_clock::time_point g_bug_message_until;

// B pressed (edge): a BUG capture with the clicked spots, then the marks start over.
void UpdateBugKey(HWND window) {
  static bool was_down = false;
  const bool down = GetForegroundWindow() == window && Held('B');
  if (down && !was_down) {
    RECT client;
    GetClientRect(window, &client);
    const uint32_t number = xnative::BugCapture(
        g_bug_marks.empty() ? nullptr : g_bug_marks.data(), uint32_t(g_bug_marks.size() / 2),
        int(client.right), int(client.bottom));
    g_bug_marks.clear();
    std::snprintf(g_bug_message, sizeof(g_bug_message),
                  number ? "BUG %u guardado" : "BUG no disponible", number);
    g_bug_message_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    char title[64];
    std::snprintf(title, sizeof(title), "the title - %s", g_bug_message);
    SetWindowTextA(window, title);
  }
  was_down = down;
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_LBUTTONDOWN:
      g_bug_marks.push_back(float(short(LOWORD(lparam))));
      g_bug_marks.push_back(float(short(HIWORD(lparam))));
      return 0;
    case WM_CLOSE:
      TerminateProcess(GetCurrentProcess(), 0);
      return 0;
    case WM_ERASEBKGND:
      return 1;
    default:
      return DefWindowProcW(window, message, wparam, lparam);
  }
}

void ResizeClient(HWND window, uint32_t width, uint32_t height) {
  RECT rect{0, 0, LONG(width), LONG(height)};
  AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
  SetWindowPos(window, nullptr, 0, 0, rect.right - rect.left, rect.bottom - rect.top,
               SWP_NOMOVE | SWP_NOZORDER);
}

void Draw(HWND window, PcFrame& image) {
  for (size_t y = 0; y < image.height; ++y) {
    uint8_t* row = image.data.data() + y * image.stride;
    for (size_t x = 0; x < image.width; ++x) {
      std::swap(row[x * 4], row[x * 4 + 2]);  // R8G8B8X8 to GDI's B8G8R8X8
    }
  }
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(info.bmiHeader);
  info.bmiHeader.biWidth = LONG(image.stride / 4);
  info.bmiHeader.biHeight = -LONG(image.height);
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  RECT client;
  GetClientRect(window, &client);
  HDC context = GetDC(window);
  SetStretchBltMode(context, HALFTONE);
  StretchDIBits(context, 0, 0, client.right, client.bottom, 0, 0, int(image.width),
                int(image.height), image.data.data(), &info, DIB_RGB_COLORS, SRCCOPY);
  // The BUG marks clicked so far (red rings) and the message after B.
  HPEN pen = CreatePen(PS_SOLID, 3, RGB(255, 40, 40));
  HGDIOBJ old_pen = SelectObject(context, pen);
  HGDIOBJ old_brush = SelectObject(context, GetStockObject(NULL_BRUSH));
  for (size_t index = 0; index + 1 < g_bug_marks.size(); index += 2) {
    const int x = int(g_bug_marks[index]), y = int(g_bug_marks[index + 1]);
    Ellipse(context, x - 14, y - 14, x + 14, y + 14);
  }
  SelectObject(context, old_brush);
  SelectObject(context, old_pen);
  DeleteObject(pen);
  if (g_bug_message[0] && std::chrono::steady_clock::now() < g_bug_message_until) {
    HFONT font = CreateFontA(40, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    HGDIOBJ old_font = SelectObject(context, font);
    SetBkMode(context, OPAQUE);
    SetBkColor(context, RGB(0, 0, 0));
    SetTextColor(context, RGB(255, 220, 0));
    TextOutA(context, 24, 24, g_bug_message, int(std::strlen(g_bug_message)));
    SelectObject(context, old_font);
    DeleteObject(font);
  }
  ReleaseDC(window, context);
}

}  // namespace

void PcWindowLoop(std::function<bool(PcFrame&)> grab) {
  SetProcessDPIAware();
  WNDCLASSW window_class{};
  window_class.lpfnWndProc = WindowProc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
  window_class.lpszClassName = L"XportPortPcWindow";
  RegisterClassW(&window_class);
  HWND window = CreateWindowExW(0, window_class.lpszClassName, L"the title", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, nullptr, nullptr,
                                window_class.hInstance, nullptr);
  ShowWindow(window, SW_SHOW);
  SetForegroundWindow(window);

  HMODULE xinput = LoadLibraryA("xinput1_4.dll");
  const auto get_state = xinput ? reinterpret_cast<XInputGetStateFunction>(
                                      GetProcAddress(xinput, "XInputGetState"))
                                : nullptr;

  bool sized = false;
  auto next_frame = std::chrono::steady_clock::now();
  for (;;) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      DispatchMessageW(&message);
    }
    UpdatePad(window, get_state);
    UpdateBugKey(window);
    const auto now = std::chrono::steady_clock::now();
    if (now < next_frame) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    next_frame = now + std::chrono::milliseconds(33);
    PcFrame image;
    if (!grab(image)) continue;
    if (!sized) {
      ResizeClient(window, image.width, image.height);
      sized = true;
    }
    Draw(window, image);
  }
}

// The native renderer's window: frames from its presenter.
void PcWindowThread(std::function<rex::ui::Presenter*()> presenter) {
  PcWindowLoop([presenter](PcFrame& frame) {
    rex::ui::Presenter* current = presenter();
    rex::ui::RawImage image;
    if (!current || !current->CaptureGuestOutput(image)) return false;
    frame.width = uint32_t(image.width);
    frame.height = uint32_t(image.height);
    frame.stride = uint32_t(image.stride);
    frame.data = std::move(image.data);
    return true;
  });
}

#endif  // _WIN32
