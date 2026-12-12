// XPORT_PC_WINDOW=1 shows the game in a window on the PC and plays it with the keyboard and mouse
// or an Xbox pad. The PC build has no surface of its own (it exists to test the renderer), so this
// copies the presented frame to the window with GDI, about 30 times a second: good for judging the
// picture, not for measuring fps. Not built into the Android app.
//
// Keyboard and mouse (2026-12-10, Halo 4 on an AZERTY keyboard): the keys come from controles.txt
// in the working folder (written with the defaults below when missing; keys by the letter printed
// on them in the current layout). The mouse is the right stick: its speed, smoothed over ~20 ms,
// becomes the stick's deflection past the game's dead zone. While the window has the focus the
// cursor is hidden and held inside it; F1 frees it (and takes it again).
// B: the BUG button (bugs/<n>/, as on the phone). Left clicks while the cursor is free mark the
// spots to measure (marks.txt / probes.txt, like taps on the phone's BUG screen).
#ifdef _WIN32

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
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
using Clock = std::chrono::steady_clock;

constexpr int kStickFull = 32767;
constexpr int kLeftDeadzone = XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE;
constexpr int kRightDeadzone = XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE;

// ---- Bindings (controles.txt) ----

// Keys that are not virtual keys: the wheel, one notch = a short press.
constexpr int kWheelUp = -1, kWheelDown = -2;
// Actions past the XINPUT_GAMEPAD_* bits.
enum Action : int {
  kLeftTrigger = 0x10000,
  kRightTrigger,
  kMoveForward,
  kMoveBack,
  kMoveLeft,
  kMoveRight,
};

struct Binding {
  int key;
  int action;  // an XINPUT_GAMEPAD_* bit or an Action
};
std::vector<Binding> g_bindings;
float g_sensitivity = 1.0f;
float g_dead_zone = 0.27f;  // of the right stick the game ignores (XInput's own is 0.265)
bool g_invert_y = false;

struct Name {
  const char* name;
  int value;
};
constexpr Name kKeyNames[] = {
    {"ESPACIO", VK_SPACE},      {"MAYUS", VK_SHIFT},         {"CTRL", VK_CONTROL},
    {"TAB", VK_TAB},            {"ENTRAR", VK_RETURN},       {"ESCAPE", VK_ESCAPE},
    {"RETROCESO", VK_BACK},     {"ARRIBA", VK_UP},           {"ABAJO", VK_DOWN},
    {"IZQUIERDA", VK_LEFT},     {"DERECHA", VK_RIGHT},       {"CLIC_IZQ", VK_LBUTTON},
    {"CLIC_DER", VK_RBUTTON},   {"CLIC_MEDIO", VK_MBUTTON},  {"RATON4", VK_XBUTTON1},
    {"RATON5", VK_XBUTTON2},    {"RUEDA_ARRIBA", kWheelUp},  {"RUEDA_ABAJO", kWheelDown},
};
constexpr Name kActionNames[] = {
    {"A", XINPUT_GAMEPAD_A},
    {"B", XINPUT_GAMEPAD_B},
    {"X", XINPUT_GAMEPAD_X},
    {"Y", XINPUT_GAMEPAD_Y},
    {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER},
    {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER},
    {"LT", kLeftTrigger},
    {"RT", kRightTrigger},
    {"START", XINPUT_GAMEPAD_START},
    {"BACK", XINPUT_GAMEPAD_BACK},
    {"LS", XINPUT_GAMEPAD_LEFT_THUMB},
    {"RS", XINPUT_GAMEPAD_RIGHT_THUMB},
    {"CRUCETA_ARRIBA", XINPUT_GAMEPAD_DPAD_UP},
    {"CRUCETA_ABAJO", XINPUT_GAMEPAD_DPAD_DOWN},
    {"CRUCETA_IZQ", XINPUT_GAMEPAD_DPAD_LEFT},
    {"CRUCETA_DER", XINPUT_GAMEPAD_DPAD_RIGHT},
    {"AVANZAR", kMoveForward},
    {"RETROCEDER", kMoveBack},
    {"IZQ", kMoveLeft},
    {"DER", kMoveRight},
};

