#include "provider.h"

#include "virtual_display/driver/windows_control_protocol.h"
#include "virtual_display/rds/provider_protocol.h"

#include <mutex>

namespace vibepollo::rds {
  namespace {
    std::once_flag pin_once;
    bool pinned = false;

    // Worker threads run this module's code, so it must stay loaded once used.
    void pin_module() {
      std::call_once(pin_once, []() {
        HMODULE module {};
        pinned = GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
          reinterpret_cast<const wchar_t *>(&pin_module), &module
        );
        wchar_t path[MAX_PATH] {};
        (void) GetModuleFileNameW(module, path, MAX_PATH);
        log(L"provider loaded from {} in process {}", path, GetCurrentProcessId());
      });
    }

    class ClassFactory final: public ComObject<IClassFactory> {
    public:
      IFACEMETHODIMP CreateInstance(IUnknown *outer, REFIID iid, void **object) noexcept override {
        return guarded(L"ClassFactory::CreateInstance", [&]() -> HRESULT {
          if (!object) {
            return E_POINTER;
          }
          *object = nullptr;
          if (outer) {
            return CLASS_E_NOAGGREGATION;
          }
          const auto manager = make_manager();
          return manager ? manager.CopyTo(iid, object) : E_OUTOFMEMORY;
        });
      }

      IFACEMETHODIMP LockServer(BOOL) noexcept override {
        return S_OK;
      }
    };
  }  // namespace
}  // namespace vibepollo::rds

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **object) {
  using namespace vibepollo::rds;
  return guarded(L"DllGetClassObject", [&]() -> HRESULT {
    if (!object) {
      return E_POINTER;
    }
    *object = nullptr;
    if (virtual_display::driver::from_windows_guid(clsid) != virtual_display::rds::kProviderClsid) {
      return CLASS_E_CLASSNOTAVAILABLE;
    }
    pin_module();
    const auto factory = Microsoft::WRL::Make<ClassFactory>();
    return factory ? factory.CopyTo(iid, object) : E_OUTOFMEMORY;
  });
}

STDAPI DllCanUnloadNow() {
  return vibepollo::rds::pinned ? S_FALSE : S_OK;
}
