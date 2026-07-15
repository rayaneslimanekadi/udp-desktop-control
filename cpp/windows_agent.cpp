#include "protocol.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

namespace {

struct Desktop {
  std::int32_t x;
  std::int32_t y;
  std::uint32_t width;
  std::uint32_t height;
};

struct CaptureOptions {
  bool has_region{};
  std::int32_t x{};
  std::int32_t y{};
  std::uint32_t width{};
  std::uint32_t height{};
  std::uint8_t quality{80};
  std::uint32_t max_width{};
};

struct Screenshot {
  std::uint32_t width{};
  std::uint32_t height{};
  std::vector<std::uint8_t> jpeg;
};

class BitmapGuard {
 public:
  explicit BitmapGuard(HBITMAP value) : value_(value) {}
  ~BitmapGuard() { if (value_) DeleteObject(value_); }
  BitmapGuard(const BitmapGuard&) = delete;
  BitmapGuard& operator=(const BitmapGuard&) = delete;

 private:
  HBITMAP value_;
};

struct Action {
  std::uint8_t type{};
  std::int32_t a{}, b{}, c{}, d{};
  std::uint32_t duration{};
  std::uint8_t button{}, count{}, phase{}, modifiers{};
  std::string text;
};

Desktop desktop_bounds() {
  return {
      GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
      static_cast<std::uint32_t>(GetSystemMetrics(SM_CXVIRTUALSCREEN)),
      static_cast<std::uint32_t>(GetSystemMetrics(SM_CYVIRTUALSCREEN))};
}

void check(bool condition, const char* message) {
  if (!condition) throw ucu::ProtocolError(message);
}

void check_hr(HRESULT hr, const char* message) {
  if (FAILED(hr)) throw std::runtime_error(message);
}

std::wstring utf8_to_wide(const std::string& value) {
  if (value.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                       static_cast<int>(value.size()), nullptr, 0);
  if (size <= 0) throw ucu::ProtocolError("text is not valid UTF-8");
  std::wstring result(size, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                      static_cast<int>(value.size()), result.data(), size);
  return result;
}

CaptureOptions read_capture_options(ucu::Reader& reader) {
  CaptureOptions options;
  options.has_region = reader.u8() != 0;
  if (options.has_region) {
    options.x = reader.i32(); options.y = reader.i32();
    options.width = reader.u32(); options.height = reader.u32();
    check(options.width > 0 && options.height > 0, "capture region must be non-empty");
  }
  options.quality = reader.u8();
  options.max_width = reader.u32();
  check(options.quality >= 20 && options.quality <= 95, "JPEG quality must be between 20 and 95");
  check(options.max_width <= 7680, "max_width exceeds 7680");
  return options;
}

class Capturer {
 public:
  Capturer() {
    check_hr(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(factory_.ReleaseAndGetAddressOf())), "could not create WIC factory");
  }

