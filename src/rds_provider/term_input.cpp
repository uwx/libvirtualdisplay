// Session keyboard and mouse the way Microsoft's own RDP stack makes them: software devices
// TS_INPT\TS_KBD and TS_INPT\TS_MOU carrying the session ID, bound by the inbox
// termkbd.inf / termmou.inf to terminpt.sys, then driven through \\.\TermInptCDO, which only
// TermService may open. This reaches the logon screen, UAC and the lock screen.
//
// None of this is documented by Microsoft, so every step is checked.
// Based on FastRDP's terminput.rs (MIT, see THIRD_PARTY_NOTICES.md).
#include "provider.h"
#include "term_input.h"

#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>

#include <atomic>
#include <cwchar>
#include <vector>

namespace vibepollo::rds {
  namespace {
    constexpr DWORD kIoctlKeyboardInput = 0x00388804; // KEYBOARD_INPUT_DATA[]
    constexpr DWORD kIoctlMouseInput = 0x00388808; // MOUSE_INPUT_DATA[]
    constexpr DWORD kIoctlGetClassHandle = 0x0038880C; // out: HANDLE
    constexpr DWORD kDeviceTimeoutMs = 10'000;
    constexpr USHORT kAllButtonsDown = MOUSE_LEFT_BUTTON_DOWN | MOUSE_RIGHT_BUTTON_DOWN | MOUSE_MIDDLE_BUTTON_DOWN |
                                       MOUSE_BUTTON_4_DOWN | MOUSE_BUTTON_5_DOWN;

    static_assert(sizeof(KEYBOARD_INPUT_DATA) == 12);
    static_assert(sizeof(MOUSE_INPUT_DATA) == 24);

    // Shared with a callback that may outlive a timed-out wait.
    struct Creation {
      HANDLE done {CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      HRESULT result {E_FAIL};
      wchar_t instance[MAX_DEVICE_ID_LEN] {};

      ~Creation() {
        if (done) {
          CloseHandle(done);
        }
      }
    };

    void WINAPI device_created(HSWDEVICE, const HRESULT result, PVOID context, PCWSTR instance) {
      const std::unique_ptr<std::shared_ptr<Creation>> holder {static_cast<std::shared_ptr<Creation> *>(context)};
      auto &creation = **holder;
      copy_text(creation.instance, text_or_empty(instance));
      creation.result = result;
      SetEvent(creation.done);
    }

    std::wstring physical_device_name(const wchar_t *instance) {
      DEVINST node {};
      if (CM_Locate_DevNodeW(&node, const_cast<wchar_t *>(instance), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS) {
        return {};
      }
      wchar_t name[256] {};
      ULONG size = sizeof(name) - sizeof(wchar_t);
      DEVPROPTYPE type {};
      if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_PDOName, &type, reinterpret_cast<BYTE *>(name), &size, 0) != CR_SUCCESS) {
        return {};
      }
      return name;
    }
  }  // namespace

  TermInputDevice::~TermInputDevice() {
    if (control_ != INVALID_HANDLE_VALUE) {
      CloseHandle(control_);
    }
    if (device_) {
      SwDeviceClose(device_); // the device lives as long as this handle
    }
  }

  std::unique_ptr<TermInputDevice> TermInputDevice::create(const ULONG session_id, const Kind kind, HANDLE &class_handle) {
    class_handle = nullptr;
    const bool keyboard = kind == Kind::Keyboard;
    // Double-terminated lists.
    const wchar_t *hardware_ids = keyboard ? L"TS_INPT\\TS_KBD\0" : L"TS_INPT\\TS_MOU\0";
    // Two connections can briefly serve the same session while Windows moves it.
    static std::atomic<unsigned> next_instance {1};
    const auto instance_id = std::format(L"S{}_{}_{}", session_id, keyboard ? L"KBD" : L"MOU", next_instance.fetch_add(1));

    SW_DEVICE_CREATE_INFO info {};
    info.cbSize = sizeof(info);
    info.pszInstanceId = instance_id.c_str();
    info.pszzHardwareIds = hardware_ids;
    info.pszzCompatibleIds = L"TI_COMPAT_DEVICE\0";
    info.CapabilityFlags = SWDeviceCapabilitiesSilentInstall | SWDeviceCapabilitiesDriverRequired;
    info.pszDeviceDescription = keyboard ? L"Vibepollo session keyboard" : L"Vibepollo session mouse";

    ULONG session = session_id;
    DEVPROPERTY property {};
    property.CompKey = {DEVPKEY_Device_SessionId, DEVPROP_STORE_SYSTEM, nullptr};
    property.Type = DEVPROP_TYPE_UINT32;
    property.BufferSize = sizeof(session);
    property.Buffer = &session;

    std::unique_ptr<TermInputDevice> device {new TermInputDevice};
    const auto creation = std::make_shared<Creation>();
    auto holder = std::make_unique<std::shared_ptr<Creation>>(creation);
    const auto started = GetTickCount64();
    auto hr = SwDeviceCreate(
      L"VibepolloInput", L"HTREE\\ROOT\\0", &info, 1, &property, device_created, holder.get(), &device->device_
    );
    if (FAILED(hr)) {
      log(L"SwDeviceCreate({}) failed 0x{:08X}", hardware_ids, hex(hr));
      return {};
    }
    (void) holder.release(); // the callback owns it now
    if (WaitForSingleObject(creation->done, kDeviceTimeoutMs) != WAIT_OBJECT_0) {
      log(L"{} was not created in time", hardware_ids);
      return {};
    }
    if (FAILED(creation->result)) {
      log(L"{} creation failed 0x{:08X}", hardware_ids, hex(creation->result));
      return {};
    }

    // terminpt registers the device for its session once the driver stack has started.
    DWORD last_error = ERROR_NOT_FOUND;
    for (;;) {
      if (const auto pdo = physical_device_name(creation->instance); !pdo.empty()) {
        const auto path = std::format(LR"(\\.\TermInptCDO\{}{})", session_id, pdo);
        device->control_ = CreateFileW(
          path.c_str(), FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr
        );
        if (device->control_ != INVALID_HANDLE_VALUE) {
          break;
        }
        last_error = GetLastError();
      }
      if (GetTickCount64() - started > kDeviceTimeoutMs) {
        log(L"{} ({}) never became usable, error {}", hardware_ids, creation->instance, last_error);
        return {};
      }
      Sleep(50);
    }

    HANDLE opened {};
    DWORD returned {};
    if (!DeviceIoControl(device->control_, kIoctlGetClassHandle, nullptr, 0, &opened, sizeof(opened), &returned, nullptr) ||
        returned != sizeof(opened) || !opened) {
      log(L"{} gave no class handle, error {}", hardware_ids, GetLastError());
      return {};
    }
    class_handle = opened;
    log(L"{} ready for session {} after {} ms", hardware_ids, session_id, GetTickCount64() - started);
    return device;
  }

