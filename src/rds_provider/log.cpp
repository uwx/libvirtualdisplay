#include "provider.h"

#include <mutex>

namespace vibepollo::rds {
  namespace {
    constexpr LONGLONG kMaxLogBytes = 1024 * 1024;

    std::wstring log_directory() {
      wchar_t program_data[MAX_PATH] {};
      const auto length = GetEnvironmentVariableW(L"ProgramData", program_data, MAX_PATH);
      return length && length < MAX_PATH ? std::wstring {program_data, length} + LR"(\Vibepollo\Logs\rds)" : std::wstring {};
    }

    HANDLE open_log(const std::wstring &path) {
      return CreateFileW(
        path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr
      );
    }
  }  // namespace

  void write_log(const std::wstring_view line) noexcept {
    try {
      static std::mutex mutex;
      static const auto directory = log_directory();
      if (directory.empty()) {
        return;
      }

      SYSTEMTIME now {};
      GetLocalTime(&now);
      const auto text = std::format(
        L"[{:04}-{:02}-{:02} {:02}:{:02}:{:02}.{:03}] {}: {}\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, GetCurrentThreadId(), line
      );
      const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
      std::string bytes(static_cast<std::size_t>(size), '\0');
      WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), bytes.data(), size, nullptr, nullptr);

      std::lock_guard lock {mutex};
      static HANDLE file = INVALID_HANDLE_VALUE;
      const auto path = directory + LR"(\provider.log)";
      if (file == INVALID_HANDLE_VALUE) {
        file = open_log(path);
      }
      LARGE_INTEGER length {};
      if (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &length) && length.QuadPart > kMaxLogBytes) {
        CloseHandle(file);
        (void) MoveFileExW(path.c_str(), (path + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
        file = open_log(path);
      }
      if (file != INVALID_HANDLE_VALUE) {
        DWORD written {};
        (void) WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
      }
    } catch (...) {
    }
  }
}  // namespace vibepollo::rds