  Screenshot capture(const CaptureOptions& options) {
    const auto desktop = desktop_bounds();
    std::int32_t x = options.has_region ? options.x : desktop.x;
    std::int32_t y = options.has_region ? options.y : desktop.y;
    std::uint32_t width = options.has_region ? options.width : desktop.width;
    std::uint32_t height = options.has_region ? options.height : desktop.height;
    const auto left = std::max<std::int64_t>(x, desktop.x);
    const auto top = std::max<std::int64_t>(y, desktop.y);
    const auto right = std::min<std::int64_t>(static_cast<std::int64_t>(x) + width,
                                              static_cast<std::int64_t>(desktop.x) + desktop.width);
    const auto bottom = std::min<std::int64_t>(static_cast<std::int64_t>(y) + height,
                                               static_cast<std::int64_t>(desktop.y) + desktop.height);
    check(right > left && bottom > top, "capture region is outside the virtual desktop");
    x = static_cast<std::int32_t>(left); y = static_cast<std::int32_t>(top);
    width = static_cast<std::uint32_t>(right - left); height = static_cast<std::uint32_t>(bottom - top);

    HDC screen = GetDC(nullptr);
    check(screen != nullptr, "GetDC failed");
    HDC memory = CreateCompatibleDC(screen);
    if (!memory) { ReleaseDC(nullptr, screen); throw std::runtime_error("CreateCompatibleDC failed"); }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    info.bmiHeader.biHeight = -static_cast<LONG>(height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    void* pixels = nullptr;
    HBITMAP bitmap_handle = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!bitmap_handle) {
      DeleteDC(memory); ReleaseDC(nullptr, screen); throw std::runtime_error("CreateDIBSection failed");
    }
    BitmapGuard bitmap_guard(bitmap_handle);
    HGDIOBJ previous = SelectObject(memory, bitmap_handle);
    const bool copied = BitBlt(memory, 0, 0, static_cast<int>(width), static_cast<int>(height),
                               screen, x, y, SRCCOPY | CAPTUREBLT) != FALSE;
    SelectObject(memory, previous);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    if (!copied) throw std::runtime_error("BitBlt failed");

    ComPtr<IWICBitmap> bitmap;
    const auto stride = width * 4;
    const auto buffer_size = stride * height;
    const HRESULT bitmap_hr = factory_->CreateBitmapFromMemory(
        width, height, GUID_WICPixelFormat32bppBGRA, stride, buffer_size,
        static_cast<BYTE*>(pixels), &bitmap);
    check_hr(bitmap_hr, "WIC bitmap creation failed");

    ComPtr<IWICBitmapSource> source = bitmap;
    std::uint32_t output_width = width;
    std::uint32_t output_height = height;
    ComPtr<IWICBitmapScaler> scaler;
    if (options.max_width > 0 && width > options.max_width) {
      output_width = options.max_width;
      output_height = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(
          std::llround(static_cast<double>(height) * output_width / width)));
      check_hr(factory_->CreateBitmapScaler(&scaler), "could not create image scaler");
      check_hr(scaler->Initialize(source.Get(), output_width, output_height,
                                  WICBitmapInterpolationModeFant), "could not scale screenshot");
      source = scaler;
    }

    ComPtr<IWICFormatConverter> converter;
    check_hr(factory_->CreateFormatConverter(&converter), "could not create pixel converter");
    check_hr(converter->Initialize(source.Get(), GUID_WICPixelFormat24bppBGR,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom), "could not convert screenshot pixels");
    auto jpeg = encode_jpeg(converter.Get(), output_width, output_height, options.quality);
    return {output_width, output_height, std::move(jpeg)};
  }

 private:
  std::vector<std::uint8_t> encode_jpeg(IWICBitmapSource* source, std::uint32_t width,
                                        std::uint32_t height, std::uint8_t quality) {
    ComPtr<IStream> stream;
    check_hr(CreateStreamOnHGlobal(nullptr, TRUE, &stream), "could not create JPEG stream");
    ComPtr<IWICBitmapEncoder> encoder;
    check_hr(factory_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder), "could not create JPEG encoder");
    check_hr(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "could not initialize JPEG encoder");
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    check_hr(encoder->CreateNewFrame(&frame, &properties), "could not create JPEG frame");
    PROPBAG2 option{};
    option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
    VARIANT value{};
    value.vt = VT_R4;
    value.fltVal = static_cast<float>(quality) / 100.0f;
    check_hr(properties->Write(1, &option, &value), "could not set JPEG quality");
    check_hr(frame->Initialize(properties.Get()), "could not initialize JPEG frame");
    check_hr(frame->SetSize(width, height), "could not size JPEG frame");
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check_hr(frame->SetPixelFormat(&format), "could not set JPEG pixel format");
    check_hr(frame->WriteSource(source, nullptr), "could not write JPEG pixels");
    check_hr(frame->Commit(), "could not commit JPEG frame");
    check_hr(encoder->Commit(), "could not commit JPEG encoder");
    HGLOBAL global = nullptr;
    check_hr(GetHGlobalFromStream(stream.Get(), &global), "could not access JPEG bytes");
    STATSTG statistics{};
    check_hr(stream->Stat(&statistics, STATFLAG_NONAME), "could not measure JPEG bytes");
    check(statistics.cbSize.QuadPart <= ucu::kMaxMessage, "JPEG exceeds protocol message limit");
    const auto size = static_cast<std::size_t>(statistics.cbSize.QuadPart);
    const auto* bytes = static_cast<const std::uint8_t*>(GlobalLock(global));
    check(bytes != nullptr, "could not lock JPEG bytes");
    std::vector<std::uint8_t> result(bytes, bytes + size);
    GlobalUnlock(global);
    return result;
  }

  ComPtr<IWICImagingFactory> factory_;
};

