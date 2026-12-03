// 贴图窗口实现。头文件写清了分工与交互，这里记实现上的取舍。
#include "gui/pin_window.h"

#include <objbase.h>
#include <windows.h>

#include "gdiplus_compat.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "gui/ui_ids.h"
#include "gui/widgets.h"
#include "screenshot/capture.h"
#include "screenshot/image_io.h"

namespace gui::pin_window {
namespace {

const wchar_t* kClass = L"hibernate_ctl_pin";
constexpr int kMinZoomPercent = 20;
constexpr int kMaxZoomPercent = 400;

struct Pin {
  HWND hwnd = nullptr;
  int index = 0;
  std::vector<uint8_t> pixels;  // 自顶向下 BGRA（原图，不随缩放变化）
  int w = 0;
  int h = 0;
  int zoom_percent = 100;
  int alpha = 100;
  bool topmost = true;
  bool show_border = true;
  bool dragging = false;
  bool hover = false;
  POINT drag_origin{};
  RECT drag_start{};
  std::unique_ptr<Gdiplus::Bitmap> bitmap;
  HDC mem_dc = nullptr;
  HBITMAP mem_bmp = nullptr;
  int mem_w = 0;
  int mem_h = 0;
};

std::vector<Pin*> g_pins;
int g_next_index = 0;

Pin* find_pin(HWND hwnd) {
  for (Pin* p : g_pins) {
    if (p != nullptr && p->hwnd == hwnd) return p;
  }
  return nullptr;
}

Pin* find_index(int index) {
  for (Pin* p : g_pins) {
    if (p != nullptr && p->index == index) return p;
  }
  return nullptr;
}

void release_backbuffer(Pin* pin) {
  if (pin->mem_dc != nullptr) {
    if (pin->mem_bmp != nullptr) ::DeleteObject(::SelectObject(pin->mem_dc, pin->mem_bmp));
    ::DeleteDC(pin->mem_dc);
    pin->mem_dc = nullptr;
  }
  pin->mem_bmp = nullptr;
  pin->mem_w = 0;
  pin->mem_h = 0;
}

void destroy_pin(Pin* pin) {
  if (pin == nullptr) return;
  if (pin->hwnd != nullptr) ::DestroyWindow(pin->hwnd);
}

void paint(Pin* pin) {
  PAINTSTRUCT ps{};
  HDC hdc = ::BeginPaint(pin->hwnd, &ps);
  RECT rc{};
  ::GetClientRect(pin->hwnd, &rc);
  const int w = rc.right - rc.left;
  const int h = rc.bottom - rc.top;
  if (w <= 0 || h <= 0) {
    ::EndPaint(pin->hwnd, &ps);
    return;
  }

  if (pin->mem_dc == nullptr || w > pin->mem_w || h > pin->mem_h) {
    release_backbuffer(pin);
    pin->mem_dc = ::CreateCompatibleDC(hdc);
    if (pin->mem_dc != nullptr) pin->mem_bmp = ::CreateCompatibleBitmap(hdc, w, h);
    if (pin->mem_dc == nullptr || pin->mem_bmp == nullptr) {
      release_backbuffer(pin);
      ::EndPaint(pin->hwnd, &ps);
      return;
    }
    ::SelectObject(pin->mem_dc, pin->mem_bmp);
    pin->mem_w = w;
    pin->mem_h = h;
  }

  {
    Gdiplus::Graphics gfx(pin->mem_dc);
    gfx.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    if (pin->bitmap) {
      gfx.DrawImage(pin->bitmap.get(), Gdiplus::Rect(0, 0, w, h));
    }
    if (pin->show_border && pin->hover) {
      Gdiplus::Pen pen(Gdiplus::Color(255, 0x00, 0x93, 0xF9), 2.0f);
      gfx.DrawRectangle(&pen, 1, 1, w - 3, h - 3);
    }
  }
  ::BitBlt(hdc, 0, 0, w, h, pin->mem_dc, 0, 0, SRCCOPY);
  ::EndPaint(pin->hwnd, &ps);
}

void apply_region(Pin* pin, int w, int h) {
  HRGN region = ::CreateRoundRectRgn(0, 0, w + 1, h + 1, 10, 10);
  if (region != nullptr) ::SetWindowRgn(pin->hwnd, region, TRUE);  // 成功后 region 归系统所有
}

// 订阅一次「光标离开」（3.24.0）。Windows 只在鼠标**移动**时发 WM_MOUSEMOVE，光标走了不会
// 自己通知；不订阅 TME_LEAVE 的话 hover 一旦置真就再也不回退，边框会一直挂着。一次订阅只
// 对应一次离开，所以每次置真 / 每次离开后都要重新订阅。
void track_mouse_leave(HWND hwnd) {
  TRACKMOUSEEVENT tme{};
  tme.cbSize = sizeof(tme);
  tme.dwFlags = TME_LEAVE;
  tme.hwndTrack = hwnd;
  ::TrackMouseEvent(&tme);
}

void resize_to_zoom(Pin* pin, bool keep_center) {
  if (pin->hwnd == nullptr) return;
  RECT rc{};
  ::GetWindowRect(pin->hwnd, &rc);
  const int cx = (rc.left + rc.right) / 2;
  const int cy = (rc.top + rc.bottom) / 2;
  const int w = std::max(8, pin->w * pin->zoom_percent / 100);
  const int h = std::max(8, pin->h * pin->zoom_percent / 100);
  int x = keep_center ? cx - w / 2 : rc.left;
  int y = keep_center ? cy - h / 2 : rc.top;
  ::SetWindowPos(pin->hwnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, x, y, w, h,
                 SWP_NOACTIVATE);
  apply_region(pin, w, h);
  ::InvalidateRect(pin->hwnd, nullptr, FALSE);
}

void set_alpha(Pin* pin, int alpha) {
  pin->alpha = std::clamp(alpha, 10, 100);
  ::SetLayeredWindowAttributes(pin->hwnd, 0, static_cast<BYTE>(pin->alpha * 255 / 100), LWA_ALPHA);
}

// 右键菜单。用 TrackPopupMenu 的返回值直接派发（不经 WM_COMMAND）：
// 菜单项与命令号一一对应，但**返回值是命令号本身**，省掉一次「wParam 解包」，
// 也不会与主窗口的命令派发混淆。
void show_menu(Pin* pin) {
  HMENU menu = ::CreatePopupMenu();
  if (menu == nullptr) return;
  const std::wstring top = pin->topmost ? L"✓ 恒置顶" : L"恒置顶";
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotCopy), L"复制");
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotSave), L"另存为…");
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotTopmost), top.c_str());
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotReset), L"恢复 100%");
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotAlphaDown), L"更透明");
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotAlphaUp), L"更不透明");
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotClose), L"关闭");
  ::AppendMenuW(menu, MF_STRING, pin_cmd(pin->index, kPinSlotCloseAll), L"关闭全部");

  POINT pt{};
  ::GetCursorPos(&pt);
  ::SetForegroundWindow(pin->hwnd);
  const UINT cmd = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, pin->hwnd,
                                    nullptr);
  ::DestroyMenu(menu);
  if (cmd != 0) {
    const int index = pin_index_of(static_cast<int>(cmd));
    const int slot = pin_slot_of(static_cast<int>(cmd));
    Pin* target = find_index(index);
    if (target == nullptr) return;
    switch (slot) {
      case kPinSlotCopy: {
        std::string error;
        screenshot::image_io::copy_bgra(target->hwnd, target->pixels.data(), target->w, target->h,
                                        target->w * 4, error);
        break;
      }
      case kPinSlotSave: {
        const std::wstring suggested =
            screenshot::image_io::default_path(screenshot::image_io::pictures_dir(), 0,
                                               screenshot::image_io::Format::Png);
        const std::wstring path = screenshot::image_io::ask_save_path(
            target->hwnd, suggested, screenshot::image_io::Format::Png);
        if (!path.empty()) {
          std::string error;
          screenshot::image_io::save_bgra(path, target->pixels.data(), target->w, target->h,
                                          target->w * 4, screenshot::image_io::Format::Png, 90,
                                          error);
        }
        break;
      }
      case kPinSlotTopmost:
        target->topmost = !target->topmost;
        ::SetWindowPos(target->hwnd, target->topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        break;
      case kPinSlotReset:
        target->zoom_percent = 100;
        resize_to_zoom(target, true);
        break;
      case kPinSlotAlphaDown:
        set_alpha(target, target->alpha - 10);
        break;
      case kPinSlotAlphaUp:
        set_alpha(target, target->alpha + 10);
        break;
      case kPinSlotClose:
        destroy_pin(target);
        break;
      case kPinSlotCloseAll:
        close_all();
        break;
      default:
        break;
    }
  }
}

