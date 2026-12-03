// 截图输出实现。头文件写清了 WHY，这里记踩坑。
#include "screenshot/image_io.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windows.h>

#include "gdiplus_compat.h"

#include <algorithm>
#include <cstring>

#include "screenshot/annot.h"

namespace screenshot::image_io {
namespace {

const wchar_t* mime_of(Format format) {
  switch (format) {
    case Format::Jpg:
      return L"image/jpeg";
    case Format::Bmp:
      return L"image/bmp";
    case Format::Png:
    default:
      return L"image/png";
  }
}

bool encoder_clsid(const wchar_t* mime, CLSID& out) {
  UINT num = 0;
  UINT size = 0;
  if (Gdiplus::GetImageEncodersSize(&num, &size) != Gdiplus::Ok || size == 0) return false;
  std::vector<uint8_t> buf(size);
  auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
  if (Gdiplus::GetImageEncoders(num, size, codecs) != Gdiplus::Ok) return false;
  for (UINT i = 0; i < num; ++i) {
    if (codecs[i].MimeType != nullptr && ::wcscmp(codecs[i].MimeType, mime) == 0) {
      out = codecs[i].Clsid;
      return true;
    }
  }
  return false;
}

int clamp_quality(int q) { return std::clamp(q, 1, 100); }

}  // namespace

bool save_bgra(const std::wstring& path, const void* bgra, int w, int h, int pitch, Format format,
               int jpeg_quality, std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  CLSID clsid{};
  if (!encoder_clsid(mime_of(format), clsid)) {
    error = "系统缺少该格式的 GDI+ 编码器";
    return false;
  }

  Gdiplus::Bitmap bmp(w, h, pitch, PixelFormat32bppRGB, const_cast<BYTE*>(
                                                            static_cast<const BYTE*>(bgra)));
  if (bmp.GetLastStatus() != Gdiplus::Ok) {
    error = "包装位图失败（内存不足？）";
    return false;
  }

  Gdiplus::Status status = Gdiplus::Ok;
  if (format == Format::Jpg) {
    ULONG quality = static_cast<ULONG>(clamp_quality(jpeg_quality));
    // GDI+ 的 EncoderParameters 是「Count + 内联数组 Parameter[1]」的老式结构，
    // 没有带数量的构造函数（写成 params(1) 会编译失败，且没有 Param 成员）。
    Gdiplus::EncoderParameters params{};
    params.Count = 1;
    params.Parameter[0].Guid = Gdiplus::EncoderQuality;
    params.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    params.Parameter[0].Value = &quality;
    status = bmp.Save(path.c_str(), &clsid, &params);
  } else {
    status = bmp.Save(path.c_str(), &clsid, nullptr);
  }
  if (status != Gdiplus::Ok) {
    error = "写入文件失败（目录不可写 / 磁盘已满 / 文件被占用）";
    return false;
  }
  return true;
}

bool save_region(const screenshot::Snapshot& snap, const std::vector<gui::annot_math::Shape>& shapes,
                 const RECT& region, const std::wstring& path, Format format, int jpeg_quality,
                 std::string& error) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> buf = region_to_bgra(snap, shapes, region, w, h);
  if (buf.empty()) {
    error = "选区为空，无法保存";
    return false;
  }
  return save_bgra(path, buf.data(), w, h, w * 4, format, jpeg_quality, error);
}

std::vector<uint8_t> region_to_bgra(const screenshot::Snapshot& snap,
                                    const std::vector<gui::annot_math::Shape>& shapes,
                                    const RECT& region, int& out_w, int& out_h) {
  out_w = static_cast<int>(region.right - region.left);
  out_h = static_cast<int>(region.bottom - region.top);
  if (out_w <= 0 || out_h <= 0) return {};
  std::vector<uint8_t> buf(static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h) * 4u);

  RenderContext rc;
  rc.desktop = snap.bits;
  rc.desktop_pitch = snap.pitch;
  rc.vx = snap.vx;
  rc.vy = snap.vy;
  rc.vw = snap.vw;
  rc.vh = snap.vh;
  if (!render_region(rc, shapes, region, buf.data(), out_w * 4)) return {};
  return buf;
}