void send_inputs(std::vector<INPUT>& inputs) {
  if (inputs.empty()) return;
  const auto sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  if (sent != inputs.size()) throw std::runtime_error("SendInput was rejected (the target may be elevated)");
}

void validate_point(std::int32_t x, std::int32_t y) {
  const auto d = desktop_bounds();
  check(x >= d.x && y >= d.y && static_cast<std::int64_t>(x) < static_cast<std::int64_t>(d.x) + d.width &&
        static_cast<std::int64_t>(y) < static_cast<std::int64_t>(d.y) + d.height,
        "point is outside the virtual desktop");
}

INPUT mouse_input(DWORD flags, DWORD data = 0) {
  INPUT input{};
  input.type = INPUT_MOUSE;
  input.mi.dwFlags = flags;
  input.mi.mouseData = data;
  return input;
}

void move_mouse(std::int32_t x, std::int32_t y) {
  validate_point(x, y);
  const auto d = desktop_bounds();
  INPUT input = mouse_input(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK);
  input.mi.dx = static_cast<LONG>(std::llround((x - d.x) * 65535.0 / std::max<std::uint32_t>(1, d.width - 1)));
  input.mi.dy = static_cast<LONG>(std::llround((y - d.y) * 65535.0 / std::max<std::uint32_t>(1, d.height - 1)));
  std::vector<INPUT> inputs{input};
  send_inputs(inputs);
}

void smooth_move(std::int32_t from_x, std::int32_t from_y, std::int32_t to_x,
                 std::int32_t to_y, std::uint32_t duration_ms) {
  check(duration_ms <= 10000, "move duration exceeds 10 seconds");
  if (duration_ms == 0) { move_mouse(to_x, to_y); return; }
  const auto steps = std::clamp<std::uint32_t>(duration_ms / 8, 2, 240);
  for (std::uint32_t i = 1; i <= steps; ++i) {
    const double t = static_cast<double>(i) / steps;
    move_mouse(static_cast<std::int32_t>(std::llround(from_x + (to_x - from_x) * t)),
               static_cast<std::int32_t>(std::llround(from_y + (to_y - from_y) * t)));
    std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms / steps));
  }
}

std::pair<DWORD, DWORD> button_flags(std::uint8_t button) {
  if (button == 1) return {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP};
  if (button == 2) return {MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP};
  if (button == 3) return {MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP};
  throw ucu::ProtocolError("invalid mouse button");
}