  bool TermInputDevice::send(const DWORD ioctl, const void *records, const DWORD size) const {
    DWORD returned {};
    return size == 0 || DeviceIoControl(control_, ioctl, const_cast<void *>(records), size, nullptr, 0, &returned, nullptr);
  }

  std::shared_ptr<SessionInput> SessionInput::create(const ULONG session_id) {
    std::shared_ptr<SessionInput> input {new SessionInput};
    input->keyboard_ = TermInputDevice::create(session_id, TermInputDevice::Kind::Keyboard, input->keyboard_class_);
    if (!input->keyboard_) {
      return {};
    }
    input->mouse_ = TermInputDevice::create(session_id, TermInputDevice::Kind::Mouse, input->mouse_class_);
    return input->mouse_ ? input : nullptr;
  }

  SessionInput::~SessionInput() {
    if (keyboard_ && !held_keys_.empty()) {
      std::vector<KEYBOARD_INPUT_DATA> releases;
      for (const auto &[make_code, prefix] : held_keys_) {
        KEYBOARD_INPUT_DATA record {};
        record.MakeCode = make_code;
        record.Flags = static_cast<USHORT>(prefix | KEY_BREAK);
        releases.push_back(record);
      }
      (void) keyboard_->send(kIoctlKeyboardInput, releases.data(), static_cast<DWORD>(releases.size() * sizeof(releases[0])));
    }
    if (mouse_ && held_buttons_) {
      MOUSE_INPUT_DATA record {};
      record.ButtonFlags = static_cast<USHORT>(held_buttons_ << 1); // each UP bit follows its DOWN bit
      (void) mouse_->send(kIoctlMouseInput, &record, sizeof(record));
    }
    for (const auto handle : {keyboard_class_, mouse_class_}) {
      if (handle) {
        CloseHandle(handle);
      }
    }
  }

  std::pair<HANDLE, HANDLE> SessionInput::take_class_handles() {
    return {std::exchange(keyboard_class_, nullptr), std::exchange(mouse_class_, nullptr)};
  }

  void SessionInput::key(const virtual_display::rds::KeyMessage &message) {
    KEYBOARD_INPUT_DATA record {};
    record.MakeCode = message.make_code;
    record.Flags = message.flags & (KEY_BREAK | KEY_E0 | KEY_E1);
    const std::pair key {record.MakeCode, static_cast<USHORT>(record.Flags & (KEY_E0 | KEY_E1))};
    std::lock_guard lock {held_mutex_};
    if (record.Flags & KEY_BREAK) {
      held_keys_.erase(key);
    } else {
      held_keys_.insert(key);
    }
    if (!keyboard_->send(kIoctlKeyboardInput, &record, sizeof(record))) {
      log(L"keyboard input failed, error {}", GetLastError());
    }
  }

  void SessionInput::mouse(const virtual_display::rds::MouseMessage &message) {
    MOUSE_INPUT_DATA record {};
    record.Flags = message.flags;
    record.ButtonFlags = message.button_flags;
    record.ButtonData = static_cast<USHORT>(message.button_data);
    record.LastX = message.x;
    record.LastY = message.y;
    std::lock_guard lock {held_mutex_};
    held_buttons_ |= record.ButtonFlags & kAllButtonsDown;
    held_buttons_ &= static_cast<USHORT>(~((record.ButtonFlags >> 1) & kAllButtonsDown));
    if (!mouse_->send(kIoctlMouseInput, &record, sizeof(record))) {
      log(L"mouse input failed, error {}", GetLastError());
    }
  }
}  // namespace vibepollo::rds
