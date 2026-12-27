#pragma once
#include "virtual_display/driver/frame_ring_server.h"
#ifdef _WIN32
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

namespace virtual_display::driver {
  // The six driver-local handles one register request transferred. Construct only from a
  // request that passed valid_frame_ring_request(); whatever is not taken gets closed.
  class TransferredFrameHandles {
  public:
    explicit TransferredFrameHandles(const FrameRingRegisterRequest &request);
    ~TransferredFrameHandles();
    TransferredFrameHandles(const TransferredFrameHandles &) = delete;
    TransferredFrameHandles &operator=(const TransferredFrameHandles &) = delete;
    std::array<HANDLE, 6> take() { return std::exchange(handles_, {}); }
  private:
    std::array<HANDLE, 6> handles_ {};
  };

  class WindowsImportedFrameRing final: public FrameRingResources {
  public:
    ~WindowsImportedFrameRing() override;
    [[nodiscard]] HANDLE texture_handle(std::size_t slot) const {
      return slot < kFrameRingSlotCount ? handles_[slot] : nullptr;
    }
    [[nodiscard]] const FrameRingRegisterRequest &request() const { return request_; }
    [[nodiscard]] FrameRingMetadata *metadata_view() const { return metadata; }
    [[nodiscard]] HANDLE event_handle() const { return event; }
    std::array<Microsoft::WRL::ComPtr<ID3D11Texture2D>, kFrameRingSlotCount> textures;
    std::array<Microsoft::WRL::ComPtr<IDXGIKeyedMutex>, kFrameRingSlotCount> mutexes;
    FrameRingMetadata *metadata {};
    HANDLE event {};
  private:
    friend class WindowsFrameImporter;
    FrameRingRegisterRequest request_ {};
    std::array<HANDLE, 6> handles_ {};
  };

  class WindowsFrameImporter final: public FrameResourceImporter {
  public:
    WindowsFrameImporter() = default;
    WindowsFrameImporter(ID3D11Device1 *device, TransferredFrameHandles *handles);
    std::shared_ptr<FrameRingResources> import(const FrameRequestPeer &peer,
                                             const FrameRingRegisterRequest &request) override;
  private:
    Microsoft::WRL::ComPtr<ID3D11Device1> device_;
    TransferredFrameHandles *handles_ {};
  };
}
#endif
