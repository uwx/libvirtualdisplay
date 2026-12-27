#include "virtual_display/rds/provider_protocol.h"

namespace virtual_display::rds {
  void FrameDecoder::feed(const std::span<const std::byte> bytes) {
    if (!malformed_) {
      buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
    }
  }

  std::optional<Message> FrameDecoder::next() {
    if (malformed_ || buffer_.size() < sizeof(FrameHeader)) {
      return std::nullopt;
    }
    FrameHeader header {};
    std::memcpy(&header, buffer_.data(), sizeof(header));
    const auto expected = payload_size(header.type);
    if (!expected || *expected != header.payload_size || header.reserved != 0) {
      malformed_ = true;
      buffer_.clear();
      return std::nullopt;
    }
    const auto frame_size = sizeof(header) + header.payload_size;
    if (buffer_.size() < frame_size) {
      return std::nullopt;
    }
    const auto payload = buffer_.begin() + static_cast<std::ptrdiff_t>(sizeof(header));
    const auto end = buffer_.begin() + static_cast<std::ptrdiff_t>(frame_size);
    Message message {static_cast<MessageType>(header.type), {payload, end}};
    buffer_.erase(buffer_.begin(), end);
    return message;
  }
}  // namespace virtual_display::rds