constexpr const char kDefaultControls[] =
    "# Controles de Halo 4 en el PC: teclado AZERTY y raton. Formato: TECLA = BOTON\n"
    "# Se lee al abrir el juego. Borra este archivo y se vuelve a escribir con los valores por defecto.\n"
    "#\n"
    "# TECLA: la letra o el numero impreso en la tecla (A..Z, 0..9; la fila de arriba cuenta como\n"
    "#   1..9 aunque ponga & e \" ...), o ESPACIO MAYUS CTRL TAB ENTRAR ESCAPE RETROCESO\n"
    "#   ARRIBA ABAJO IZQUIERDA DERECHA CLIC_IZQ CLIC_DER CLIC_MEDIO RATON4 RATON5\n"
    "#   RUEDA_ARRIBA RUEDA_ABAJO\n"
    "# BOTON (del mando de Xbox): A B X Y LB RB LT RT START BACK LS RS (LS/RS = pulsar el stick)\n"
    "#   CRUCETA_ARRIBA CRUCETA_ABAJO CRUCETA_IZQ CRUCETA_DER\n"
    "#   AVANZAR RETROCEDER IZQ DER (stick izquierdo)\n"
    "# Una tecla puede ir a varios botones y un boton a varias teclas (una linea por pareja).\n"
    "#\n"
    "# El raton mueve la camara (stick derecho). F1 suelta el raton o lo vuelve a capturar.\n"
    "# SENSIBILIDAD: mas alto = gira mas por el mismo movimiento del raton.\n"
    "# ZONA_MUERTA: lo que el juego ignora del stick (0..1); si los movimientos pequenos no\n"
    "#   mueven la camara, subela; si la camara se mueve a saltos al empezar, bajala.\n"
    "\n"
    "SENSIBILIDAD = 1.0\n"
    "ZONA_MUERTA = 0.27\n"
    "INVERTIR_Y = 0\n"
    "\n"
    "Z = AVANZAR\n"
    "S = RETROCEDER\n"
    "Q = IZQ\n"
    "D = DER\n"
    "\n"
    "CLIC_IZQ = RT        # disparar\n"
    "CLIC_DER = RS        # apuntar (zoom)\n"
    "ESPACIO = A          # saltar\n"
    "A = B                # golpe cuerpo a cuerpo\n"
    "G = LT               # lanzar granada\n"
    "R = RB               # recargar / accion\n"
    "E = X\n"
    "F = LB               # habilidad de armadura\n"
    "MAYUS = LS           # pulsar el stick izquierdo\n"
    "CTRL = LS\n"
    "C = RS\n"
    "RUEDA_ARRIBA = Y     # cambiar de arma\n"
    "RUEDA_ABAJO = Y\n"
    "1 = Y\n"
    "W = X\n"
    "\n"
    "ENTRAR = A           # aceptar en los menus\n"
    "RETROCESO = B        # volver en los menus\n"
    "ESCAPE = START       # pausa\n"
    "TAB = BACK\n"
    "ARRIBA = CRUCETA_ARRIBA\n"
    "ABAJO = CRUCETA_ABAJO\n"
    "IZQUIERDA = CRUCETA_IZQ\n"
    "DERECHA = CRUCETA_DER\n";

std::string Trim(const std::string& text) {
  size_t begin = 0, end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
  std::string result = text.substr(begin, end - begin);
  for (char& c : result) c = char(std::toupper(static_cast<unsigned char>(c)));
  return result;
}

bool KeyFromName(const std::string& name, int& key) {
  if (name.size() == 1 && ((name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= '0' && name[0] <= '9'))) {
    key = name[0];  // VK_A..VK_Z and VK_0..VK_9 are the characters themselves
    return true;
  }
  for (const Name& entry : kKeyNames) {
    if (name == entry.name) {
      key = entry.value;
      return true;
    }
  }
  return false;
}

bool ActionFromName(const std::string& name, int& action) {
  for (const Name& entry : kActionNames) {
    if (name == entry.name) {
      action = entry.value;
      return true;
    }
  }
  return false;
}

void ParseControls(const std::string& text) {
  size_t start = 0;
  int line_number = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    std::string line = text.substr(start, end - start);
    start = end + 1;
    ++line_number;
    const size_t comment = line.find('#');
    if (comment != std::string::npos) line.resize(comment);
    const size_t equals = line.find('=');
    if (equals == std::string::npos) {
      if (!Trim(line).empty()) std::fprintf(stderr, "controles.txt:%d: falta '='\n", line_number);
      continue;
    }
    const std::string left = Trim(line.substr(0, equals));
    const std::string right = Trim(line.substr(equals + 1));
    if (left == "SENSIBILIDAD") {
      g_sensitivity = std::max(0.01f, float(std::atof(right.c_str())));
    } else if (left == "ZONA_MUERTA") {
      g_dead_zone = std::clamp(float(std::atof(right.c_str())), 0.0f, 0.95f);
    } else if (left == "INVERTIR_Y") {
      g_invert_y = std::atoi(right.c_str()) != 0;
    } else {
      Binding binding;
      if (!KeyFromName(left, binding.key)) {
        std::fprintf(stderr, "controles.txt:%d: tecla desconocida '%s'\n", line_number, left.c_str());
      } else if (!ActionFromName(right, binding.action)) {
        std::fprintf(stderr, "controles.txt:%d: boton desconocido '%s'\n", line_number, right.c_str());
      } else {
        g_bindings.push_back(binding);
      }
    }
  }
}

