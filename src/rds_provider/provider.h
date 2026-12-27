#pragma once

#include <Windows.h>
#include <wtsprotocol.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

// This DLL runs inside TermService's svchost. A crash there drops every remote session on
// the machine, so no exception may leave a COM method, no lock may be held while calling
// back into TermService, and callbacks are made from MTA threads only. Nothing here may
// call the WTS client APIs from a TermService callback: that recurses into the service.
namespace vibepollo::rds {
  using Microsoft::WRL::ComPtr;

  template<class... Interfaces>
  using ComObject = Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    Interfaces...,
    Microsoft::WRL::FtmBase>;

  // %ProgramData%\Vibepollo\Logs\rds\provider.log. Never pass key data to this.
  void write_log(std::wstring_view line) noexcept;

  template<class... Args>
  void log(const std::wformat_string<Args...> format, Args &&...args) noexcept {
    try {
      write_log(std::format(format, std::forward<Args>(args)...));
    } catch (...) {
    }
  }

  constexpr std::uint32_t hex(const HRESULT hr) {
    return static_cast<std::uint32_t>(hr);
  }

  // Runs a COM method body, turning any exception into E_UNEXPECTED.
  template<class Body>
  HRESULT guarded(const wchar_t *name, Body &&body) noexcept {
    HRESULT hr = E_UNEXPECTED;
    try {
      hr = body();
    } catch (...) {
      log(L"{} threw", name);
      return E_UNEXPECTED;
    }
    log(L"{} -> 0x{:08X}", name, hex(hr));
    return hr;
  }

  // The same for methods TermService polls continuously, which are not logged.
  template<class Body>
  HRESULT guarded_quiet(const wchar_t *name, Body &&body) noexcept {
    try {
      return body();
    } catch (...) {
      log(L"{} threw", name);
      return E_UNEXPECTED;
    }
  }

  inline std::wstring_view text_or_empty(const wchar_t *text) {
    return text ? std::wstring_view {text} : std::wstring_view {};
  }

  // Truncating copy. The CRT's *_s functions terminate the process on a short buffer.
  inline void copy_text(wchar_t *field, const std::size_t capacity, const std::wstring_view text) {
    if (capacity == 0) {
      return;
    }
    const auto count = text.size() < capacity - 1 ? text.size() : capacity - 1;
    for (std::size_t i = 0; i < capacity; ++i) {
      field[i] = i < count ? text[i] : L'\0';
    }
  }

  template<std::size_t N>
  void copy_text(wchar_t (&field)[N], const std::wstring_view text) {
    copy_text(field, N, text);
  }

  ComPtr<IWRdsProtocolManager> make_manager();
  ComPtr<IWRdsProtocolListener> make_listener();
}  // namespace vibepollo::rds
