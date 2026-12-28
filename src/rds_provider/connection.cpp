// Connection behaviour follows FastRDP's connection.rs (MIT, see THIRD_PARTY_NOTICES.md).
#include "connection.h"

#include "virtual_display/driver/device_identity.h"
#include "virtual_display/driver/windows_control_client.h"

namespace vibepollo::rds {
  namespace {
    // Only observes: every logon message stays with Windows' own logon screen.
    class LogonErrorRedirector final: public ComObject<IWRdsProtocolLogonErrorRedirector> {
    public:
      IFACEMETHODIMP OnBeginPainting() noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP RedirectStatus(LPCWSTR, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE *response) noexcept override {
        return not_handled(response);
      }

      IFACEMETHODIMP RedirectMessage(LPCWSTR, LPCWSTR, UINT, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE *response) noexcept override {
        return not_handled(response);
      }

      IFACEMETHODIMP RedirectLogonError(
        LONG status, LONG substatus, LPCWSTR, LPCWSTR, UINT, WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE *response
      ) noexcept override {
        log(L"logon error 0x{:08X} / 0x{:08X}", hex(status), hex(substatus));
        return not_handled(response);
      }

    private:
      static HRESULT not_handled(WRDS_LOGON_ERROR_REDIRECTOR_RESPONSE *response) {
        if (!response) {
          return E_POINTER;
        }
        *response = WTS_LOGON_ERR_NOT_HANDLED;
        return S_OK;
      }
    };

    class LicenseConnection final: public ComObject<IWRdsProtocolLicenseConnection> {
    public:
      explicit LicenseConnection(std::wstring client_name):
          client_name_ {std::move(client_name)} {
      }

      IFACEMETHODIMP RequestLicensingCapabilities(PWRDS_LICENSE_CAPABILITIES capabilities, ULONG *size) noexcept override {
        return guarded(L"License::RequestLicensingCapabilities", [&]() -> HRESULT {
          if (!capabilities || !size) {
            return E_POINTER;
          }
          *capabilities = {};
          capabilities->KeyExchangeAlg = WTS_KEY_EXCHANGE_ALG_RSA;
          capabilities->ProtocolVer = WTS_LICENSE_CURRENT_PROTOCOL_VERSION;
          capabilities->CertType = WTS_CERT_TYPE_INVALID;
          wchar_t name[WTS_CLIENTNAME_LENGTH + 1] {};
          copy_text(name, client_name_);
          static_assert(sizeof(name) == sizeof(capabilities->rgbClientName));
          std::memcpy(capabilities->rgbClientName, name, sizeof(name));
          capabilities->cbClientName = static_cast<DWORD>((text_or_empty(name).size() + 1) * sizeof(wchar_t));
          *size = sizeof(*capabilities);
          return S_OK;
        });
      }

      IFACEMETHODIMP SendClientLicense(PBYTE, ULONG) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP RequestClientLicense(PBYTE, ULONG, PBYTE, ULONG *size) noexcept override {
        if (size) {
          *size = 0;
        }
        return S_OK;
      }

      IFACEMETHODIMP ProtocolComplete(ULONG) noexcept override {
        return S_OK;
      }

    private:
      const std::wstring client_name_;
    };

    template<std::size_t N>
    std::wstring wide(const char16_t (&field)[N]) {
      std::wstring text;
      for (std::size_t i = 0; i < N && field[i]; ++i) {
        text.push_back(static_cast<wchar_t>(field[i]));
      }
      return text;
    }
  }  // namespace

  Connection::Connection(const wire::HelloMessage &hello, std::shared_ptr<wire::PipeStream> stream):
      hello_ {hello},
      stream_ {std::move(stream)} {
  }

  Connection::~Connection() {
    replace_driver_handle(nullptr);
    if (offered_device_) {
      CloseHandle(offered_device_);
    }
    log(L"connection destroyed");
  }

  void Connection::replace_driver_handle(const HANDLE driver) {
    HANDLE previous {};
    {
      std::lock_guard lock {mutex_};
      previous = std::exchange(driver_, driver);
    }
    if (previous) {
      CloseHandle(previous);
    }
  }

  void Connection::attach_callback(ComPtr<IWRdsProtocolConnectionCallback> callback) {
    std::lock_guard lock {mutex_};
    // Close may already have run inside OnConnected.
    if (!closed_) {
      callback_ = std::move(callback);
    }
  }