WORD key_code(std::string name) {
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  static const std::unordered_map<std::string, WORD> keys = {
      {"backspace", VK_BACK}, {"tab", VK_TAB}, {"enter", VK_RETURN}, {"shift", VK_SHIFT},
      {"ctrl", VK_CONTROL}, {"control", VK_CONTROL}, {"alt", VK_MENU}, {"pause", VK_PAUSE},
      {"capslock", VK_CAPITAL}, {"escape", VK_ESCAPE}, {"esc", VK_ESCAPE}, {"space", VK_SPACE},
      {"pageup", VK_PRIOR}, {"pagedown", VK_NEXT}, {"end", VK_END}, {"home", VK_HOME},
      {"left", VK_LEFT}, {"up", VK_UP}, {"right", VK_RIGHT}, {"down", VK_DOWN},
      {"insert", VK_INSERT}, {"delete", VK_DELETE}, {"win", VK_LWIN}, {"menu", VK_APPS},
      {"numlock", VK_NUMLOCK}, {"scrolllock", VK_SCROLL}, {"printscreen", VK_SNAPSHOT},
      {"volumeup", VK_VOLUME_UP}, {"volumedown", VK_VOLUME_DOWN}, {"volumemute", VK_VOLUME_MUTE}};
  if (const auto found = keys.find(name); found != keys.end()) return found->second;
  if (name.size() >= 2 && name[0] == 'f') {
    try {
      const int number = std::stoi(name.substr(1));
      if (number >= 1 && number <= 24) return static_cast<WORD>(VK_F1 + number - 1);
    } catch (...) {}
  }
  const auto wide = utf8_to_wide(name);
  if (wide.size() == 1) {
    const SHORT mapped = VkKeyScanW(wide[0]);
    if (mapped != -1) return LOBYTE(mapped);
  }
  throw ucu::ProtocolError("unknown key name");
}

INPUT keyboard_input(WORD key, bool up) {
  INPUT input{};
  input.type = INPUT_KEYBOARD;
  input.ki.wVk = key;
  input.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
  if (key == VK_LEFT || key == VK_RIGHT || key == VK_UP || key == VK_DOWN || key == VK_HOME ||
      key == VK_END || key == VK_PRIOR || key == VK_NEXT || key == VK_INSERT || key == VK_DELETE) {
    input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
  }
  return input;
}

std::vector<WORD> modifier_keys(std::uint8_t mask) {
  std::vector<WORD> keys;
  if (mask & 1) keys.push_back(VK_CONTROL);
  if (mask & 2) keys.push_back(VK_MENU);
  if (mask & 4) keys.push_back(VK_SHIFT);
  if (mask & 8) keys.push_back(VK_LWIN);
  return keys;
}

void execute(const Action& action) {
  if (action.type == 1) {
    POINT current{}; GetCursorPos(&current);
    smooth_move(current.x, current.y, action.a, action.b, action.duration);
  } else if (action.type == 2) {
    check(action.count >= 1 && action.count <= 3, "click count must be 1 to 3");
    move_mouse(action.a, action.b);
    const auto [down, up] = button_flags(action.button);
    std::vector<INPUT> inputs;
    for (std::uint8_t i = 0; i < action.count; ++i) { inputs.push_back(mouse_input(down)); inputs.push_back(mouse_input(up)); }
    send_inputs(inputs);
  } else if (action.type == 3) {
    validate_point(action.a, action.b); validate_point(action.c, action.d);
    move_mouse(action.a, action.b);
    const auto [down, up] = button_flags(action.button);
    std::vector<INPUT> press{mouse_input(down)}; send_inputs(press);
    try { smooth_move(action.a, action.b, action.c, action.d, action.duration); }
    catch (...) { std::vector<INPUT> release{mouse_input(up)}; send_inputs(release); throw; }
    std::vector<INPUT> release{mouse_input(up)}; send_inputs(release);
  } else if (action.type == 4) {
    move_mouse(action.a, action.b);
    std::vector<INPUT> inputs;
    if (action.d != 0) inputs.push_back(mouse_input(MOUSEEVENTF_WHEEL, static_cast<DWORD>(action.d)));
    if (action.c != 0) inputs.push_back(mouse_input(MOUSEEVENTF_HWHEEL, static_cast<DWORD>(action.c)));
    send_inputs(inputs);
  } else if (action.type == 5) {
    check(action.phase >= 1 && action.phase <= 3, "invalid key phase");
    const WORD key = key_code(action.text);
    auto modifiers = modifier_keys(action.modifiers);
    std::vector<INPUT> inputs;
    if (action.phase != 3) for (WORD modifier : modifiers) inputs.push_back(keyboard_input(modifier, false));
    if (action.phase == 1 || action.phase == 2) inputs.push_back(keyboard_input(key, false));
    if (action.phase == 1 || action.phase == 3) inputs.push_back(keyboard_input(key, true));
    if (action.phase != 2) for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) inputs.push_back(keyboard_input(*it, true));
    send_inputs(inputs);
  } else if (action.type == 6) {
    const auto text = utf8_to_wide(action.text);
    check(text.size() <= 100000, "text exceeds 100000 UTF-16 units");
    std::vector<INPUT> inputs;
    inputs.reserve(text.size() * 2);
    for (const wchar_t unit : text) {
      INPUT down{}; down.type = INPUT_KEYBOARD; down.ki.wScan = unit; down.ki.dwFlags = KEYEVENTF_UNICODE;
      INPUT up = down; up.ki.dwFlags |= KEYEVENTF_KEYUP;
      inputs.push_back(down); inputs.push_back(up);
      if (inputs.size() >= 1024) { send_inputs(inputs); inputs.clear(); }
    }
    send_inputs(inputs);
  } else if (action.type == 7) {
    check(action.duration <= 10000, "wait exceeds 10 seconds");
    std::this_thread::sleep_for(std::chrono::milliseconds(action.duration));
  } else {
    throw ucu::ProtocolError("unknown action type");
  }
}