namespace {

// 把一段内存装进剪贴板（GlobalAlloc + 所有权转移）。
bool put_clipboard_block(UINT format, const void* data, std::size_t size) {
  HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, size);
  if (mem == nullptr) return false;
  void* dst = ::GlobalLock(mem);
  if (dst == nullptr) {
    ::GlobalFree(mem);
    return false;
  }
  std::memcpy(dst, data, size);
  ::GlobalUnlock(mem);
  if (::SetClipboardData(format, mem) == nullptr) {
    ::GlobalFree(mem);
    return false;
  }
  // 成功后所有权归剪贴板，不能再 GlobalFree。
  return true;
}

// 编码一份 PNG 字节（剪贴板用的高保真格式）。
std::vector<uint8_t> encode_png_bytes(const void* bgra, int w, int h, int pitch) {
  std::vector<uint8_t> out;
  CLSID clsid{};
  if (!encoder_clsid(L"image/png", clsid)) return out;
  Gdiplus::Bitmap bmp(w, h, pitch, PixelFormat32bppRGB,
                      const_cast<BYTE*>(static_cast<const BYTE*>(bgra)));
  if (bmp.GetLastStatus() != Gdiplus::Ok) return out;

  IStream* stream = nullptr;
  if (FAILED(::CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || stream == nullptr) return out;
  if (bmp.Save(stream, &clsid, nullptr) != Gdiplus::Ok) {
    stream->Release();
    return out;
  }
  HGLOBAL glob = nullptr;
  if (SUCCEEDED(::GetHGlobalFromStream(stream, &glob)) && glob != nullptr) {
    const SIZE_T size = ::GlobalSize(glob);
    const void* src = ::GlobalLock(glob);
    if (src != nullptr) {
      out.resize(static_cast<std::size_t>(size));
      std::memcpy(out.data(), src, static_cast<std::size_t>(size));
      ::GlobalUnlock(glob);
    }
  }
  stream->Release();
  return out;
}

// CF_DIB 的位必须是**自底向上**（biHeight 为正）。我们的画布是自顶向下，
// 这里逐行倒着拷 —— 直接用负高度写进 CF_DIB 的话，粘贴到画图里会是上下颠倒的。
std::vector<uint8_t> encode_dib_bytes(const void* bgra, int w, int h, int pitch) {
  const std::size_t row = static_cast<std::size_t>(w) * 4u;
  std::vector<uint8_t> out(sizeof(BITMAPINFOHEADER) + row * static_cast<std::size_t>(h));
  auto* hdr = reinterpret_cast<BITMAPINFOHEADER*>(out.data());
  hdr->biSize = sizeof(BITMAPINFOHEADER);
  hdr->biWidth = w;
  hdr->biHeight = h;
  hdr->biPlanes = 1;
  hdr->biBitCount = 32;
  hdr->biCompression = BI_RGB;
  hdr->biSizeImage = static_cast<DWORD>(row * static_cast<std::size_t>(h));
  const auto* src = static_cast<const uint8_t*>(bgra);
  for (int y = 0; y < h; ++y) {
    std::memcpy(out.data() + sizeof(BITMAPINFOHEADER) +
                    static_cast<std::size_t>(h - 1 - y) * row,
                src + static_cast<std::size_t>(y) * static_cast<std::size_t>(pitch), row);
  }
  return out;
}

}  // namespace

bool copy_bgra(HWND owner, const void* bgra, int w, int h, int pitch, std::string& error) {
  error.clear();
  if (bgra == nullptr || w <= 0 || h <= 0 || pitch < w * 4) {
    error = "位图参数非法";
    return false;
  }
  // 先编码再开剪贴板：PNG 编码 4K 图要几十到一百多毫秒，占着剪贴板会让别的程序
  // 的复制操作在这期间失败（OpenClipboard 有超时）。
  const std::vector<uint8_t> png = encode_png_bytes(bgra, w, h, pitch);
  const std::vector<uint8_t> dib = encode_dib_bytes(bgra, w, h, pitch);

  if (!::OpenClipboard(owner)) {
    error = "打开剪贴板失败（被其它程序占用）";
    return false;
  }
  ::EmptyClipboard();
  const bool dib_ok = put_clipboard_block(CF_DIB, dib.data(), dib.size());
  const UINT png_format = ::RegisterClipboardFormatW(L"PNG");
  const bool png_ok =
      png.empty() ? false : put_clipboard_block(png_format, png.data(), png.size());
  ::CloseClipboard();

  if (!dib_ok && !png_ok) {
    error = "写入剪贴板失败";
    return false;
  }
  return true;
}