  void Connection::inject(const wire::Message &message) {
    std::shared_ptr<SessionInput> input;
    {
      std::lock_guard lock {mutex_};
      input = input_;
    }
    if (!input) {
      return;
    }
    if (message.type == wire::MessageType::Key) {
      input->key(message.as<wire::KeyMessage>());
    } else if (message.type == wire::MessageType::Mouse) {
      input->mouse(message.as<wire::MouseMessage>());
    }
  }

  void Connection::open_device(const std::uint32_t request) {
    // The host has copied the previous handle before it asks again.
    if (offered_device_) {
      CloseHandle(std::exchange(offered_device_, nullptr));
    }
    wire::DeviceMessage reply {};
    reply.request = request;
    {
      std::lock_guard lock {mutex_};
      reply.session_id = session_id_;
    }
    if (reply.session_id == 0xFFFFFFFF) {
      reply.error = ERROR_FILE_NOT_FOUND;
    } else if (auto device = virtual_display::driver::open_remote_session_device(reply.session_id); device.ok()) {
      offered_device_ = device.transport->release();
      reply.handle = reinterpret_cast<std::uintptr_t>(offered_device_);
    } else {
      reply.error = device.native_error;
    }
    (void) stream_->write(wire::encode(wire::MessageType::Device, reply));
  }

  void Connection::send(const wire::MessageType type, const std::uint32_t value) {
    (void) stream_->write(wire::encode(type, value));
  }

  void Connection::send_error(const wire::ErrorStage stage, const std::uint32_t code) {
    (void) stream_->write(wire::encode(wire::MessageType::Error, wire::ErrorMessage {static_cast<std::uint32_t>(stage), code}));
  }

  void Connection::transport_closed() {
    stream_->close();
    ComPtr<IWRdsProtocolConnectionCallback> callback;
    {
      std::lock_guard lock {mutex_};
      if (closed_) {
        return;
      }
      callback = callback_;
    }
    if (callback) {
      log(L"BrokenConnection -> 0x{:08X}", hex(callback->BrokenConnection(0, 0)));
    }
  }