// controles.txt in the working folder, written with the defaults the first time.
void LoadControls() {
  std::string text;
  if (FILE* file = std::fopen("controles.txt", "rb")) {
    char buffer[4096];
    size_t count;
    while ((count = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, count);
    std::fclose(file);
  } else {
    text = kDefaultControls;
    if (FILE* out = std::fopen("controles.txt", "wb")) {
      std::fwrite(text.data(), 1, text.size(), out);
      std::fclose(out);
    }
  }
  ParseControls(text);
  if (g_bindings.empty()) ParseControls(kDefaultControls);
  std::fprintf(stderr, "controles: %zu teclas, sensibilidad %.2f, zona muerta %.2f%s\n",
               g_bindings.size(), g_sensitivity, g_dead_zone, g_invert_y ? ", Y invertida" : "");
}

// ---- Mouse ----

bool g_mouse_wanted = true;  // F1 toggles
bool g_mouse_captured = false;
long g_mouse_dx = 0, g_mouse_dy = 0;  // raw counts since the last pad update
Clock::time_point g_wheel_until[2];    // up, down: held as a press until then

void HoldMouse(HWND window, bool capture) {
  if (capture) {
    RECT client;
    GetClientRect(window, &client);
    MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&client), 2);
    ClipCursor(&client);
    if (!g_mouse_captured) SetCursor(nullptr);
  } else if (g_mouse_captured) {
    ClipCursor(nullptr);
    SetCursor(LoadCursor(nullptr, IDC_ARROW));
  }
  g_mouse_captured = capture;
}

// The mouse's speed (counts a second, smoothed) to a right stick value past the game's dead zone.
struct MouseStick {
  float velocity_x = 0, velocity_y = 0;
  Clock::time_point last = Clock::now();

  void Update(int16_t& stick_x, int16_t& stick_y) {
    const Clock::time_point now = Clock::now();
    const float seconds = std::max(1e-4f, std::chrono::duration<float>(now - last).count());
    last = now;
    const float blend = 1.0f - std::exp(-seconds / 0.020f);
    velocity_x += (float(g_mouse_dx) / seconds - velocity_x) * blend;
    velocity_y += (float(g_mouse_dy) / seconds - velocity_y) * blend;
    g_mouse_dx = g_mouse_dy = 0;
    stick_x = Stick(velocity_x);
    stick_y = Stick(g_invert_y ? velocity_y : -velocity_y);  // mouse down = stick down
  }

  static int16_t Stick(float velocity) {
    // 1500 counts/s (a calm turn with a 1000 dpi mouse) is a full stick at sensitivity 1.
    const float amount = std::fabs(velocity) * g_sensitivity / 1500.0f;
    if (amount < 0.01f) return 0;
    const float deflection = g_dead_zone + (1.0f - g_dead_zone) * std::min(1.0f, amount);
    return int16_t(std::copysign(deflection * kStickFull, velocity));
  }
};
MouseStick g_mouse_stick;

// ---- Pad ----

bool Held(int key) {
  if (key == kWheelUp || key == kWheelDown) return Clock::now() < g_wheel_until[key == kWheelUp ? 0 : 1];
  return (GetAsyncKeyState(key) & 0x8000) != 0;
}

bool IsMouseKey(int key) {
  return key == VK_LBUTTON || key == VK_RBUTTON || key == VK_MBUTTON || key == VK_XBUTTON1 ||
         key == VK_XBUTTON2 || key == kWheelUp || key == kWheelDown;
}

int16_t PadAxis(SHORT value, int deadzone) { return std::abs(int(value)) < deadzone ? 0 : value; }

