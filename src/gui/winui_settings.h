#pragma once

#include <windows.h>
#include <string>

namespace gui::winui_settings {
// Called on the UI thread. False means the caller should show legacy settings.
bool launch(HWND hwnd);
struct Request { std::string input; std::string output; };
// Only accept the currently pending in-process request pointer.
bool is_request(LPARAM param);
constexpr UINT kRequestMessage = WM_APP + 13;
}  // namespace gui::winui_settings
