#include <d3d11_1.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <cstring>
#include <iostream>

#include "mgpu_phase1/electron_texture_frame.hpp"
#include "mgpu_phase1/physical_adapter_selection.hpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

namespace phase1 = renodx::addons::dlss5::mgpu_phase1;

int main() {
  const auto inventory = phase1::EnumeratePhysicalNvidiaAdapters();
  if (FAILED(inventory.result)) return 2;
  const phase1::PhysicalAdapter* display = nullptr;
  for (const auto& candidate : inventory.adapters) {
    for (UINT index = 0;; ++index) {
      Microsoft::WRL::ComPtr<IDXGIOutput> output;
      if (candidate.adapter->EnumOutputs(index, &output) == DXGI_ERROR_NOT_FOUND) break;
      if (!output) return 3;
      DXGI_OUTPUT_DESC description{};
      if (FAILED(output->GetDesc(&description))) return 4;
      MONITORINFO monitor{sizeof(MONITORINFO)};
      if (description.AttachedToDesktop && GetMonitorInfoW(description.Monitor, &monitor)
          && (monitor.dwFlags & MONITORINFOF_PRIMARY)) {
        if (display != nullptr && display != &candidate) return 5;
        display = &candidate;
      }
    }
  }
  if (display == nullptr) return 6;
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  if (FAILED(D3D12CreateDevice(display->adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return 7;
  Microsoft::WRL::ComPtr<ID3D11Device> d3d11;
  Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
  if (FAILED(D3D11CreateDevice(display->adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                               D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                               &d3d11, nullptr, &context))) return 8;
  Microsoft::WRL::ComPtr<ID3D11Device1> d3d11_1;
  if (FAILED(d3d11.As(&d3d11_1))) return 9;
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
  if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)))) return 10;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> producer_queue;
  if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&producer_queue)))) return 23;
  Microsoft::WRL::ComPtr<ID3D12Fence> producer;
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&producer)))) return 11;
  const std::array formats{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT};
  std::cout << "actual_display_adapter pci=" << display->pci << " luid=" << display->description.AdapterLuid.HighPart
            << ':' << display->description.AdapterLuid.LowPart << '\n';
  unsigned checks = 0;
  for (std::size_t index = 0; index < formats.size(); ++index) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = 16;
    description.Height = 16;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = formats[index];
    description.SampleDesc.Count = 1;
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source)))) return 12;
    // This is a resource/interoperability check using real driver allocations.
    // No game/Sandbox frame or neural-inference input is represented by it.
    HRESULT result = E_FAIL;
    auto owner = phase1::ElectronTextureFrame::Submit(queue.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                      producer.Get(), index + 1, index + 1, 16 * 1024 * 1024, &result);
    if (!owner || FAILED(result)) {
      std::cout << "submit_failed hr=0x" << std::hex << static_cast<unsigned>(result) << '\n';
      return 14;
    }
    phase1::ElectronTextureInfo info;
    info.width = 99;
    info.frame_id = 99;
    if (owner->GetCompletedTexture(&info) != S_FALSE || info.width != 0 || info.frame_id != 0
        || info.nt_handle != std::array<std::byte, sizeof(HANDLE)>{}) return 24;
    ++checks;
    // The copy queue must not publish before the separate producer completes.
    if (FAILED(producer_queue->Signal(producer.Get(), index + 1))) return 13;
    const auto start = GetTickCount64();
    do {
      result = owner->GetCompletedTexture(&info);
      if (result == S_FALSE) Sleep(1);
    } while (result == S_FALSE && GetTickCount64() - start < 5000);
    if (result != S_OK || info.width != 16 || info.height != 16 || info.frame_id != index + 1) return 15;
    ++checks;
    HANDLE handle = nullptr;
    std::memcpy(&handle, info.nt_handle.data(), sizeof(handle));
    Microsoft::WRL::ComPtr<ID3D11Texture2D> imported;
    result = d3d11_1->OpenSharedResource1(handle, IID_PPV_ARGS(&imported));
    if (FAILED(result)) {
      std::cout << "d3d11_import_failed hr=0x" << std::hex << static_cast<unsigned>(result) << '\n';
      return 16;
    }
    D3D11_TEXTURE2D_DESC actual{};
    imported->GetDesc(&actual);
    if (actual.Format != formats[index] || actual.Width != 16 || actual.Height != 16
        || actual.SampleDesc.Count != 1 || actual.ArraySize != 1 || actual.MipLevels != 1) return 17;
    ++checks;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(d3d11->CreateShaderResourceView(imported.Get(), nullptr, &view))) return 25;
    ++checks;
    // Mirrors the required allReferencesReleased ownership boundary, not an
    // Electron callback claim. COM import is released before native export.
    auto retained = owner;
    owner.reset();
    HANDLE still_owned = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &still_owned, 0, FALSE, DUPLICATE_SAME_ACCESS)) return 26;
    CloseHandle(still_owned);
    ++checks;
    view.Reset();
    imported.Reset();
    retained.reset();
    HANDLE unexpected = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &unexpected, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
      CloseHandle(unexpected);
      return 18;
    }
    if (GetLastError() != ERROR_INVALID_HANDLE) return 19;
    ++checks;
    std::cout << "format=" << static_cast<unsigned>(formats[index]) << " pixel_format=" << info.pixel_format
              << " pending_withheld=1 copy_completed=1 d3d11_import=1 shader_view=1 retained_lifetime=1 handle_released=1\n";
    if (phase1::ElectronTextureFrame::Submit(queue.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON,
                                             producer.Get(), 0, 1, 16 * 1024 * 1024, &result)
        || result != E_INVALIDARG) return 20;
    ++checks;
    if (phase1::ElectronTextureFrame::Submit(queue.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON,
                                             producer.Get(), index + 1, 0, 16 * 1024 * 1024, &result)
        || result != E_INVALIDARG) return 21;
    ++checks;
    if (phase1::ElectronTextureFrame::Submit(queue.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON,
                                             producer.Get(), index + 1, index + 1, 1, &result)
        || result != E_OUTOFMEMORY) return 27;
    ++checks;
  }
  std::cout << "checks=" << checks << " neural_evaluations=0 game_frames=0 sandbox_launches=0 device_removed=0x"
            << std::hex << static_cast<unsigned>(device->GetDeviceRemovedReason()) << '\n';
  return SUCCEEDED(device->GetDeviceRemovedReason()) ? 0 : 22;
}
