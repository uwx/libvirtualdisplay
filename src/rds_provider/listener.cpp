// Connection sequence follows FastRDP's listener.rs (MIT, see THIRD_PARTY_NOTICES.md).
#include "connection.h"

#include <sddl.h>

#include <atomic>
#include <thread>

namespace vibepollo::rds {
  namespace {
    constexpr DWORD kHelloTimeoutMs = 10'000;
    constexpr DWORD kAcceptRetryMs = 500;

    // Pipe instances this module holds. While one exists the name is ours, so a further
    // instance cannot join a pipe somebody else created first.
    std::atomic<int> live_instances {0};

    HANDLE create_pipe_instance() {
      PSECURITY_DESCRIPTOR descriptor {};
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(wire::kPipeSecurityDescriptor, SDDL_REVISION_1, &descriptor, nullptr)) {
        return INVALID_HANDLE_VALUE;
      }
      SECURITY_ATTRIBUTES attributes {sizeof(attributes), descriptor, FALSE};
      const DWORD first = live_instances.load() == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0;
      const auto pipe = CreateNamedPipeW(
        wire::kPipeName, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | first,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, &attributes
      );
      const auto error = GetLastError();
      LocalFree(descriptor);
      SetLastError(error);
      return pipe;
    }

    std::shared_ptr<wire::PipeStream> adopt_pipe(const HANDLE pipe) {
      ++live_instances;
      return {new wire::PipeStream {pipe}, [](wire::PipeStream *stream) {
                delete stream;
                --live_instances;
              }};
    }

    // TermService's callbacks may only be called from the multithreaded apartment.
    class MtaThread {
    public:
      ~MtaThread() {
        if (SUCCEEDED(result_)) {
          CoUninitialize();
        }
      }

      explicit operator bool() const {
        return SUCCEEDED(result_);
      }

    private:
      const HRESULT result_ {CoInitializeEx(nullptr, COINIT_MULTITHREADED)};
    };

    void serve(std::shared_ptr<wire::PipeStream> stream, const ComPtr<IWRdsProtocolListenerCallback> &listener_callback) {
      wire::Message message;
      if (stream->read(message, kHelloTimeoutMs) != wire::PipeStream::ReadStatus::Message ||
          message.type != wire::MessageType::Hello) {
        log(L"client sent no hello");
        return;
      }
      const auto hello = message.as<wire::HelloMessage>();
      if (hello.version != wire::kProviderProtocolVersion || hello.width == 0 || hello.width > 0xFFFF ||
          hello.height == 0 || hello.height > 0xFFFF) {
        log(L"client hello rejected: version {}, {}x{}", hello.version, hello.width, hello.height);
        return;
      }
      if (!stream->write(wire::encode(wire::MessageType::HelloAck, wire::kProviderProtocolVersion))) {
        return;
      }
      log(L"connection request {}x{}@{} mHz", hello.width, hello.height, hello.refresh_millihz);

      const auto connection = Microsoft::WRL::Make<Connection>(hello, stream);
      if (!connection) {
        return;
      }
      ComPtr<IWRdsProtocolConnectionCallback> callback;
      {
        // Large union, kept off the thread's stack. TermService refuses connections whose
        // setting levels are left at zero.
        const auto settings = std::make_unique<WRDS_CONNECTION_SETTINGS>();
        settings->WRdsConnectionSettingLevel = WRDS_CONNECTION_SETTING_LEVEL_1;
        settings->WRdsConnectionSetting.WRdsConnectionSettings1.WRdsListenerSettings.WRdsListenerSettingLevel =
          WRDS_LISTENER_SETTING_LEVEL_1;
        const auto hr = listener_callback->OnConnected(connection.Get(), settings.get(), &callback);
        log(L"OnConnected -> 0x{:08X}", hex(hr));
        if (FAILED(hr) || !callback) {
          connection->send_error(wire::ErrorStage::OnConnected, hex(FAILED(hr) ? hr : E_POINTER));
          return;
        }
      }
      connection->attach_callback(callback);
      const auto hr = callback->OnReady();
      callback.Reset();
      log(L"OnReady -> 0x{:08X}", hex(hr));
      if (FAILED(hr)) {
        connection->send_error(wire::ErrorStage::OnReady, hex(hr));
        connection->transport_closed();
        return;
      }

      while (stream->read(message, INFINITE) == wire::PipeStream::ReadStatus::Message &&
             message.type != wire::MessageType::Bye) {
        if (message.type == wire::MessageType::OpenDevice) {
          connection->open_device(message.as<std::uint32_t>());
        } else {
          connection->inject(message);
        }
      }
      log(L"host left");
      connection->transport_closed();
    }

