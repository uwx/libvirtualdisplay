#include "virtual_display/driver/windows_frame_importer.h"
#ifdef _WIN32

namespace virtual_display::driver {
  namespace {
    bool device_matches(ID3D11Device1 *device, const AdapterLuid &luid) {
      Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
      Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
      DXGI_ADAPTER_DESC desc {};
      return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
             SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc)) &&
             desc.AdapterLuid.LowPart == luid.low_part && desc.AdapterLuid.HighPart == luid.high_part;
    }
  }

  TransferredFrameHandles::TransferredFrameHandles(const FrameRingRegisterRequest &r) {
    for (std::size_t i = 0; i < kFrameRingSlotCount; ++i) {
      handles_[i] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(r.texture_handles[i]));
    }
    handles_[4] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(r.metadata_handle));
    handles_[5] = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(r.event_handle));
  }

  TransferredFrameHandles::~TransferredFrameHandles() {
    for (const auto handle: handles_) if (handle) CloseHandle(handle);
  }

  WindowsImportedFrameRing::~WindowsImportedFrameRing() {
    if (metadata) UnmapViewOfFile(metadata);
    for (const auto handle: handles_) if (handle) CloseHandle(handle);
    // COM resources remain owned until the last native GPU-work snapshot drops.
    // No keyed mutex wait, GPU flush or consumer wait occurs in destruction.
  }

  WindowsFrameImporter::WindowsFrameImporter(ID3D11Device1 *device, TransferredFrameHandles *handles):
      device_(device), handles_(handles) {}
  std::shared_ptr<FrameRingResources> WindowsFrameImporter::import(
    const FrameRequestPeer &peer, const FrameRingRegisterRequest &r) {
    if (!peer.valid() || !valid_frame_ring_request(r) || !device_ || !handles_ ||
        !device_matches(device_.Get(), r.adapter_luid)) return {};
    auto ring = std::make_shared<WindowsImportedFrameRing>();
    ring->request_ = r;
    ring->handles_ = handles_->take();
    for (std::size_t i = 0; i < ring->handles_.size(); ++i) {
      for (std::size_t j = 0; j < i; ++j) {
        if (CompareObjectHandles(ring->handles_[i], ring->handles_[j])) return {};
      }
    }
    for (std::size_t i = 0; i < kFrameRingSlotCount; ++i) {
      if (FAILED(device_->OpenSharedResource1(ring->handles_[i], IID_PPV_ARGS(&ring->textures[i]))) ||
          FAILED(ring->textures[i].As(&ring->mutexes[i]))) return {};
      D3D11_TEXTURE2D_DESC desc {};
      ring->textures[i]->GetDesc(&desc);
      if (desc.Width != r.width || desc.Height != r.height || desc.Format != r.format ||
          desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
          desc.SampleDesc.Quality != 0 || desc.Usage != D3D11_USAGE_DEFAULT || desc.CPUAccessFlags != 0 ||
          desc.BindFlags != (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE) ||
          desc.MiscFlags != (D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) return {};
    }
    ring->metadata = static_cast<FrameRingMetadata *>(MapViewOfFile(ring->handles_[4], FILE_MAP_READ | FILE_MAP_WRITE,
                                                                  0, 0, kFrameRingMetadataBytes));
    if (!ring->metadata) return {};
    const auto &header = *ring->metadata;
    if (!is_valid_api_namespace(header.api_namespace) || header.version != kFrameRingWireVersion ||
        header.size != sizeof(header) || header.client_cookie != r.client_cookie ||
        std::any_of(header.reserved.begin(), header.reserved.end(), [](auto b) { return b != 0; })) return {};
    // SetEvent verifies the transferred object is an event. Its extra wake is a
    // harmless hint: consumers always scan/validate mutex-protected slot data.
    if (!SetEvent(ring->handles_[5])) return {};
    ring->event = ring->handles_[5];
    return ring;
  }
}
#endif
