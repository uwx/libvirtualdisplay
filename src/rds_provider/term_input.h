#pragma once

#include "virtual_display/rds/provider_protocol.h"

#include <Windows.h>
#include <swdevice.h>
#include <winioctl.h>
#include <ntddkbd.h>
#include <ntddmou.h>

#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace vibepollo::rds {
  // One keyboard or mouse that terminpt.sys exposes inside a session.
  class TermInputDevice {
  public:
    enum class Kind {
      Keyboard,
      Mouse,
    };

    ~TermInputDevice();
    TermInputDevice(const TermInputDevice &) = delete;
    TermInputDevice &operator=(const TermInputDevice &) = delete;

    // class_handle becomes the caller's. Blocks until the driver stack has started.
    static std::unique_ptr<TermInputDevice> create(ULONG session_id, Kind kind, HANDLE &class_handle);
    bool send(DWORD ioctl, const void *records, DWORD size) const;

  private:
    TermInputDevice() = default;

    HSWDEVICE device_ {};
    HANDLE control_ {INVALID_HANDLE_VALUE};
  };

  // The keyboard and mouse of one session. Destroying it releases whatever is held down.
  class SessionInput {
  public:
    // Returns null when Windows refuses either device.
    static std::shared_ptr<SessionInput> create(ULONG session_id);
    ~SessionInput();

    // Class-device handles for TermService, which owns them once taken.
    std::pair<HANDLE, HANDLE> take_class_handles();
    void key(const virtual_display::rds::KeyMessage &message);
    void mouse(const virtual_display::rds::MouseMessage &message);

  private:
    SessionInput() = default;

    std::unique_ptr<TermInputDevice> keyboard_;
    std::unique_ptr<TermInputDevice> mouse_;
    HANDLE keyboard_class_ {};
    HANDLE mouse_class_ {};
    std::mutex held_mutex_;
    std::set<std::pair<USHORT, USHORT>> held_keys_; // make code, E0/E1 prefix
    USHORT held_buttons_ {}; // MOUSE_*_BUTTON_DOWN bits
  };
}  // namespace vibepollo::rds