void validate_action(const Action& action) {
  if (action.type == 1) {
    validate_point(action.a, action.b);
    check(action.duration <= 10000, "move duration exceeds 10 seconds");
  } else if (action.type == 2) {
    validate_point(action.a, action.b);
    (void)button_flags(action.button);
    check(action.count >= 1 && action.count <= 3, "click count must be 1 to 3");
  } else if (action.type == 3) {
    validate_point(action.a, action.b); validate_point(action.c, action.d);
    (void)button_flags(action.button);
    check(action.duration <= 10000, "drag duration exceeds 10 seconds");
  } else if (action.type == 4) {
    validate_point(action.a, action.b);
  } else if (action.type == 5) {
    check(action.phase >= 1 && action.phase <= 3, "invalid key phase");
    check((action.modifiers & 0xF0) == 0, "invalid modifier mask");
    (void)key_code(action.text);
  } else if (action.type == 6) {
    check(utf8_to_wide(action.text).size() <= 100000, "text exceeds 100000 UTF-16 units");
  } else if (action.type == 7) {
    check(action.duration <= 10000, "wait exceeds 10 seconds");
  }
}

Action read_action(ucu::Reader& reader) {
  Action action;
  action.type = reader.u8();
  if (action.type == 1) {
    action.a = reader.i32(); action.b = reader.i32(); action.duration = reader.u32();
  } else if (action.type == 2) {
    action.a = reader.i32(); action.b = reader.i32(); action.button = reader.u8(); action.count = reader.u8();
  } else if (action.type == 3) {
    action.a = reader.i32(); action.b = reader.i32(); action.c = reader.i32(); action.d = reader.i32();
    action.button = reader.u8(); action.duration = reader.u32();
  } else if (action.type == 4) {
    action.a = reader.i32(); action.b = reader.i32(); action.c = reader.i32(); action.d = reader.i32();
  } else if (action.type == 5) {
    action.text = reader.text16(); action.phase = reader.u8(); action.modifiers = reader.u8();
  } else if (action.type == 6) {
    action.text = reader.text32();
  } else if (action.type == 7) {
    action.duration = reader.u32();
  } else {
    throw ucu::ProtocolError("unknown action type");
  }
  validate_action(action);
  return action;
}

