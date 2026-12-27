#include "provider.h"

namespace vibepollo::rds {
  namespace {
    class Manager final: public ComObject<IWRdsProtocolManager> {
    public:
      IFACEMETHODIMP Initialize(IWRdsProtocolSettings *, PWRDS_SETTINGS) noexcept override {
        return guarded(L"Manager::Initialize", []() { return S_OK; });
      }

      IFACEMETHODIMP CreateListener(WCHAR *name, IWRdsProtocolListener **listener) noexcept override {
        return guarded(L"Manager::CreateListener", [&]() -> HRESULT {
          if (!listener) {
            return E_POINTER;
          }
          *listener = nullptr;
          log(L"listener '{}' requested", text_or_empty(name));
          auto created = make_listener();
          if (!created) {
            return E_OUTOFMEMORY;
          }
          *listener = created.Detach();
          return S_OK;
        });
      }

      IFACEMETHODIMP NotifyServiceStateChange(WRDS_SERVICE_STATE *) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP NotifySessionOfServiceStart(WRDS_SESSION_ID *) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP NotifySessionOfServiceStop(WRDS_SESSION_ID *) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP NotifySessionStateChange(WRDS_SESSION_ID *, ULONG) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP NotifySettingsChange(PWRDS_SETTINGS) noexcept override {
        return S_OK;
      }

      IFACEMETHODIMP Uninitialize() noexcept override {
        return guarded(L"Manager::Uninitialize", []() { return S_OK; });
      }
    };
  }  // namespace

  ComPtr<IWRdsProtocolManager> make_manager() {
    return Microsoft::WRL::Make<Manager>();
  }
}  // namespace vibepollo::rds
