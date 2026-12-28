#pragma once

#include "provider.h"
#include "term_input.h"
#include "virtual_display/rds/pipe_stream.h"

#include <memory>
#include <mutex>

namespace vibepollo::rds {
  namespace wire = virtual_display::rds;

  // One host pipe connection as TermService sees it.
  class Connection final:
      public ComObject<IWRdsProtocolConnection, IWRdsWddmIddProps, IWRdsWddmIddProps1> {
  public:
    Connection(const wire::HelloMessage &hello, std::shared_ptr<wire::PipeStream> stream);
    ~Connection() override;

    // Calls for the pipe worker.
    void attach_callback(ComPtr<IWRdsProtocolConnectionCallback> callback);
    void inject(const wire::Message &message);
    void open_device(std::uint32_t request);
    void send(wire::MessageType type, std::uint32_t value);
    void send_error(wire::ErrorStage stage, std::uint32_t code);
    // The host left. Tells TermService unless it closed the connection first.
    void transport_closed();

    // IWRdsProtocolConnection
    IFACEMETHODIMP GetLogonErrorRedirector(IWRdsProtocolLogonErrorRedirector **redirector) noexcept override;
    IFACEMETHODIMP AcceptConnection() noexcept override;
    IFACEMETHODIMP GetClientData(WRDS_CLIENT_DATA *data) noexcept override;
    IFACEMETHODIMP GetClientMonitorData(UINT *count, UINT *primary) noexcept override;
    IFACEMETHODIMP GetUserCredentials(WRDS_USER_CREDENTIAL *credentials) noexcept override;
    IFACEMETHODIMP GetLicenseConnection(IWRdsProtocolLicenseConnection **license) noexcept override;
    IFACEMETHODIMP AuthenticateClientToSession(WRDS_SESSION_ID *session) noexcept override;
    IFACEMETHODIMP NotifySessionId(WRDS_SESSION_ID *session, HANDLE_PTR handle) noexcept override;
    IFACEMETHODIMP GetInputHandles(HANDLE_PTR *keyboard, HANDLE_PTR *mouse, HANDLE_PTR *beep) noexcept override;
    IFACEMETHODIMP GetVideoHandle(HANDLE_PTR *video) noexcept override;
    IFACEMETHODIMP ConnectNotify(ULONG session_id) noexcept override;
    IFACEMETHODIMP IsUserAllowedToLogon(ULONG session_id, HANDLE_PTR token, WCHAR *domain, WCHAR *user) noexcept override;
    IFACEMETHODIMP SessionArbitrationEnumeration(HANDLE_PTR token, BOOL single, ULONG *sessions, ULONG *count) noexcept override;
    IFACEMETHODIMP LogonNotify(HANDLE_PTR token, WCHAR *user, WCHAR *domain, WRDS_SESSION_ID *session, PWRDS_CONNECTION_SETTINGS settings) noexcept override;
    IFACEMETHODIMP PreDisconnect(ULONG reason) noexcept override;
    IFACEMETHODIMP DisconnectNotify() noexcept override;
    IFACEMETHODIMP Close() noexcept override;
    IFACEMETHODIMP GetProtocolStatus(WRDS_PROTOCOL_STATUS *status) noexcept override;
    IFACEMETHODIMP GetLastInputTime(ULONG64 *time) noexcept override;
    IFACEMETHODIMP SetErrorInfo(ULONG error) noexcept override;
    IFACEMETHODIMP CreateVirtualChannel(CHAR *name, BOOL is_static, ULONG priority, ULONG_PTR *channel) noexcept override;
    IFACEMETHODIMP QueryProperty(GUID type, ULONG in_count, ULONG out_count, PWRDS_PROPERTY_VALUE in, PWRDS_PROPERTY_VALUE out) noexcept override;
    IFACEMETHODIMP GetShadowConnection(IWRdsProtocolShadowConnection **shadow) noexcept override;
    IFACEMETHODIMP NotifyCommandProcessCreated(ULONG session_id) noexcept override;

    // IWRdsWddmIddProps and IWRdsWddmIddProps1. The same body serves both interfaces
    // where their signatures match.
    IFACEMETHODIMP GetHardwareId(WCHAR *id, DWORD count) noexcept override;
    IFACEMETHODIMP OnDriverLoad(ULONG session_id, HANDLE_PTR driver) noexcept override;
    IFACEMETHODIMP OnDriverLoad(ULONG session_id, LPCWSTR device) noexcept override;
    IFACEMETHODIMP OnDriverUnload(ULONG session_id) noexcept override;
    IFACEMETHODIMP EnableWddmIdd(BOOL enabled) noexcept override;

  private:
    void replace_driver_handle(HANDLE driver);

    const wire::HelloMessage hello_;
    const std::shared_ptr<wire::PipeStream> stream_;
    std::mutex mutex_;
    ComPtr<IWRdsProtocolConnectionCallback> callback_;
    std::shared_ptr<SessionInput> input_;
    HANDLE driver_ {};
    HANDLE offered_device_ {}; // pipe worker only, until the last reference goes
    ULONG session_id_ {0xFFFFFFFF};
    bool closed_ {};
  };
}  // namespace vibepollo::rds
