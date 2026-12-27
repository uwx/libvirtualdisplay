#pragma once

#ifdef _WIN32
#include <Windows.h>
#include <cstddef>
#include <cstdint>

namespace virtual_display::driver::detail {
  // The timeout is supplied separately so callers can exercise the real pending-I/O path.
  bool control_ioctl(HANDLE handle, std::uint32_t code, const void *input, std::size_t input_size,
                     void *output, std::size_t output_size, std::size_t &bytes_returned,
                     std::uint32_t &native_error, DWORD timeout_ms,
                     decltype(&DeviceIoControl) issue = &DeviceIoControl);
}
#endif
