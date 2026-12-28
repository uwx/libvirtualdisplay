#pragma once

#include "virtual_display/rds/provider_protocol.h"

#ifdef _WIN32

#include <Windows.h>

#include <memory>
#include <mutex>

namespace virtual_display::rds {
  // One end of a provider pipe connection. The handle must be overlapped so that one
  // thread can block in read() while others write.
  class PipeStream {
  public:
    enum class ReadStatus {
      Message,
      TimedOut,
      Closed,
      Malformed,
    };

    explicit PipeStream(HANDLE pipe);
    ~PipeStream();
    PipeStream(const PipeStream &) = delete;
    PipeStream &operator=(const PipeStream &) = delete;

    // Single reader. A timeout keeps any partial frame for the next call.
    ReadStatus read(Message &message, DWORD timeout_ms);
    // Any thread; frames are never interleaved. A frame that cannot be written in full
    // closes the stream.
    bool write(std::span<const std::byte> frame, DWORD timeout_ms = 2000);
    // Unblocks every pending call. The peer sees the end when the last owner lets go.
    void close();
    // Client end only: copies a handle out of the server's process, or returns null.
    HANDLE duplicate_from_server(std::uint64_t handle, DWORD &native_error) const;

  private:
    enum class IoStatus {
      Done,
      TimedOut,
      Closed,
    };
    IoStatus transfer(bool write, void *buffer, DWORD size, DWORD timeout_ms, DWORD &transferred);

    HANDLE pipe_ {INVALID_HANDLE_VALUE};
    HANDLE closed_event_ {};
    HANDLE read_event_ {};
    HANDLE write_event_ {};
    std::mutex write_mutex_ {};
    FrameDecoder decoder_ {};
  };

  // Connects to the provider and proves the server is TermService: passwords typed at the
  // logon screen cross this pipe. Returns null with a Win32 error on failure;
  // ERROR_FILE_NOT_FOUND means the listener is not running.
  std::unique_ptr<PipeStream> connect_provider(DWORD timeout_ms, DWORD &native_error);
}  // namespace virtual_display::rds

#endif
