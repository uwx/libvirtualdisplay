#pragma once

#include "virtual_display/driver/control_protocol.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

// Contract between the Vibepollo host (LocalSystem) and VibepolloRdsProvider.dll, which
// TermService loads. One pipe connection is one remote-session connection: closing it
// disconnects the session.
namespace virtual_display::rds {
  inline constexpr std::uint32_t kProviderProtocolVersion = 2;
  inline constexpr wchar_t kPipeName[] = LR"(\\.\pipe\Vibepollo.RdsProvider)";
  // LocalSystem and NT SERVICE\TermService. TermService needs access to its own pipe to
  // create further instances.
  inline constexpr wchar_t kPipeSecurityDescriptor[] =
    L"D:P(A;;GA;;;SY)(A;;GA;;;S-1-5-80-446051430-1559341753-4161941529-1950928533-810483104)";
  inline constexpr wchar_t kListenerName[] = L"Vibepollo";

  // termsrv treats exactly two protocol CLSIDs as RDP: Microsoft's rdpcorets and this one,
  // which Windows itself leaves unregistered. Client editions refuse a listener under any
  // other CLSID, and only RDP connections may reconnect to a user's existing session.
  inline constexpr driver::Guid kProviderClsid {
    0xe99fa5e4,
    0xa1c9,
    0x4495,
    {0x8b, 0xf0, 0xd0, 0x97, 0x2d, 0x58, 0xe8, 0x41}
  };

  enum class MessageType : std::uint16_t {
    // host -> provider
    Hello = 0x01,
    Key = 0x02,
    Mouse = 0x03,
    Bye = 0x04,
    OpenDevice = 0x05, // u32 request number; answered by Device
    // provider -> host
    HelloAck = 0x81, // u32 protocol version
    Session = 0x82, // u32 session id; repeats when Windows moves the connection
    Input = 0x83, // u32 1 when the session's keyboard and mouse exist
    Logon = 0x84, // u32 session id
    Disconnect = 0x85, // u32 reason
    Closed = 0x86,
    Error = 0x87,
    Device = 0x88,
  };

  enum class ErrorStage : std::uint32_t {
    OnConnected = 1,
    OnReady = 2,
    SetErrorInfo = 3,
  };

  struct FrameHeader {
    std::uint32_t payload_size {};
    std::uint16_t type {};
    std::uint16_t reserved {};
  };

  struct HelloMessage {
    std::uint32_t version {kProviderProtocolVersion};
    std::uint32_t width {};
    std::uint32_t height {};
    std::uint32_t refresh_millihz {};
    std::uint32_t address_family {}; // AF_INET or AF_INET6
    char16_t client_name[32] {};
    char16_t client_address[64] {};
  };

  // Hardware keyboard record; flags are KEYBOARD_INPUT_DATA's KEY_BREAK / KEY_E0 / KEY_E1.
  struct KeyMessage {
    std::uint16_t make_code {};
    std::uint16_t flags {};
  };

  // Hardware mouse record with MOUSE_INPUT_DATA's flags and button flags.
  struct MouseMessage {
    std::uint16_t flags {};
    std::uint16_t button_flags {};
    std::int16_t button_data {};
    std::uint16_t reserved {};
    std::int32_t x {};
    std::int32_t y {};
  };

  struct ErrorMessage {
    std::uint32_t stage {};
    std::uint32_t code {};
  };

  // The display device of the connection's session. Windows only lets processes of that session
  // and of session 0 open it, and the host runs in the console's session, so TermService opens
  // it. The handle is in TermService's table and stays valid until the host's next request or
  // the end of the connection: duplicate it, never close it there.
  struct DeviceMessage {
    std::uint32_t request {};
    std::uint32_t session_id {};
    std::uint32_t error {}; // Win32; ERROR_FILE_NOT_FOUND while the device is still starting
    std::uint32_t reserved {};
    std::uint64_t handle {};
  };

  static_assert(sizeof(DeviceMessage) == 24);
  static_assert(sizeof(FrameHeader) == 8);
  static_assert(sizeof(HelloMessage) == 212);
  static_assert(sizeof(KeyMessage) == 4);
  static_assert(sizeof(MouseMessage) == 16);
  static_assert(sizeof(ErrorMessage) == 8);
  inline constexpr std::size_t kMaxPayloadBytes = 1024;
  static_assert(sizeof(HelloMessage) <= kMaxPayloadBytes);

  // Exact payload size of a known message, or nullopt.
  constexpr std::optional<std::uint32_t> payload_size(const std::uint16_t type) {
    switch (static_cast<MessageType>(type)) {
      case MessageType::Hello:
        return static_cast<std::uint32_t>(sizeof(HelloMessage));
      case MessageType::Key:
        return static_cast<std::uint32_t>(sizeof(KeyMessage));
      case MessageType::Mouse:
        return static_cast<std::uint32_t>(sizeof(MouseMessage));
      case MessageType::HelloAck:
      case MessageType::Session:
      case MessageType::Input:
      case MessageType::Logon:
      case MessageType::Disconnect:
      case MessageType::OpenDevice:
        return static_cast<std::uint32_t>(sizeof(std::uint32_t));
      case MessageType::Device:
        return static_cast<std::uint32_t>(sizeof(DeviceMessage));
      case MessageType::Error:
        return static_cast<std::uint32_t>(sizeof(ErrorMessage));
      case MessageType::Bye:
      case MessageType::Closed:
        return 0u;
    }
    return std::nullopt;
  }

  struct Message {
    MessageType type {};
    std::vector<std::byte> payload {};

    // The decoder has already checked the payload size for the message type.
    template<class T>
    [[nodiscard]] T as() const {
      static_assert(std::is_trivially_copyable_v<T>);
      T value {};
      if (payload.size() == sizeof(T)) {
        std::memcpy(&value, payload.data(), sizeof(T));
      }
      return value;
    }
  };

  template<class T>
  std::array<std::byte, sizeof(FrameHeader) + sizeof(T)> encode(const MessageType type, const T &payload) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::array<std::byte, sizeof(FrameHeader) + sizeof(T)> frame {};
    const FrameHeader header {static_cast<std::uint32_t>(sizeof(T)), static_cast<std::uint16_t>(type), 0};
    std::memcpy(frame.data(), &header, sizeof(header));
    std::memcpy(frame.data() + sizeof(header), &payload, sizeof(payload));
    return frame;
  }

  inline std::array<std::byte, sizeof(FrameHeader)> encode(const MessageType type) {
    std::array<std::byte, sizeof(FrameHeader)> frame {};
    const FrameHeader header {0, static_cast<std::uint16_t>(type), 0};
    std::memcpy(frame.data(), &header, sizeof(header));
    return frame;
  }

  // Reassembles frames from an arbitrary byte stream. An unknown type, a wrong payload
  // size or a nonzero reserved field makes the stream permanently malformed.
  class FrameDecoder {
  public:
    void feed(std::span<const std::byte> bytes);
    std::optional<Message> next();

    [[nodiscard]] bool malformed() const {
      return malformed_;
    }

  private:
    std::vector<std::byte> buffer_ {};
    bool malformed_ {};
  };

  // Copies text into a fixed, always terminated UTF-16 field, truncating it.
  template<std::size_t N>
  void copy_text(char16_t (&field)[N], const std::u16string_view text) {
    const auto count = text.size() < N - 1 ? text.size() : N - 1;
    for (std::size_t i = 0; i < N; ++i) {
      field[i] = i < count ? text[i] : u'\0';
    }
  }
}  // namespace virtual_display::rds