void UpdatePad(HWND window, XInputGetStateFunction get_state) {
  os::touch_pad::State pad;
  const bool focused = GetForegroundWindow() == window;
  if (focused) {
    int move_x = 0, move_y = 0;
    for (const Binding& binding : g_bindings) {
      // Mouse buttons only while the mouse is the game's (a free cursor clicks BUG marks).
      if (IsMouseKey(binding.key) && !g_mouse_captured) continue;
      if (!Held(binding.key)) continue;
      switch (binding.action) {
        case kLeftTrigger: pad.leftTrigger = 255; break;
        case kRightTrigger: pad.rightTrigger = 255; break;
        case kMoveForward: move_y |= 1; break;
        case kMoveBack: move_y |= 2; break;
        case kMoveLeft: move_x |= 2; break;
        case kMoveRight: move_x |= 1; break;
        default: pad.buttons |= uint16_t(binding.action); break;
      }
    }
    pad.thumbLX = int16_t(((move_x & 1) ? kStickFull : 0) - ((move_x & 2) ? kStickFull : 0));
    pad.thumbLY = int16_t(((move_y & 1) ? kStickFull : 0) - ((move_y & 2) ? kStickFull : 0));
  }
  if (g_mouse_captured) {
    g_mouse_stick.Update(pad.thumbRX, pad.thumbRY);
  } else {
    g_mouse_dx = g_mouse_dy = 0;
    g_mouse_stick.velocity_x = g_mouse_stick.velocity_y = 0;
    g_mouse_stick.last = Clock::now();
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
Clock::time_point g_bug_message_until;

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
    g_bug_message_until = Clock::now() + std::chrono::seconds(3);
    char title[64];
    std::snprintf(title, sizeof(title), "Halo 4 - %s", g_bug_message);
    SetWindowTextA(window, title);
  }
  was_down = down;
}

// F1 (edge): frees the mouse or takes it again; the capture follows the focus.
void UpdateMouseCapture(HWND window) {
  static bool was_down = false;
  const bool focused = GetForegroundWindow() == window;
  const bool down = focused && Held(VK_F1);
  if (down && !was_down) g_mouse_wanted = !g_mouse_wanted;
  was_down = down;
  const bool capture = g_mouse_wanted && focused && !IsIconic(window);
  if (capture) {
    HoldMouse(window, true);  // again every pass: the window may have moved or changed size
  } else if (g_mouse_captured) {
    HoldMouse(window, false);
  }
}

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_INPUT: {
      RAWINPUT input;
      UINT size = sizeof(input);
      if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &input, &size,
                          sizeof(RAWINPUTHEADER)) != UINT(-1) &&
          input.header.dwType == RIM_TYPEMOUSE && g_mouse_captured) {
        const RAWMOUSE& mouse = input.data.mouse;
        if (!(mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
          g_mouse_dx += mouse.lLastX;
          g_mouse_dy += mouse.lLastY;
        }
        if (mouse.usButtonFlags & RI_MOUSE_WHEEL) {
          const SHORT delta = SHORT(mouse.usButtonData);
          // 100 ms: long enough for the game (30 fps) to see the press.
          if (delta) g_wheel_until[delta > 0 ? 0 : 1] = Clock::now() + std::chrono::milliseconds(100);
        }
      }
      return DefWindowProcW(window, message, wparam, lparam);
    }
    case WM_SETCURSOR:
      if (g_mouse_captured && LOWORD(lparam) == HTCLIENT) {
        SetCursor(nullptr);
        return TRUE;
      }
      return DefWindowProcW(window, message, wparam, lparam);
    case WM_LBUTTONDOWN:
      if (!g_mouse_captured) {
        g_bug_marks.push_back(float(short(LOWORD(lparam))));
        g_bug_marks.push_back(float(short(HIWORD(lparam))));
      }
      return 0;
    case WM_CLOSE:
      ClipCursor(nullptr);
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
  if (g_bug_message[0] && Clock::now() < g_bug_message_until) {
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
  LoadControls();
  WNDCLASSW window_class{};
  window_class.lpfnWndProc = WindowProc;
  window_class.hInstance = GetModuleHandleW(nullptr);
  window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
  window_class.lpszClassName = L"XportPortPcWindow";
  RegisterClassW(&window_class);
  HWND window = CreateWindowExW(0, window_class.lpszClassName, L"Halo 4", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1280, 720, nullptr, nullptr,
                                window_class.hInstance, nullptr);
  ShowWindow(window, SW_SHOW);
  SetForegroundWindow(window);

  // Raw mouse movement (no cursor acceleration, not stopped by the window's edges).
  RAWINPUTDEVICE mouse{};
  mouse.usUsagePage = 0x01;  // generic desktop
  mouse.usUsage = 0x02;      // mouse
  mouse.hwndTarget = window;
  if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse)))
    std::fprintf(stderr, "raton: RegisterRawInputDevices fallo (%lu)\n", GetLastError());

  HMODULE xinput = LoadLibraryA("xinput1_4.dll");
  const auto get_state = xinput ? reinterpret_cast<XInputGetStateFunction>(
                                      GetProcAddress(xinput, "XInputGetState"))
                                : nullptr;

  bool sized = false;
  auto next_frame = Clock::now();
  for (;;) {
    MSG message;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
      DispatchMessageW(&message);
    }
    UpdateMouseCapture(window);
    UpdatePad(window, get_state);
    UpdateBugKey(window);
    const auto now = Clock::now();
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
