#include "virtual_display/rds/pipe_stream.h"

#ifdef _WIN32

#include <algorithm>

namespace virtual_display::rds {
  namespace {
    DWORD term_service_process_id() {
      DWORD process_id {};
      const auto manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!manager) {
        return 0;
      }
      if (const auto service = OpenServiceW(manager, L"TermService", SERVICE_QUERY_STATUS)) {
        SERVICE_STATUS_PROCESS status {};
        DWORD needed {};
        if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE *>(&status), sizeof(status), &needed)) {
          process_id = status.dwProcessId;
        }
        CloseServiceHandle(service);
      }
      CloseServiceHandle(manager);
      return process_id;
    }
  }  // namespace

  PipeStream::PipeStream(const HANDLE pipe):
      pipe_ {pipe},
      closed_event_ {CreateEventW(nullptr, TRUE, FALSE, nullptr)},
      read_event_ {CreateEventW(nullptr, TRUE, FALSE, nullptr)},
      write_event_ {CreateEventW(nullptr, TRUE, FALSE, nullptr)} {
  }

  PipeStream::~PipeStream() {
    for (const auto handle : {pipe_, closed_event_, read_event_, write_event_}) {
      if (handle && handle != INVALID_HANDLE_VALUE) {
        CloseHandle(handle);
      }
    }
  }

  void PipeStream::close() {
    if (closed_event_) {
      SetEvent(closed_event_);
    }
  }

  HANDLE PipeStream::duplicate_from_server(const std::uint64_t handle, DWORD &native_error) const {
    ULONG process_id {};
    HANDLE copy {};
    if (GetNamedPipeServerProcessId(pipe_, &process_id)) {
      if (const auto process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, process_id)) {
        const auto source = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handle));
        const bool copied = DuplicateHandle(process, source, GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
        native_error = copied ? ERROR_SUCCESS : GetLastError();
        CloseHandle(process);
        return copied ? copy : nullptr;
      }
    }
    native_error = GetLastError();
    return nullptr;
  }

  PipeStream::IoStatus PipeStream::transfer(
    const bool write,
    void *buffer,
    const DWORD size,
    const DWORD timeout_ms,
    DWORD &transferred
  ) {
    transferred = 0;
    OVERLAPPED overlapped {};
    overlapped.hEvent = write ? write_event_ : read_event_;
    if (!overlapped.hEvent || !closed_event_ || WaitForSingleObject(closed_event_, 0) == WAIT_OBJECT_0) {
      return IoStatus::Closed;
    }
    const BOOL started = write ?
      WriteFile(pipe_, buffer, size, nullptr, &overlapped) :
      ReadFile(pipe_, buffer, size, nullptr, &overlapped);
    if (!started && GetLastError() != ERROR_IO_PENDING) {
      return IoStatus::Closed;
    }
    const HANDLE events[] {overlapped.hEvent, closed_event_};
    const auto wait = WaitForMultipleObjects(2, events, FALSE, timeout_ms);
    if (wait != WAIT_OBJECT_0) {
      (void) CancelIoEx(pipe_, &overlapped);
    }
    // The buffer and OVERLAPPED belong to the kernel until the operation has finished,
    // cancelled or not. A cancel can lose the race and still deliver bytes.
    if (!GetOverlappedResult(pipe_, &overlapped, &transferred, TRUE)) {
      return wait == WAIT_TIMEOUT && GetLastError() == ERROR_OPERATION_ABORTED ? IoStatus::TimedOut : IoStatus::Closed;
    }
    return IoStatus::Done;
  }

  PipeStream::ReadStatus PipeStream::read(Message &message, const DWORD timeout_ms) {
    const auto deadline = GetTickCount64() + timeout_ms;
    for (;;) {
      if (auto next = decoder_.next()) {
        message = std::move(*next);
        return ReadStatus::Message;
      }
      if (decoder_.malformed()) {
        close();
        return ReadStatus::Malformed;
      }
      DWORD remaining = timeout_ms;
      if (timeout_ms != INFINITE) {
        const auto now = GetTickCount64();
        if (now >= deadline) {
          return ReadStatus::TimedOut;
        }
        remaining = static_cast<DWORD>(deadline - now);
      }
      std::byte buffer[1024];
      DWORD transferred {};
      switch (transfer(false, buffer, sizeof(buffer), remaining, transferred)) {
        case IoStatus::Done:
          decoder_.feed({buffer, transferred});
          break;
        case IoStatus::TimedOut:
          return ReadStatus::TimedOut;
        case IoStatus::Closed:
          return ReadStatus::Closed;
      }
    }
  }

  bool PipeStream::write(const std::span<const std::byte> frame, const DWORD timeout_ms) {
    std::lock_guard lock {write_mutex_};
    DWORD transferred {};
    if (transfer(true, const_cast<std::byte *>(frame.data()), static_cast<DWORD>(frame.size()), timeout_ms, transferred) !=
          IoStatus::Done ||
        transferred != frame.size()) {
      close();
      return false;
    }
    return true;
  }

  std::unique_ptr<PipeStream> connect_provider(const DWORD timeout_ms, DWORD &native_error) {
    const auto deadline = GetTickCount64() + timeout_ms;
    for (;;) {
      const auto pipe = CreateFileW(
        kPipeName,
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr
      );
      if (pipe != INVALID_HANDLE_VALUE) {
        auto stream = std::make_unique<PipeStream>(pipe);
        ULONG server_process_id {};
        const auto expected = term_service_process_id();
        if (!GetNamedPipeServerProcessId(pipe, &server_process_id) || !expected || server_process_id != expected) {
          native_error = ERROR_ACCESS_DENIED;
          return {};
        }
        native_error = ERROR_SUCCESS;
        return stream;
      }
      native_error = GetLastError();
      const auto now = GetTickCount64();
      if (native_error != ERROR_PIPE_BUSY || now >= deadline) {
        return {};
      }
      (void) WaitNamedPipeW(kPipeName, static_cast<DWORD>((std::min<ULONGLONG>)(deadline - now, 500)));
    }
  }
}  // namespace virtual_display::rds

#endif