LRESULT CALLBACK pin_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  Pin* pin = reinterpret_cast<Pin*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

  switch (msg) {
    case WM_NCCREATE: {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      if (pin != nullptr) paint(pin);
      return 0;
    case WM_MOUSEMOVE: {
      if (pin == nullptr) break;
      if (!pin->hover) {
        pin->hover = true;
        track_mouse_leave(hwnd);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        ::SetCursor(::LoadCursorW(nullptr, (LPCWSTR)IDC_SIZEALL));
      }
      if (pin->dragging) {
        POINT pt{};
        ::GetCursorPos(&pt);
        ::SetWindowPos(hwnd, pin->topmost ? HWND_TOPMOST : HWND_NOTOPMOST,
                       pin->drag_start.left + (pt.x - pin->drag_origin.x),
                       pin->drag_start.top + (pt.y - pin->drag_origin.y), 0, 0,
                       SWP_NOSIZE | SWP_NOACTIVATE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (pin == nullptr) break;
      // 拖动期间光标能移出窗口（SetCapture 收着鼠标消息）。这时**既不收边框也不要重新订阅**：
      // 光标此刻就在窗外，TrackMouseEvent(TME_LEAVE) 会立刻再投一条 WM_MOUSELEAVE，来回自我
      // 触发成死循环。收尾交给 WM_LBUTTONUP（按光标位置重算一次）。
      if (pin->dragging) return 0;
      if (pin->hover) {
        pin->hover = false;
        ::InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lParam) == HTCLIENT && pin != nullptr) {
        ::SetCursor(::LoadCursorW(nullptr, (LPCWSTR)IDC_SIZEALL));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN:
      if (pin == nullptr) break;
      pin->dragging = true;
      ::GetCursorPos(&pin->drag_origin);
      ::GetWindowRect(hwnd, &pin->drag_start);
      ::SetCapture(hwnd);
      ::SetForegroundWindow(hwnd);
      return 0;
    case WM_LBUTTONUP:
      if (pin == nullptr) break;
      pin->dragging = false;
      ::ReleaseCapture();
      // 拖动收尾时重算一次悬停：拖动期间那次 WM_MOUSELEAVE 被上面吞掉了（也可能光标出了窗又
      // 回来，把订阅吃没了），这里按光标真实位置对齐。只在光标**仍在窗内**时重新订阅 ——
      // 在窗外调 TrackMouseEvent(TME_LEAVE) 会立刻回一条 WM_MOUSELEAVE。
      {
        POINT pt{};
        ::GetCursorPos(&pt);
        RECT rc{};
        ::GetWindowRect(hwnd, &rc);
        const bool inside = ::PtInRect(&rc, pt) != FALSE;
        if (inside) track_mouse_leave(hwnd);
        if (inside != pin->hover) {
          pin->hover = inside;
          ::InvalidateRect(hwnd, nullptr, FALSE);
        }
      }
      return 0;
    case WM_LBUTTONDBLCLK:
      destroy_pin(pin);
      return 0;
    case WM_RBUTTONUP:
      if (pin != nullptr) show_menu(pin);
      return 0;
    case WM_MOUSEWHEEL: {
      if (pin == nullptr) return 0;
      const int delta = static_cast<short>(HIWORD(wParam));
      const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (ctrl) {
        set_alpha(pin, pin->alpha + (delta > 0 ? 5 : -5));
      } else {
        const int step = delta > 0 ? 10 : -10;
        pin->zoom_percent = std::clamp(pin->zoom_percent + step, kMinZoomPercent, kMaxZoomPercent);
        resize_to_zoom(pin, true);
      }
      return 0;
    }
    case WM_KEYDOWN:
      if (wParam == VK_ESCAPE) {
        destroy_pin(pin);
        return 0;
      }
      break;
    case WM_DESTROY: {
      if (pin != nullptr) {
        g_pins.erase(std::remove(g_pins.begin(), g_pins.end(), pin), g_pins.end());
        release_backbuffer(pin);
        delete pin;
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      }
      return 0;
    }
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ensure_class() {
  static bool registered = false;
  if (registered) return true;
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = pin_wndproc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.hCursor = ::LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
  wc.lpszClassName = kClass;
  if (!::RegisterClassExW(&wc) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
  registered = true;
  return true;
}

}  // namespace

bool show_pin(const void* bgra, int w, int h, int pitch, POINT screen_pos, const Options& opt,
              std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  if (!ensure_class()) {
    error = "注册贴图窗口类失败";
    return false;
  }
  if (static_cast<int>(g_pins.size()) >= kPinMaxWindows) {
    error = "贴图数量已达上限（32 张）";
    return false;
  }

  auto pin = std::make_unique<Pin>();
  pin->w = w;
  pin->h = h;
  pin->pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
  for (int y = 0; y < h; ++y) {
    std::memcpy(pin->pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                static_cast<const uint8_t*>(bgra) +
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch),
                static_cast<std::size_t>(w) * 4u);
  }
  pin->bitmap = std::make_unique<Gdiplus::Bitmap>(w, h, w * 4, PixelFormat32bppRGB,
                                                  pin->pixels.data());
  if (pin->bitmap->GetLastStatus() != Gdiplus::Ok) {
    error = "创建贴图位图失败";
    return false;
  }
  pin->alpha = std::clamp(opt.alpha, 10, 100);
  pin->topmost = opt.topmost;
  pin->show_border = opt.show_border;
  pin->index = g_next_index++;

  // 夹进虚屏：多屏布局里右下角的贴图很容易算到屏幕外，用户会以为「贴图没出来」。
  const RECT virt = screenshot::virtual_rect();
  const int vl = static_cast<int>(virt.left);
  const int vt = static_cast<int>(virt.top);
  const int max_x = std::max(vl, static_cast<int>(virt.right) - w);
  const int max_y = std::max(vt, static_cast<int>(virt.bottom) - h);
  const int x = std::clamp(static_cast<int>(screen_pos.x), static_cast<int>(virt.left), max_x);
  const int y = std::clamp(static_cast<int>(screen_pos.y), static_cast<int>(virt.top), max_y);

  HWND hwnd = ::CreateWindowExW(
      WS_EX_TOOLWINDOW | (pin->topmost ? WS_EX_TOPMOST : 0) | WS_EX_LAYERED, kClass, L"贴图",
      WS_POPUP, x, y, w, h, nullptr, nullptr, ::GetModuleHandleW(nullptr), pin.get());
  if (hwnd == nullptr) {
    error = "创建贴图窗口失败";
    return false;
  }
  pin->hwnd = hwnd;
  ::SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(pin->alpha * 255 / 100), LWA_ALPHA);
  apply_region(pin.get(), w, h);
  // 光标已经在贴图矩形里就先把 hover 置真：首帧 WM_PAINT 才会带边框，不用等用户先动一下鼠标
  // （3.24.0）。贴在别处时保持 false，贴图刚出现就是干净的。
  const RECT pin_rect{x, y, x + w, y + h};
  POINT cursor{};
  ::GetCursorPos(&cursor);
  pin->hover = ::PtInRect(&pin_rect, cursor) != FALSE;

  // 显示与 z 序一起做完（3.23.12）：不用 ShowWindow，而是明确指出落到哪个 z 序带 ——
  // 恒置顶关掉时贴图是普通窗口，ShowWindow 的落点取决于「当时前台是谁」，一旦调用前有窗口
  // 刚被激活（例如关闭恒置顶后从覆盖层里贴图），贴图会正好落在它后面 =「贴图消失」；
  // 用 HWND_TOP 显式抬到非置顶带最上层，置顶时仍走 HWND_TOPMOST。SWP_NOACTIVATE 不抢焦点。
  // 注意：所有需要 pin 的动作（显示 / z 序 / 悬停订阅）都必须在 release() 之前做完 ——
  // 之后智能指针为 nullptr，再读 pin->xxx 就是空指针 + 字段偏移（3.23.12 崩在 0x38 那次）。
  ::SetWindowPos(hwnd, pin->topmost ? HWND_TOPMOST : HWND_TOP, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
  if (pin->hover) track_mouse_leave(hwnd);  // 已经在上面了，同样要能收到「离开」
  g_pins.push_back(pin.release());
  return true;
}

bool show_pin_from_clipboard(POINT screen_pos, const Options& opt, std::string& error) {
  error.clear();
  if (!::OpenClipboard(nullptr)) {
    error = "打开剪贴板失败（被其它程序占用）";
    return false;
  }

  std::vector<uint8_t> pixels;
  int w = 0;
  int h = 0;

  // 优先取注册的 "PNG"（保真、带 alpha）；没有再退回 CF_DIB。
  const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
  if (png_format != 0 && ::IsClipboardFormatAvailable(png_format)) {
    HANDLE handle = ::GetClipboardData(png_format);
    if (handle != nullptr) {
      const SIZE_T size = ::GlobalSize(handle);
      const void* src = ::GlobalLock(handle);
      if (src != nullptr && size > 0) {
        HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, size);
        if (mem != nullptr) {
          void* dst = ::GlobalLock(mem);
          if (dst != nullptr) {
            std::memcpy(dst, src, size);
            ::GlobalUnlock(mem);
            IStream* stream = nullptr;
            if (SUCCEEDED(::CreateStreamOnHGlobal(mem, TRUE, &stream)) && stream != nullptr) {
              Gdiplus::Bitmap bmp(stream);
              if (bmp.GetLastStatus() == Gdiplus::Ok) {
                w = static_cast<int>(bmp.GetWidth());
                h = static_cast<int>(bmp.GetHeight());
                if (w > 0 && h > 0) {
                  Gdiplus::Rect rect(0, 0, w, h);
                  Gdiplus::BitmapData data{};
                  if (bmp.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppRGB, &data) ==
                      Gdiplus::Ok) {
                    pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
                    for (int y = 0; y < h; ++y) {
                      std::memcpy(pixels.data() +
                                      static_cast<std::size_t>(y) * static_cast<std::size_t>(w) * 4u,
                                  static_cast<const uint8_t*>(data.Scan0) +
                                      static_cast<std::size_t>(y) * data.Stride,
                                  static_cast<std::size_t>(w) * 4u);
                    }
                    bmp.UnlockBits(&data);
                  }
                }
              }
              stream->Release();
            }
          } else {
            ::GlobalFree(mem);
          }
        }
      }
      ::GlobalUnlock(handle);
    }
  }

  if (pixels.empty() && ::IsClipboardFormatAvailable(CF_DIB)) {
    HANDLE handle = ::GetClipboardData(CF_DIB);
    if (handle != nullptr) {
      const void* src = ::GlobalLock(handle);
      if (src != nullptr) {
        const auto* bih = static_cast<const BITMAPINFOHEADER*>(src);
        const int bit_count = bih->biBitCount;
        const int src_w = static_cast<int>(bih->biWidth);
        const int src_h = std::abs(static_cast<int>(bih->biHeight));
        const bool bottom_up = bih->biHeight > 0;
        if ((bit_count == 24 || bit_count == 32) && src_w > 0 && src_h > 0) {
          const auto* src_bits = static_cast<const uint8_t*>(src) + sizeof(BITMAPINFOHEADER);
          const int src_stride = ((src_w * bit_count + 31) / 32) * 4;
          pixels.resize(static_cast<std::size_t>(src_w) * static_cast<std::size_t>(src_h) * 4u);
          for (int y = 0; y < src_h; ++y) {
            const int sy = bottom_up ? (src_h - 1 - y) : y;
            const uint8_t* row = src_bits + static_cast<std::size_t>(sy) *
                                                static_cast<std::size_t>(src_stride);
            auto* out = pixels.data() +
                        static_cast<std::size_t>(y) * static_cast<std::size_t>(src_w) * 4u;
            for (int x = 0; x < src_w; ++x) {
              out[x * 4 + 0] = row[x * (bit_count / 8) + 0];
              out[x * 4 + 1] = row[x * (bit_count / 8) + 1];
              out[x * 4 + 2] = row[x * (bit_count / 8) + 2];
              out[x * 4 + 3] = 255;
            }
          }
          w = src_w;
          h = src_h;
        }
        ::GlobalUnlock(handle);
      }
    }
  }
  ::CloseClipboard();

  if (pixels.empty() || w <= 0 || h <= 0) {
    error = "剪贴板里没有图片";
    return false;
  }
  return show_pin(pixels.data(), w, h, w * 4, screen_pos, opt, error);
}

void toggle_all_visible() {
  if (g_pins.empty()) return;
  bool any_visible = false;
  for (Pin* pin : g_pins) {
    if (pin != nullptr && ::IsWindowVisible(pin->hwnd)) any_visible = true;
  }
  for (Pin* pin : g_pins) {
    if (pin == nullptr) continue;
    if (any_visible) {
      ::ShowWindow(pin->hwnd, SW_HIDE);
      continue;
    }
    // 重新显示时同样显式指定落哪个 z 序带（理由同 show_pin 的注释）：否则「隐藏全部 → 再显示」
    // 之后，恒置顶关掉的那些贴图可能落在当前前台窗口后面，看着像没显示出来。
    ::SetWindowPos(pin->hwnd, pin->topmost ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  }
}

void close_all() {
  // 遍历期间窗口过程会改写 g_pins，因此先拷一份句柄再逐个销毁。
  std::vector<HWND> handles;
  handles.reserve(g_pins.size());
  for (Pin* pin : g_pins) {
    if (pin != nullptr) handles.push_back(pin->hwnd);
  }
  for (HWND hwnd : handles) ::DestroyWindow(hwnd);
}

int count() { return static_cast<int>(g_pins.size()); }

void teardown() { close_all(); }

}  // namespace gui::pin_window
