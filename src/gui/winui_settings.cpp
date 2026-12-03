#include "gui/winui_settings.h"

#include <atomic>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <objbase.h>
#include <sddl.h>

namespace gui::winui_settings {
namespace {
std::atomic<bool> active{false};
std::atomic<Request*> pending{nullptr};

// All pipe waits run on the worker, and stop when the child exits.
bool transfer(HANDLE pipe, HANDLE child, bool read, void* buffer, DWORD size, DWORD& done) {
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ov.hEvent) return false;
  BOOL ok = read ? ReadFile(pipe, buffer, size, &done, &ov)
                 : WriteFile(pipe, buffer, size, &done, &ov);
  if (!ok && GetLastError() == ERROR_IO_PENDING) {
    HANDLE handles[] = {ov.hEvent, child};
    if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0)
      ok = GetOverlappedResult(pipe, &ov, &done, FALSE);
    else {
      CancelIoEx(pipe, &ov);
      GetOverlappedResult(pipe, &ov, &done, TRUE);
    }
  }
  CloseHandle(ov.hEvent);
  return ok != FALSE;
}

void serve(HANDLE pipe, HANDLE child, HWND hwnd) {
  OVERLAPPED ov{};
  ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  bool connected = false;
  if (ov.hEvent) {
    if (ConnectNamedPipe(pipe, &ov)) connected = true;
    else if (GetLastError() == ERROR_PIPE_CONNECTED) connected = true;
    else if (GetLastError() == ERROR_IO_PENDING) {
      HANDLE handles[] = {ov.hEvent, child};
      if (WaitForMultipleObjects(2, handles, FALSE, 15000) == WAIT_OBJECT_0) {
        DWORD ignored = 0;
        connected = GetOverlappedResult(pipe, &ov, &ignored, FALSE) != FALSE;
      } else {
        CancelIoEx(pipe, &ov);
        DWORD ignored = 0;
        GetOverlappedResult(pipe, &ov, &ignored, TRUE);
      }
    }
    CloseHandle(ov.hEvent);
  }
  if (connected) {
    ULONG client_pid = 0;
    connected = GetNamedPipeClientProcessId(pipe, &client_pid) && client_pid == GetProcessId(child);
  }
  if (!connected) PostMessageW(hwnd, kRequestMessage, 0, 0);
  bool served = false;
  std::string line;
  while (connected) {
    char c = 0;
    DWORD n = 0;
    if (!transfer(pipe, child, true, &c, 1, n) || n != 1) break;
    if (c != '\n') {
      if (line.size() >= 8192) break;
      line += c;
      continue;
    }
    Request request{std::move(line), {}};
    line.clear();
    pending.store(&request);
    SendMessageW(hwnd, kRequestMessage, 0, reinterpret_cast<LPARAM>(&request));
    pending.store(nullptr);
    if (request.output.empty()) break;
    served = true;
    request.output += '\n';
    if (!transfer(pipe, child, false, request.output.data(),
                  static_cast<DWORD>(request.output.size()), n) || n != request.output.size()) break;
  }
  if (connected && !served) PostMessageW(hwnd, kRequestMessage, 0, 0);
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
  CloseHandle(child);
  active.store(false);
}
}  // namespace

bool is_request(LPARAM param) {
  return param != 0 && pending.load() == reinterpret_cast<Request*>(param);
}

bool launch(HWND hwnd) {
  bool expected = false;
  if (!hwnd || !active.compare_exchange_strong(expected, true)) return false;
  wchar_t path[32768];
  DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
  if (!length || length >= std::size(path)) { active.store(false); return false; }
  std::wstring executable(path, length);
  const auto slash = executable.find_last_of(L"\\/");
  if (slash == std::wstring::npos) { active.store(false); return false; }
  executable.resize(slash + 1);
  executable += L"DormouseSettings.exe";
  GUID guid{};
  wchar_t token[40];
  if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, token, 40)) {
    active.store(false); return false;
  }
  const std::wstring name = std::wstring(L"\\\\.\\pipe\\DormouseSettings-") + token;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"D:P(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) {
    active.store(false); return false;
  }
  SECURITY_ATTRIBUTES sa{sizeof(sa), descriptor, FALSE};
  HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
      FILE_FLAG_FIRST_PIPE_INSTANCE, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
      1, 8192, 8192, 0, &sa);
  LocalFree(descriptor);
  if (pipe == INVALID_HANDLE_VALUE) { active.store(false); return false; }
  std::wstring command = L"\"" + executable + L"\" --pipe=" + name;
  std::vector<wchar_t> args(command.begin(), command.end());
  args.push_back(L'\0');
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(executable.c_str(), args.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, nullptr, &startup, &process)) {
    CloseHandle(pipe); active.store(false); return false;
  }
  CloseHandle(process.hThread);
  try {
    std::thread(serve, pipe, process.hProcess, hwnd).detach();
  } catch (...) {
    CloseHandle(pipe); CloseHandle(process.hProcess); active.store(false); return false;
  }
  return true;
}
}  // namespace gui::winui_settings