std::vector<std::uint8_t> response_body(bool ok, const std::string& error,
                                        std::uint64_t elapsed_us,
                                        const std::optional<Screenshot>& screenshot) {
  const auto desktop = desktop_bounds();
  ucu::Writer writer;
  writer.u8(ok ? 1 : 0); writer.text16(error);
  writer.i32(desktop.x); writer.i32(desktop.y); writer.u32(desktop.width); writer.u32(desktop.height);
  writer.text16("windows"); writer.u64(elapsed_us); writer.u8(screenshot ? 1 : 0);
  if (screenshot) {
    check(screenshot->jpeg.size() + 64 <= ucu::kMaxMessage, "JPEG exceeds protocol message limit");
    writer.u32(screenshot->width); writer.u32(screenshot->height); writer.text16("image/jpeg");
    writer.u32(static_cast<std::uint32_t>(screenshot->jpeg.size())); writer.raw(screenshot->jpeg);
  }
  return writer.data();
}

std::vector<std::uint8_t> handle_request(std::span<const std::uint8_t> payload,
                                         const std::string& expected_token,
                                         Capturer& capturer) {
  const auto start = Clock::now();
  try {
    ucu::Reader reader(payload);
    check(reader.text16() == expected_token, "authentication token mismatch");
    const auto command = reader.u8();
    std::optional<Screenshot> screenshot;
    if (command == 1) {
      check(reader.empty(), "trailing status data");
    } else if (command == 2) {
      const auto options = read_capture_options(reader);
      check(reader.empty(), "trailing capture data");
      screenshot = capturer.capture(options);
    } else if (command == 3) {
      const auto count = reader.u16();
      check(count <= 128, "at most 128 actions are allowed");
      std::vector<Action> actions;
      actions.reserve(count);
      for (std::uint16_t i = 0; i < count; ++i) actions.push_back(read_action(reader));
      const bool capture_after = reader.u8() != 0;
      CaptureOptions options;
      if (capture_after) options = read_capture_options(reader);
      const auto settle_ms = reader.u32();
      check(settle_ms <= 5000, "settle_ms exceeds 5000");
      check(reader.empty(), "trailing execute data");
      for (const auto& action : actions) execute(action);
      if (settle_ms) std::this_thread::sleep_for(std::chrono::milliseconds(settle_ms));
      if (capture_after) screenshot = capturer.capture(options);
    } else {
      throw ucu::ProtocolError("unknown command");
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    return response_body(true, "", static_cast<std::uint64_t>(elapsed), screenshot);
  } catch (const std::exception& error) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    return response_body(false, error.what(), static_cast<std::uint64_t>(elapsed), std::nullopt);
  }
}

struct Partial {
  std::uint16_t count{};
  std::vector<std::optional<std::vector<std::uint8_t>>> pieces;
  std::size_t received{};
  std::size_t total{};
  Clock::time_point updated{};
};

struct Cached {
  std::vector<std::vector<std::uint8_t>> datagrams;
  Clock::time_point created{};
};

std::string request_key(const ucu::RequestId& id, const sockaddr_in& sender) {
  auto key = ucu::id_key(id);
  key.append(reinterpret_cast<const char*>(&sender.sin_addr.s_addr), sizeof(sender.sin_addr.s_addr));
  key.append(reinterpret_cast<const char*>(&sender.sin_port), sizeof(sender.sin_port));
  return key;
}

void send_datagrams(SOCKET socket, const sockaddr_in& target,
                    const std::vector<std::vector<std::uint8_t>>& datagrams) {
  for (const auto& datagram : datagrams) {
    sendto(socket, reinterpret_cast<const char*>(datagram.data()), static_cast<int>(datagram.size()), 0,
           reinterpret_cast<const sockaddr*>(&target), sizeof(target));
  }
}

struct Config {
  std::string host{"127.0.0.1"};
  unsigned short port{47992};
  std::string token;
};

