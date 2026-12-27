#ifdef _WIN32
#include <gtest/gtest.h>
#include "../../../src/driver/windows_control_io.h"

#include <Windows.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

namespace {
  // Exercise the same overlapped lifetime handling using a real pipe read,
  // which can be held pending without installing a test driver.
  BOOL WINAPI issue_pipe_read(HANDLE handle, DWORD, void *, DWORD, void *output, DWORD size,
                              DWORD *returned, OVERLAPPED *overlapped) {
    return ReadFile(handle, output, size, returned, overlapped);
  }

  BOOL WINAPI issue_uncancellable_pipe_read(HANDLE, DWORD, void *input, DWORD, void *output, DWORD size,
                                            DWORD *returned, OVERLAPPED *overlapped) {
    // The operation belongs to another real handle, so cancellation on the
    // transport handle cannot complete it. The peer completes it later.
    return ReadFile(*static_cast<HANDLE *>(input), output, size, returned, overlapped);
  }

  class PipePair {
  public:
    PipePair() {
      static std::atomic<unsigned> next {};
      const auto name = LR"(\\.\pipe\Vibepollo.ControlIo.Test.)" +
                        std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++next);
      server = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                PIPE_TYPE_BYTE, 1, 4096, 4096, 0, nullptr);
      client = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
    }
    ~PipePair() {
      if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
      if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    }
    HANDLE server {INVALID_HANDLE_VALUE};
    HANDLE client {INVALID_HANDLE_VALUE};
  };
}

TEST(WindowsControlIo, CopiesTheCompletedDeviceReply) {
  PipePair pipe;
  ASSERT_NE(pipe.server, INVALID_HANDLE_VALUE);
  ASSERT_NE(pipe.client, INVALID_HANDLE_VALUE);
  std::thread responder {[&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const std::uint32_t reply = 42;
    DWORD bytes {};
    OVERLAPPED operation {};
    operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!WriteFile(pipe.server, &reply, sizeof(reply), &bytes, &operation) && GetLastError() == ERROR_IO_PENDING) {
      (void) GetOverlappedResult(pipe.server, &operation, &bytes, TRUE);
    }
    CloseHandle(operation.hEvent);
  }};
  std::uint32_t reply = 0;
  std::size_t returned = 0;
  std::uint32_t error = 0;
  const bool ok = virtual_display::driver::detail::control_ioctl(
    pipe.client, 0, nullptr, 0, &reply, sizeof(reply), returned, error, 1000, issue_pipe_read);
  responder.join();
  EXPECT_TRUE(ok);
  EXPECT_EQ(error, ERROR_SUCCESS);
  EXPECT_EQ(returned, sizeof(reply));
  EXPECT_EQ(reply, 42u);
}

TEST(WindowsControlIo, LateCompletionAfterFailedCancellationCannotChangeCallerOutput) {
  PipePair transport;
  PipePair actual;
  ASSERT_NE(transport.client, INVALID_HANDLE_VALUE);
  ASSERT_NE(actual.client, INVALID_HANDLE_VALUE);
  ASSERT_NE(actual.server, INVALID_HANDLE_VALUE);
  HANDLE input = actual.client;
  std::uint32_t reply = 0xDEADBEEF;
  std::size_t returned = 99;
  std::uint32_t error = 0;
  EXPECT_FALSE(virtual_display::driver::detail::control_ioctl(
    transport.client, 0, &input, sizeof(input), &reply, sizeof(reply), returned, error, 20, issue_uncancellable_pipe_read));
  ASSERT_EQ(error, ERROR_TIMEOUT);
  EXPECT_EQ(returned, 0u);

  const std::uint32_t late_reply = 42;
  DWORD written {};
  OVERLAPPED write {};
  write.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ASSERT_NE(write.hEvent, nullptr);
  const bool sent = WriteFile(actual.server, &late_reply, sizeof(late_reply), &written, &write) ||
                    (GetLastError() == ERROR_IO_PENDING &&
                     GetOverlappedResult(actual.server, &write, &written, TRUE));
  EXPECT_TRUE(sent);
  EXPECT_TRUE(FlushFileBuffers(actual.server));
  CloseHandle(write.hEvent);
  EXPECT_EQ(reply, 0xDEADBEEFu);
}

TEST(WindowsControlIo, TimeoutCancelsWithoutWritingCallerBuffers) {
  PipePair pipe;
  ASSERT_NE(pipe.server, INVALID_HANDLE_VALUE);
  ASSERT_NE(pipe.client, INVALID_HANDLE_VALUE);
  std::uint32_t reply = 0xDEADBEEF;
  std::size_t returned = 99;
  std::uint32_t error = 0;
  const auto start = std::chrono::steady_clock::now();
  const bool ok = virtual_display::driver::detail::control_ioctl(
    pipe.client, 0, nullptr, 0, &reply, sizeof(reply), returned, error, 20, issue_pipe_read);
  EXPECT_FALSE(ok);
  EXPECT_EQ(error, ERROR_TIMEOUT);
  EXPECT_EQ(returned, 0u);
  EXPECT_EQ(reply, 0xDEADBEEFu);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
  CloseHandle(pipe.server);
  pipe.server = INVALID_HANDLE_VALUE;
  EXPECT_EQ(reply, 0xDEADBEEFu);
}
#endif