  HRESULT Connection::GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector **redirector) noexcept {
    return guarded(L"GetLogonErrorRedirector", [&]() -> HRESULT {
      if (!redirector) {
        return E_POINTER;
      }
      *redirector = Microsoft::WRL::Make<LogonErrorRedirector>().Detach();
      return *redirector ? S_OK : E_OUTOFMEMORY;
    });
  }

  HRESULT Connection::AcceptConnection() noexcept {
    return guarded(L"AcceptConnection", []() { return S_OK; });
  }

  HRESULT Connection::GetClientData(WRDS_CLIENT_DATA *data) noexcept {
    return guarded(L"GetClientData", [&]() -> HRESULT {
      if (!data) {
        return E_POINTER;
      }
      // Unset fields keep what TermService filled in from policy. The user types the
      // password at the logon screen; the provider never holds credentials.
      data->fInheritAutoLogon = FALSE;
      data->fPromptForPassword = TRUE;
      data->fEnableWindowsKey = TRUE;
      data->fMouse = TRUE;
      data->HRes = static_cast<USHORT>(hello_.width);
      data->VRes = static_cast<USHORT>(hello_.height);
      copy_text(data->ProtocolName, L"VIBE");
      // Audio plays on the machine's own output, where the host already captures it.
      data->fNoAudioPlayback = FALSE;
      data->fRemoteConsoleAudio = TRUE;
      copy_text(data->ClientName, wide(hello_.client_name));
      copy_text(data->ClientAddress, wide(hello_.client_address));
      data->ClientAddressFamily = hello_.address_family;
      data->ClientBuildNumber = 1;
      data->fDisableCpm = TRUE;
      data->fDisableCdm = TRUE;
      data->fDisableCcm = TRUE;
      data->fDisableLPT = TRUE;
      data->fDisableClip = TRUE;
      data->fDisablePNP = TRUE;
      return S_OK;
    });
  }

  HRESULT Connection::GetClientMonitorData(UINT *count, UINT *primary) noexcept {
    return guarded(L"GetClientMonitorData", [&]() -> HRESULT {
      if (!count || !primary) {
        return E_POINTER;
      }
      *count = 1;
      *primary = 0;
      return S_OK;
    });
  }

  HRESULT Connection::GetUserCredentials(WRDS_USER_CREDENTIAL *) noexcept {
    return guarded(L"GetUserCredentials", []() { return E_NOTIMPL; });
  }

  HRESULT Connection::GetLicenseConnection(IWRdsProtocolLicenseConnection **license) noexcept {
    return guarded(L"GetLicenseConnection", [&]() -> HRESULT {
      if (!license) {
        return E_POINTER;
      }
      *license = Microsoft::WRL::Make<LicenseConnection>(wide(hello_.client_name)).Detach();
      return *license ? S_OK : E_OUTOFMEMORY;
    });
  }

  HRESULT Connection::AuthenticateClientToSession(WRDS_SESSION_ID *) noexcept {
    return guarded(L"AuthenticateClientToSession", []() { return E_NOTIMPL; });
  }

  HRESULT Connection::NotifySessionId(WRDS_SESSION_ID *session, HANDLE_PTR) noexcept {
    return guarded(L"NotifySessionId", [&]() -> HRESULT {
      if (!session) {
        return E_POINTER;
      }
      const auto session_id = session->SessionId;
      log(L"session {}", session_id);
      {
        std::lock_guard lock {mutex_};
        session_id_ = session_id;
      }
      send(wire::MessageType::Session, session_id);
      return S_OK;
    });
  }

  HRESULT Connection::GetInputHandles(HANDLE_PTR *keyboard, HANDLE_PTR *mouse, HANDLE_PTR *beep) noexcept {
    return guarded(L"GetInputHandles", [&]() -> HRESULT {
      if (!keyboard || !mouse || !beep) {
        return E_POINTER;
      }
      *keyboard = 0;
      *mouse = 0;
      *beep = 0;
      ULONG session_id {};
      std::shared_ptr<SessionInput> previous;
      {
        std::lock_guard lock {mutex_};
        session_id = session_id_;
        previous = std::move(input_); // devices belong to one session
      }
      previous.reset();
      const auto input = session_id == 0xFFFFFFFF ? nullptr : SessionInput::create(session_id);
      if (!input) {
        // Without these the password cannot be typed, and there is no safe substitute.
        send(wire::MessageType::Input, 0);
        return E_FAIL;
      }
      {
        std::lock_guard lock {mutex_};
        if (closed_) {
          return E_FAIL;
        }
        input_ = input;
      }
      const auto [keyboard_class, mouse_class] = input->take_class_handles();
      *keyboard = reinterpret_cast<HANDLE_PTR>(keyboard_class);
      *mouse = reinterpret_cast<HANDLE_PTR>(mouse_class);
      send(wire::MessageType::Input, 1);
      return S_OK;
    });
  }

  HRESULT Connection::GetVideoHandle(HANDLE_PTR *video) noexcept {
    return guarded(L"GetVideoHandle", [&]() -> HRESULT {
      if (!video) {
        return E_POINTER;
      }
      *video = 0;
      return S_OK;
    });
  }

  HRESULT Connection::ConnectNotify(const ULONG session_id) noexcept {
    return guarded(L"ConnectNotify", [&]() {
      log(L"connected to session {}", session_id);
      return S_OK;
    });
  }

  HRESULT Connection::IsUserAllowedToLogon(ULONG, HANDLE_PTR, WCHAR *, WCHAR *) noexcept {
    // Windows applies its own Remote Desktop Users check before asking.
    return guarded(L"IsUserAllowedToLogon", []() { return S_OK; });
  }

  HRESULT Connection::SessionArbitrationEnumeration(HANDLE_PTR, BOOL, ULONG *, ULONG *) noexcept {
    // Windows then reconnects, takes over and prompts exactly as it does for mstsc.
    return guarded(L"SessionArbitrationEnumeration", []() { return E_NOTIMPL; });
  }

  HRESULT Connection::LogonNotify(HANDLE_PTR, WCHAR *, WCHAR *, WRDS_SESSION_ID *session, PWRDS_CONNECTION_SETTINGS) noexcept {
    return guarded(L"LogonNotify", [&]() -> HRESULT {
      send(wire::MessageType::Logon, session ? session->SessionId : 0xFFFFFFFF);
      return S_OK;
    });
  }

  HRESULT Connection::PreDisconnect(const ULONG reason) noexcept {
    return guarded(L"PreDisconnect", [&]() {
      log(L"disconnect reason {}", reason);
      return S_OK;
    });
  }

  HRESULT Connection::DisconnectNotify() noexcept {
    // Not the end: after sign-in Windows moves the connection from its temporary session to
    // the user's existing one, and NotifySessionId follows. Only the devices go.
    return guarded(L"DisconnectNotify", [&]() {
      std::shared_ptr<SessionInput> input;
      {
        std::lock_guard lock {mutex_};
        input = std::move(input_);
      }
      input.reset();
      send(wire::MessageType::Disconnect, 0);
      return S_OK;
    });
  }

  HRESULT Connection::Close() noexcept {
    return guarded(L"Close", [&]() {
      ComPtr<IWRdsProtocolConnectionCallback> callback;
      std::shared_ptr<SessionInput> input;
      {
        std::lock_guard lock {mutex_};
        closed_ = true;
        callback = std::move(callback_);
        input = std::move(input_);
      }
      input.reset();
      replace_driver_handle(nullptr);
      (void) stream_->write(wire::encode(wire::MessageType::Closed));
      stream_->close(); // wakes the pipe worker
      return S_OK;
    });
  }

  HRESULT Connection::GetProtocolStatus(WRDS_PROTOCOL_STATUS *status) noexcept {
    return guarded_quiet(L"GetProtocolStatus", [&]() -> HRESULT {
      if (!status) {
        return E_POINTER;
      }
      *status = {};
      return S_OK;
    });
  }

  HRESULT Connection::GetLastInputTime(ULONG64 *time) noexcept {
    return guarded_quiet(L"GetLastInputTime", [&]() -> HRESULT {
      if (!time) {
        return E_POINTER;
      }
      *time = 0;
      return S_OK;
    });
  }

  HRESULT Connection::SetErrorInfo(const ULONG error) noexcept {
    return guarded(L"SetErrorInfo", [&]() {
      log(L"error {}", error);
      // Windows also calls this with zero, for example when a sign-in moves the connection to
      // the user's existing session.
      if (error) {
        send_error(wire::ErrorStage::SetErrorInfo, error);
      }
      return S_OK;
    });
  }

  HRESULT Connection::CreateVirtualChannel(CHAR *, BOOL, ULONG, ULONG_PTR *channel) noexcept {
    return guarded(L"CreateVirtualChannel", [&]() -> HRESULT {
      if (channel) {
        *channel = 0;
      }
      return E_NOTIMPL;
    });
  }

  HRESULT Connection::QueryProperty(GUID, ULONG, ULONG, PWRDS_PROPERTY_VALUE, PWRDS_PROPERTY_VALUE) noexcept {
    return E_NOTIMPL;
  }

  HRESULT Connection::GetShadowConnection(IWRdsProtocolShadowConnection **shadow) noexcept {
    return guarded(L"GetShadowConnection", [&]() -> HRESULT {
      if (shadow) {
        *shadow = nullptr;
      }
      return E_NOTIMPL;
    });
  }

  HRESULT Connection::NotifyCommandProcessCreated(ULONG) noexcept {
    return guarded(L"NotifyCommandProcessCreated", []() { return S_OK; });
  }

  HRESULT Connection::GetHardwareId(WCHAR *id, const DWORD count) noexcept {
    return guarded(L"GetHardwareId", [&]() -> HRESULT {
      if (!id || count == 0) {
        return E_POINTER;
      }
      if (count <= virtual_display::driver::kRemoteSessionHardwareIdW.size()) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
      }
      copy_text(id, count, virtual_display::driver::kRemoteSessionHardwareIdW);
      return S_OK;
    });
  }

  HRESULT Connection::OnDriverLoad(const ULONG session_id, const HANDLE_PTR driver) noexcept {
    return guarded(L"OnDriverLoad(handle)", [&]() {
      log(L"display driver loaded for session {}", session_id);
      replace_driver_handle(reinterpret_cast<HANDLE>(driver)); // ownership transfers to us
      return S_OK;
    });
  }

  HRESULT Connection::OnDriverLoad(const ULONG session_id, const LPCWSTR device) noexcept {
    return guarded(L"OnDriverLoad(device)", [&]() {
      log(L"display driver loaded for session {}: {}", session_id, text_or_empty(device));
      return S_OK;
    });
  }

  HRESULT Connection::OnDriverUnload(const ULONG session_id) noexcept {
    return guarded(L"OnDriverUnload", [&]() {
      log(L"display driver unloaded for session {}", session_id);
      replace_driver_handle(nullptr);
      return S_OK;
    });
  }

  HRESULT Connection::EnableWddmIdd(const BOOL enabled) noexcept {
    return guarded(L"EnableWddmIdd", [&]() {
      log(L"indirect display driver enabled: {}", enabled != FALSE);
      return S_OK;
    });
  }
}  // namespace vibepollo::rds