Config parse_config(int argc, char** argv) {
  Config config;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--host" && i + 1 < argc) config.host = argv[++i];
    else if (arg == "--port" && i + 1 < argc) {
      const auto port = std::stoul(argv[++i]);
      check(port > 0 && port <= 65535, "port is invalid");
      config.port = static_cast<unsigned short>(port);
    } else if (arg == "--token" && i + 1 < argc) config.token = argv[++i];
    else if (arg == "--help") {
      std::cout << "udp-desktop-agent [--host 127.0.0.1] [--port 47992] [--token TOKEN]\n";
      std::exit(0);
    } else throw std::runtime_error("unknown or incomplete option: " + arg);
  }
  if (config.host != "127.0.0.1" && config.token.empty()) {
    throw std::runtime_error("a token is required when binding outside 127.0.0.1");
  }
  return config;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto config = parse_config(argc, argv);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    check_hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED), "COM initialization failed");
    WSADATA winsock{};
    if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0) throw std::runtime_error("Winsock initialization failed");
    SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_SOCKET) throw std::runtime_error("could not create UDP socket");
    int receive_buffer = 4 * 1024 * 1024;
    setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&receive_buffer),
               sizeof(receive_buffer));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(config.port);
    if (InetPtonA(AF_INET, config.host.c_str(), &address.sin_addr) != 1 ||
        bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
      closesocket(socket); throw std::runtime_error("could not bind UDP socket");
    }
    Capturer capturer;
    std::unordered_map<std::string, Partial> partials;
    std::unordered_map<std::string, Cached> cache;
    std::vector<std::uint8_t> buffer(65535);
    std::cout << "UDP desktop agent listening on " << config.host << ':' << config.port << "\n";

    for (;;) {
      sockaddr_in sender{};
      int sender_size = sizeof(sender);
      const int size = recvfrom(socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                reinterpret_cast<sockaddr*>(&sender), &sender_size);
      if (size <= 0) continue;
      try {
        const auto packet = ucu::parse_packet(std::span(buffer.data(), static_cast<std::size_t>(size)));
        if (packet.kind != ucu::kRequest) continue;
        const auto now = Clock::now();
        for (auto p = partials.begin(); p != partials.end();) {
          if (now - p->second.updated > std::chrono::seconds(5)) p = partials.erase(p); else ++p;
        }
        for (auto c = cache.begin(); c != cache.end();) {
          if (now - c->second.created > std::chrono::seconds(30)) c = cache.erase(c); else ++c;
        }
        const auto key = request_key(packet.request_id, sender);
        if (const auto found = cache.find(key); found != cache.end()) {
          send_datagrams(socket, sender, found->second.datagrams);
          continue;
        }
        auto [it, inserted] = partials.try_emplace(key);
        auto& partial = it->second;
        if (inserted) {
          partial.count = packet.fragment_count;
          partial.pieces.resize(packet.fragment_count);
        }
        if (partial.count != packet.fragment_count) { partials.erase(it); continue; }
        if (!partial.pieces[packet.sequence]) {
          partial.total += packet.payload.size();
          if (partial.total > ucu::kMaxMessage) { partials.erase(it); continue; }
          partial.pieces[packet.sequence] = std::move(packet.payload);
          ++partial.received;
        }
        partial.updated = Clock::now();
        if (partial.received == partial.count) {
          std::vector<std::uint8_t> request;
          request.reserve(partial.total);
          for (const auto& piece : partial.pieces) request.insert(request.end(), piece->begin(), piece->end());
          partials.erase(it);
          const auto response = handle_request(request, config.token, capturer);
          auto datagrams = ucu::fragment(ucu::kResponse, packet.request_id, response);
          send_datagrams(socket, sender, datagrams);
          cache.emplace(key, Cached{std::move(datagrams), Clock::now()});
        }
      } catch (const std::exception&) {
        // Malformed UDP input is ignored; valid requests receive structured errors.
      }
    }
  } catch (const std::exception& error) {
    std::cerr << "error: " << error.what() << '\n';
    return 1;
  }
}