    class Listener final: public ComObject<IWRdsProtocolListener> {
    public:
      ~Listener() override {
        stop();
      }

      IFACEMETHODIMP GetSettings(WRDS_LISTENER_SETTING_LEVEL, PWRDS_LISTENER_SETTINGS) noexcept override {
        return guarded(L"Listener::GetSettings", []() { return E_NOTIMPL; });
      }

      IFACEMETHODIMP StartListen(IWRdsProtocolListenerCallback *callback) noexcept override {
        return guarded(L"Listener::StartListen", [&]() -> HRESULT {
          if (!callback) {
            return E_POINTER;
          }
          std::lock_guard lock {mutex_};
          if (accept_thread_.joinable()) {
            return S_OK;
          }
          if (!stop_event_) {
            stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!stop_event_) {
              return HRESULT_FROM_WIN32(GetLastError());
            }
          }
          ResetEvent(stop_event_);
          accept_thread_ = std::thread {accept_loop, stop_event_, ComPtr<IWRdsProtocolListenerCallback> {callback}};
          return S_OK;
        });
      }

      IFACEMETHODIMP StopListen() noexcept override {
        return guarded(L"Listener::StopListen", [&]() {
          stop();
          return S_OK;
        });
      }

    private:
      void stop() {
        std::lock_guard lock {mutex_};
        if (accept_thread_.joinable()) {
          SetEvent(stop_event_);
          accept_thread_.join();
        }
        if (stop_event_) {
          CloseHandle(std::exchange(stop_event_, nullptr));
        }
      }

      static void accept_loop(const HANDLE stop_event, const ComPtr<IWRdsProtocolListenerCallback> callback) {
        const HANDLE connected = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connected) {
          return;
        }
        log(L"listening");
        while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
          try {
            if (!accept_one(stop_event, connected, callback)) {
              (void) WaitForSingleObject(stop_event, kAcceptRetryMs);
            }
          } catch (...) {
            log(L"accept threw");
            (void) WaitForSingleObject(stop_event, kAcceptRetryMs);
          }
        }
        CloseHandle(connected);
        log(L"stopped listening");
      }

      static bool accept_one(const HANDLE stop_event, const HANDLE connected, const ComPtr<IWRdsProtocolListenerCallback> &callback) {
        const auto pipe = create_pipe_instance();
        if (pipe == INVALID_HANDLE_VALUE) {
          log(L"pipe instance failed, error {}", GetLastError());
          return false;
        }
        auto stream = adopt_pipe(pipe);
        OVERLAPPED overlapped {};
        overlapped.hEvent = connected;
        ResetEvent(connected);
        if (!ConnectNamedPipe(pipe, &overlapped)) {
          const auto error = GetLastError();
          if (error == ERROR_IO_PENDING) {
            const HANDLE events[] {connected, stop_event};
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) {
              (void) CancelIoEx(pipe, &overlapped);
            }
            DWORD unused {};
            if (!GetOverlappedResult(pipe, &overlapped, &unused, TRUE)) {
              return false;
            }
          } else if (error != ERROR_PIPE_CONNECTED) {
            return false;
          }
        }
        std::thread {[stream = std::move(stream), callback = ComPtr<IWRdsProtocolListenerCallback> {callback}]() mutable {
          try {
            const MtaThread mta;
            if (mta) {
              serve(std::move(stream), callback);
            }
            callback.Reset(); // before the apartment goes away
          } catch (...) {
            log(L"connection worker threw");
          }
        }}.detach();
        return true;
      }

      std::mutex mutex_;
      std::thread accept_thread_;
      HANDLE stop_event_ {};
    };
  }  // namespace

  ComPtr<IWRdsProtocolListener> make_listener() {
    return Microsoft::WRL::Make<Listener>();
  }
}  // namespace vibepollo::rds