bool copy_region(HWND owner, const screenshot::Snapshot& snap,
                 const std::vector<gui::annot_math::Shape>& shapes, const RECT& region,
                 std::string& error) {
  int w = 0;
  int h = 0;
  std::vector<uint8_t> buf = region_to_bgra(snap, shapes, region, w, h);
  if (buf.empty()) {
    error = "选区为空，无法复制";
    return false;
  }
  return copy_bgra(owner, buf.data(), w, h, w * 4, error);
}

std::wstring ask_save_path(HWND owner, const std::wstring& suggested, Format format) {
  IFileSaveDialog* dialog = nullptr;
  if (FAILED(::CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog))) ||
      dialog == nullptr) {
    return std::wstring();
  }

  COMDLG_FILTERSPEC specs[3] = {{L"PNG 图片", L"*.png"}, {L"JPG 图片", L"*.jpg"},
                                {L"BMP 图片", L"*.bmp"}};
  const int index = static_cast<int>(format);
  // 只挂当前格式一个过滤器：多格式过滤器会诱导用户改扩展名，而实际上编码器是按
  // 我们传入的格式定的 —— 出现「.jpg 里装着 PNG 数据」这种文件。
  dialog->SetFileTypes(1, &specs[index < 0 || index > 2 ? 0 : index]);
  dialog->SetDefaultExtension(gui::screenshot_naming::extension_of(format).c_str());
  dialog->SetFileName(suggested.c_str());
  dialog->SetOptions(FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_OVERWRITEPROMPT);

  std::wstring result;
  if (SUCCEEDED(dialog->Show(owner))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
        result = path;
        ::CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
}

std::wstring ask_folder(HWND owner, const std::wstring& current) {
  IFileOpenDialog* dialog = nullptr;
  if (FAILED(::CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog))) ||
      dialog == nullptr) {
    return std::wstring();
  }
  DWORD options = 0;
  dialog->GetOptions(&options);
  dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
  dialog->SetTitle(L"选择截图的默认保存目录");

  // 起点：当前目录（存在才设，否则让对话框用自己的默认位置）。
  if (!current.empty() &&
      ::GetFileAttributesW(current.c_str()) != INVALID_FILE_ATTRIBUTES) {
    IShellItem* start = nullptr;
    if (SUCCEEDED(::SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(&start))) &&
        start != nullptr) {
      dialog->SetFolder(start);
      start->Release();
    }
  }

  std::wstring result;
  if (SUCCEEDED(dialog->Show(owner))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dialog->GetResult(&item)) && item != nullptr) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path != nullptr) {
        result = path;
        ::CoTaskMemFree(path);
      }
      item->Release();
    }
  }
  dialog->Release();
  return result;
}

std::wstring pictures_dir() {
  PWSTR path = nullptr;
  if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &path)) && path != nullptr) {
    std::wstring out(path);
    ::CoTaskMemFree(path);
    return out;
  }
  return std::wstring();
}

std::wstring default_path(const std::wstring& dir, int template_index, Format format) {
  SYSTEMTIME st{};
  ::GetLocalTime(&st);
  gui::screenshot_naming::DateTime t;
  t.year = st.wYear;
  t.month = st.wMonth;
  t.day = st.wDay;
  t.hour = st.wHour;
  t.minute = st.wMinute;
  t.second = st.wSecond;
  return gui::screenshot_naming::build_file_name(dir, template_index, t, format);
}

std::wstring unique_path(const std::wstring& path) {
  if (::GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return path;
  std::wstring base = path;
  std::wstring ext;
  const std::size_t dot = path.find_last_of(L'.');
  const std::size_t sep = path.find_last_of(L"\\/");
  if (dot != std::wstring::npos && (sep == std::wstring::npos || dot > sep)) {
    base = path.substr(0, dot);
    ext = path.substr(dot);
  }
  for (int i = 1; i < 1000; ++i) {
    const std::wstring candidate = base + L"_" + std::to_wstring(i) + ext;
    if (::GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
  }
  return path;
}

std::wstring resolve_target(const std::wstring& dir, int template_index, Format format) {
  std::wstring base = dir;
  if (base.empty()) {
    base = pictures_dir();
  }
  return unique_path(default_path(base, template_index, format));
}

}  // namespace screenshot::image_io
