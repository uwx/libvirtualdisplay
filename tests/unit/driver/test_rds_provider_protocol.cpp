#include <gtest/gtest.h>

#include "virtual_display/rds/provider_protocol.h"

#ifdef _WIN32
  #include "virtual_display/rds/pipe_stream.h"

  #include <string>
  #include <thread>
#endif

namespace rds = virtual_display::rds;

namespace {
  std::vector<std::byte> raw_frame(const std::uint32_t size, const std::uint16_t type, const std::uint16_t reserved = 0) {
    const rds::FrameHeader header {size, type, reserved};
    std::vector<std::byte> bytes(sizeof(header) + size);
    std::memcpy(bytes.data(), &header, sizeof(header));
    return bytes;
  }
}  // namespace

TEST(RdsProviderProtocol, ReassemblesFramesSplitAtEveryByte) {
  rds::FrameDecoder decoder;
  const auto key = rds::encode(rds::MessageType::Key, rds::KeyMessage {0x1D, 2});
  const auto session = rds::encode(rds::MessageType::Session, std::uint32_t {7});
  std::vector<std::byte> stream {key.begin(), key.end()};
  stream.insert(stream.end(), session.begin(), session.end());

  std::vector<rds::Message> messages;
  for (const auto byte : stream) {
    decoder.feed({&byte, 1});
    while (auto message = decoder.next()) {
      messages.push_back(std::move(*message));
    }
  }
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_EQ(messages[0].type, rds::MessageType::Key);
  EXPECT_EQ(messages[0].as<rds::KeyMessage>().make_code, 0x1D);
  EXPECT_EQ(messages[0].as<rds::KeyMessage>().flags, 2);
  EXPECT_EQ(messages[1].type, rds::MessageType::Session);
  EXPECT_EQ(messages[1].as<std::uint32_t>(), 7u);
}

TEST(RdsProviderProtocol, RejectsUnknownTypeWrongSizeAndReservedBits) {
  for (const auto &bytes : {
         raw_frame(0, 0x7F),
         raw_frame(0xFFFF, static_cast<std::uint16_t>(rds::MessageType::Hello)),
         raw_frame(2, static_cast<std::uint16_t>(rds::MessageType::Key)),
         raw_frame(0, static_cast<std::uint16_t>(rds::MessageType::Bye), 1),
       }) {
    rds::FrameDecoder decoder;
    decoder.feed(bytes);
    EXPECT_FALSE(decoder.next());
    EXPECT_TRUE(decoder.malformed());
    // A malformed stream never resynchronizes on later valid frames.
    decoder.feed(rds::encode(rds::MessageType::Bye));
    EXPECT_FALSE(decoder.next());
  }
}

TEST(RdsProviderProtocol, TextFieldsAreTruncatedAndTerminated) {
  rds::HelloMessage hello {};
  rds::copy_text(hello.client_name, std::u16string(100, u'x'));
  EXPECT_EQ(hello.client_name[30], u'x');
  EXPECT_EQ(hello.client_name[31], u'\0');
}

#ifdef _WIN32
namespace {
  class PipePair {
  public:
    PipePair() {
      static int next = 0;
      const auto name = LR"(\\.\pipe\Vibepollo.RdsProvider.Test.)" + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(++next);
      server = CreateNamedPipeW(
        name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr
      );
      client = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    }

    HANDLE server {};
    HANDLE client {};
  };
}  // namespace

TEST(RdsPipeStream, CarriesFramesTimesOutAndSeesThePeerLeave) {
  PipePair pipes;
  ASSERT_NE(pipes.server, INVALID_HANDLE_VALUE);
  ASSERT_NE(pipes.client, INVALID_HANDLE_VALUE);
  rds::PipeStream server {pipes.server};
  auto client = std::make_unique<rds::PipeStream>(pipes.client);

  rds::Message message;
  EXPECT_EQ(server.read(message, 20), rds::PipeStream::ReadStatus::TimedOut);
  ASSERT_TRUE(client->write(rds::encode(rds::MessageType::Session, std::uint32_t {3})));
  // The last frame is still delivered after its sender is gone.
  client.reset();
  ASSERT_EQ(server.read(message, 1000), rds::PipeStream::ReadStatus::Message);
  EXPECT_EQ(message.as<std::uint32_t>(), 3u);
  EXPECT_EQ(server.read(message, 1000), rds::PipeStream::ReadStatus::Closed);
}

TEST(RdsPipeStream, ClientCopiesAHandleTheServerStillOwns) {
  PipePair pipes;
  ASSERT_NE(pipes.client, INVALID_HANDLE_VALUE);
  rds::PipeStream server {pipes.server};
  rds::PipeStream client {pipes.client};
  const auto original = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  ASSERT_NE(original, nullptr);

  DWORD error = 0;
  const auto copy = client.duplicate_from_server(reinterpret_cast<std::uintptr_t>(original), error);
  ASSERT_NE(copy, nullptr);
  EXPECT_NE(copy, original);
  CloseHandle(copy);
  EXPECT_TRUE(SetEvent(original));
  CloseHandle(original);

  EXPECT_EQ(client.duplicate_from_server(0, error), nullptr);
  EXPECT_NE(error, static_cast<DWORD>(ERROR_SUCCESS));
}

TEST(RdsPipeStream, CloseUnblocksAReaderAndMalformedInputEndsTheStream) {
  PipePair pipes;
  ASSERT_NE(pipes.client, INVALID_HANDLE_VALUE);
  rds::PipeStream server {pipes.server};
  rds::PipeStream client {pipes.client};

  auto status = rds::PipeStream::ReadStatus::Message;
  std::thread reader {[&]() {
    rds::Message message;
    status = client.read(message, INFINITE);
  }};
  client.close();
  reader.join();
  EXPECT_EQ(status, rds::PipeStream::ReadStatus::Closed);

  PipePair other;
  rds::PipeStream receiver {other.server};
  rds::PipeStream sender {other.client};
  ASSERT_TRUE(sender.write(raw_frame(0, 0x7F)));
  rds::Message message;
  EXPECT_EQ(receiver.read(message, 1000), rds::PipeStream::ReadStatus::Malformed);
  EXPECT_FALSE(receiver.write(rds::encode(rds::MessageType::Bye)));
}
#endif
