#include "rds_smoke.h"

#include "virtual_display/driver/control_client.h"
#include "virtual_display/driver/windows_control_client.h"
#include "virtual_display/driver/windows_control_protocol.h"
#include "virtual_display/rds/pipe_stream.h"

#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>

namespace vdd = virtual_display::driver;
namespace rds = virtual_display::rds;
using Microsoft::WRL::ComPtr;

namespace {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();

  std::ostream &stage(const char *name) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    return std::cout << '[' << elapsed << " ms] " << name << ": ";
  }

  template<class T>
  T random_value() {
    static std::random_device device;
    return static_cast<T>((static_cast<std::uint64_t>(device()) << 32u) | device());
  }

  // Provider messages, collected by a reader thread.
  struct ProviderState {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<std::uint32_t> session;
    std::optional<std::uint32_t> input;
    bool ended {};
  };

  void read_messages(rds::PipeStream &pipe, ProviderState &state) {
    rds::Message message;
    while (pipe.read(message, INFINITE) == rds::PipeStream::ReadStatus::Message) {
      const auto value = message.as<std::uint32_t>();
      std::lock_guard lock {state.mutex};
      switch (message.type) {
        case rds::MessageType::HelloAck:
          stage("hello") << "provider protocol " << value << std::endl;
          break;
        case rds::MessageType::Session:
          stage("session") << value << std::endl;
          state.session = value;
          break;
        case rds::MessageType::Input:
          stage("input devices") << (value ? "ready" : "FAILED") << std::endl;
          state.input = value;
          break;
        case rds::MessageType::Logon:
          stage("logon") << "session " << value << std::endl;
          break;
        case rds::MessageType::Disconnect:
          stage("disconnect") << value << std::endl;
          break;
        case rds::MessageType::Closed:
          stage("closed") << "by TermService" << std::endl;
          break;
        case rds::MessageType::Error: {
          const auto error = message.as<rds::ErrorMessage>();
          stage("error") << "stage " << error.stage << " code 0x" << std::hex << error.code << std::dec << std::endl;
          break;
        }
        default:
          break;
      }
      state.changed.notify_all();
    }
    std::lock_guard lock {state.mutex};
    state.ended = true;
    state.changed.notify_all();
  }

  template<class Ready>
  bool wait_until(ProviderState &state, const std::chrono::seconds timeout, Ready ready) {
    std::unique_lock lock {state.mutex};
    state.changed.wait_for(lock, timeout, [&]() { return state.ended || ready(); });
    return !state.ended && ready();
  }

  std::optional<LUID> first_hardware_adapter() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      return std::nullopt;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; factory->EnumAdapters1(index, adapter.ReleaseAndGetAddressOf()) == S_OK; ++index) {
      DXGI_ADAPTER_DESC1 desc {};
      if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && desc.DedicatedVideoMemory) {
        std::wcout << L"render adapter: " << desc.Description << std::endl;
        return desc.AdapterLuid;
      }
    }
    return std::nullopt;
  }

  // The consumer half of the frame ring, reduced to reading one frame.
  class Ring {
  public:
    ~Ring() {
      if (metadata_) {
        UnmapViewOfFile(metadata_);
      }
      for (const auto handle : handles_) {
        if (handle) {
          CloseHandle(handle);
        }
      }
    }

    bool create(const vdd::FrameTransportTarget &target, const vdd::OwnerCapability &capability) {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter> adapter;
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
          FAILED(factory->EnumAdapterByLuid(vdd::to_windows_luid(target.adapter_luid), IID_PPV_ARGS(&adapter))) ||
          FAILED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &device_, nullptr, &context_))) {
        return false;
      }
      desc_.Width = target.width;
      desc_.Height = target.height;
      desc_.MipLevels = 1;
      desc_.ArraySize = 1;
      desc_.Format = static_cast<DXGI_FORMAT>(target.format);
      desc_.SampleDesc.Count = 1;
      desc_.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      desc_.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
      for (std::size_t slot = 0; slot < vdd::kFrameRingSlotCount; ++slot) {
        ComPtr<IDXGIResource1> resource;
        if (FAILED(device_->CreateTexture2D(&desc_, nullptr, &textures_[slot])) || FAILED(textures_[slot].As(&mutexes_[slot])) ||
            FAILED(textures_[slot].As(&resource)) ||
            FAILED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handles_[slot]))) {
          return false;
        }
      }
      handles_[4] = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, vdd::kFrameRingMetadataBytes, nullptr);
      handles_[5] = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!handles_[4] || !handles_[5]) {
        return false;
      }
      metadata_ = static_cast<vdd::FrameRingMetadata *>(
        MapViewOfFile(handles_[4], FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, vdd::kFrameRingMetadataBytes)
      );
      if (!metadata_) {
        return false;
      }
      vdd::FrameRingMetadata header {};
      header.client_cookie = 1;
      std::memcpy(metadata_, &header, sizeof(header));

      request_.lease_id = target.lease_id;
      request_.display_id = target.display_id;
      request_.display_generation = target.display_generation;
      request_.client_cookie = 1;
      request_.owner_capability = capability;
      request_.adapter_luid = target.adapter_luid;
      request_.width = target.width;
      request_.height = target.height;
      request_.format = target.format;
      request_.color_space = target.color_space;

      const auto driver = OpenProcess(PROCESS_DUP_HANDLE, FALSE, target.driver_process_id);
      if (!driver) {
        std::cerr << "cannot open driver process " << target.driver_process_id << " error=" << GetLastError() << '\n';
        return false;
      }
      std::array<std::uint64_t, 6> remote {};
      bool transferred = true;
      for (std::size_t i = 0; i < handles_.size() && transferred; ++i) {
        HANDLE duplicate {};
        transferred = DuplicateHandle(GetCurrentProcess(), handles_[i], driver, &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS);
        remote[i] = reinterpret_cast<std::uintptr_t>(duplicate);
      }
      if (!transferred) {
        std::cerr << "cannot duplicate ring handles into the driver error=" << GetLastError() << '\n';
        for (const auto handle : remote) {
          if (handle) {
            DuplicateHandle(driver, reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(handle)), nullptr, nullptr, 0, FALSE,
                            DUPLICATE_CLOSE_SOURCE);
          }
        }
      }
      CloseHandle(driver);
      std::copy_n(remote.begin(), 4, request_.texture_handles.begin());
      request_.metadata_handle = remote[4];
      request_.event_handle = remote[5];
      return transferred;
    }

    bool register_with(vdd::WindowsControlTransport &transport) {
      vdd::FrameRingReply reply {};
      std::size_t returned {};
      std::uint32_t error {};
      if (!transport.ioctl(vdd::kIoctlRegisterFrameRing, &request_, sizeof(request_), &reply, sizeof(reply), returned, error) ||
          returned != sizeof(reply) || !vdd::valid_frame_ring_reply(reply, request_)) {
        std::cerr << "ring registration failed error=" << error << '\n';
        return false;
      }
      return true;
    }

    bool save_first_frame(const std::string &path, const std::chrono::seconds timeout) {
      const auto deadline = Clock::now() + timeout;
      while (Clock::now() < deadline) {
        (void) WaitForSingleObject(handles_[5], 100);
        for (std::size_t slot = 0; slot < vdd::kFrameRingSlotCount; ++slot) {
          if (mutexes_[slot]->AcquireSync(1, 0) != S_OK) {
            continue;
          }
          const bool saved = metadata_->slots[slot].sequence != 0 && save(textures_[slot].Get(), path);
          mutexes_[slot]->ReleaseSync(0);
          return saved;
        }
      }
      return false;
    }

  private:
    bool save(ID3D11Texture2D *texture, const std::string &path) {
      auto desc = desc_;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.MiscFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Texture2D> staging;
      D3D11_MAPPED_SUBRESOURCE mapped {};
      if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM || FAILED(device_->CreateTexture2D(&desc, nullptr, &staging))) {
        return false;
      }
      context_->CopyResource(staging.Get(), texture);
      if (FAILED(context_->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
      }
      BITMAPFILEHEADER file_header {};
      BITMAPINFOHEADER info {};
      const auto row_bytes = desc.Width * 4;
      file_header.bfType = 0x4D42;
      file_header.bfOffBits = sizeof(file_header) + sizeof(info);
      file_header.bfSize = file_header.bfOffBits + row_bytes * desc.Height;
      info.biSize = sizeof(info);
      info.biWidth = static_cast<LONG>(desc.Width);
      info.biHeight = -static_cast<LONG>(desc.Height);
      info.biPlanes = 1;
      info.biBitCount = 32;
      std::ofstream file {path, std::ios::binary};
      file.write(reinterpret_cast<const char *>(&file_header), sizeof(file_header));
      file.write(reinterpret_cast<const char *>(&info), sizeof(info));
      std::uint64_t lit_pixels {};
      for (UINT y = 0; y < desc.Height; ++y) {
        const auto *row = static_cast<const std::uint8_t *>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
        file.write(reinterpret_cast<const char *>(row), row_bytes);
        for (UINT x = 0; x < desc.Width; ++x) {
          lit_pixels += row[x * 4] || row[x * 4 + 1] || row[x * 4 + 2];
        }
      }
      context_->Unmap(staging.Get(), 0);
      stage("frame") << desc.Width << 'x' << desc.Height << ", " << lit_pixels << " non-black pixels -> " << path << std::endl;
      return file.good();
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    D3D11_TEXTURE2D_DESC desc_ {};
    std::array<ComPtr<ID3D11Texture2D>, vdd::kFrameRingSlotCount> textures_;
    std::array<ComPtr<IDXGIKeyedMutex>, vdd::kFrameRingSlotCount> mutexes_;
    std::array<HANDLE, 6> handles_ {};
    vdd::FrameRingMetadata *metadata_ {};
    vdd::FrameRingRegisterRequest request_ {};
  };

  int stream_session(rds::PipeStream &pipe, ProviderState &state, const std::uint32_t width, const std::uint32_t height, const std::string &path) {
    if (!wait_until(state, std::chrono::seconds {20}, [&]() { return state.session.has_value(); })) {
      std::cerr << "Windows created no session\n";
      return 1;
    }
    std::uint32_t session_id {};
    {
      std::lock_guard lock {state.mutex};
      session_id = *state.session;
    }

    vdd::WindowsControlOpenResult device;
    const auto device_deadline = Clock::now() + std::chrono::seconds {15};
    while (!(device = vdd::open_remote_session_device(session_id)).ok()) {
      if (Clock::now() > device_deadline) {
        std::cerr << "no display device for session " << session_id << " error=" << device.native_error << '\n';
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }
    std::wcout << L"display device: " << device.device_path << std::endl;

    vdd::ControlClient client {*device.transport};
    if (const auto adapter = first_hardware_adapter()) {
      vdd::SetRenderAdapterRequest request {};
      request.adapter_luid = vdd::from_windows_luid(*adapter);
      stage("render adapter") << vdd::to_string(client.set_render_adapter(request).status) << std::endl;
    }

    vdd::CreateTemporaryDisplayOwnedRequest create {};
    create.display.lease_id = vdd::kMinOpaqueLeaseId | (random_value<std::uint64_t>() >> 8u);
    create.display.display_id = random_value<std::uint64_t>() | 1u;
    create.display.width = width;
    create.display.height = height;
    create.display.physical_width_mm = vdd::kDefaultPhysicalWidthMillimeters;
    create.display.physical_height_mm = vdd::kDefaultPhysicalHeightMillimeters;
    create.display.refresh_rate_millihz = 60'000;
    create.display.requested_timeout_ms = vdd::kDefaultLeaseTimeoutMs;
    create.display.flags = vdd::kCreateTemporaryDisplayFlagEphemeralIdentity;
    std::memcpy(create.display.display_name, "Windows Session", sizeof("Windows Session"));
    for (auto &byte : create.owner_capability.bytes) {
      byte = random_value<std::uint8_t>();
    }
    const auto create_deadline = Clock::now() + std::chrono::seconds {10};
    for (;;) {
      const auto created = client.create_temporary_display_owned(create);
      if (created.ok()) {
        stage("display") << "created, target " << created.value.target_id << std::endl;
        break;
      }
      if (Clock::now() > create_deadline) {
        std::cerr << "display creation failed error=" << created.native_error << '\n';
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }

    std::jthread feeder {[&](const std::stop_token stop) {
      vdd::LeaseRequest lease {};
      lease.lease_id = create.display.lease_id;
      lease.requested_timeout_ms = vdd::kDefaultLeaseTimeoutMs;
      while (!stop.stop_requested()) {
        (void) client.feed_lease(lease);
        for (int i = 0; i < 30 && !stop.stop_requested(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds {100});
        }
      }
    }};

    vdd::FrameTransportTargetRequest target_request {};
    target_request.lease_id = create.display.lease_id;
    target_request.display_id = create.display.display_id;
    target_request.owner_capability = create.owner_capability;
    vdd::ControlResult<vdd::FrameTransportTarget> target;
    const auto target_deadline = Clock::now() + std::chrono::seconds {15};
    while (!(target = client.query_frame_transport_target(target_request)).ok()) {
      if (Clock::now() > target_deadline) {
        std::cerr << "session never drew a frame error=" << target.native_error << '\n';
        return 1;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }
    stage("target") << target.value.width << 'x' << target.value.height << " format " << target.value.format << " driver pid "
                    << target.value.driver_process_id << std::endl;

    // The logon screen may already be still; the driver has to hand over its last image.
    std::this_thread::sleep_for(std::chrono::seconds {3});
    Ring ring;
    if (!ring.create(target.value, create.owner_capability) || !ring.register_with(*device.transport)) {
      return 1;
    }
    if (!ring.save_first_frame(path, std::chrono::seconds {5})) {
      std::cerr << "no frame arrived in the ring\n";
      return 1;
    }
    if (!wait_until(state, std::chrono::seconds {15}, [&]() { return state.input.has_value(); }) || *state.input == 0) {
      std::cerr << "session has no keyboard and mouse\n";
      return 1;
    }
    constexpr std::uint16_t kLeftShift = 0x2A;
    constexpr std::uint16_t kKeyBreak = 1;
    const bool pressed = pipe.write(rds::encode(rds::MessageType::Key, rds::KeyMessage {kLeftShift, 0}));
    std::this_thread::sleep_for(std::chrono::milliseconds {50});
    if (!pressed || !pipe.write(rds::encode(rds::MessageType::Key, rds::KeyMessage {kLeftShift, kKeyBreak}))) {
      std::cerr << "key press was not delivered\n";
      return 1;
    }
    stage("key press") << "sent" << std::endl;

    if (!wait_until(state, std::chrono::seconds {30}, []() { return false; })) {
      std::lock_guard lock {state.mutex};
      if (state.ended) {
        std::cerr << "the session did not survive 30 seconds\n";
        return 1;
      }
    }
    stage("hold") << "30 s survived" << std::endl;
    return 0;
  }
}  // namespace

int run_rds_smoke(const std::uint32_t width, const std::uint32_t height, const std::string &bmp_path) {
  DWORD error {};
  const auto pipe = rds::connect_provider(5000, error);
  if (!pipe) {
    std::cerr << "cannot reach the provider error=" << error << '\n';
    return 1;
  }
  stage("pipe") << "connected to TermService" << std::endl;

  rds::HelloMessage hello {};
  hello.width = width;
  hello.height = height;
  hello.refresh_millihz = 60'000;
  hello.address_family = 2;
  rds::copy_text(hello.client_name, u"rds-smoke");
  rds::copy_text(hello.client_address, u"127.0.0.1");
  if (!pipe->write(rds::encode(rds::MessageType::Hello, hello))) {
    std::cerr << "hello was not delivered\n";
    return 1;
  }

  ProviderState state;
  std::thread reader {[&]() { read_messages(*pipe, state); }};
  const auto result = stream_session(*pipe, state, width, height, bmp_path);
  (void) pipe->write(rds::encode(rds::MessageType::Bye));
  std::this_thread::sleep_for(std::chrono::seconds {1}); // let TermService's closing messages print
  pipe->close();
  reader.join();
  stage("result") << (result == 0 ? "PASS" : "FAIL") << std::endl;
  return result;
}
