#include <node_api.h>

#include "mgpu_phase1/electron_import_request.hpp"
#include "mgpu_phase1/physical_adapter_selection.hpp"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

namespace phase1 = renodx::addons::dlss5::mgpu_phase1;

// Local verification addon, not the product host. Creates only real driver
// allocations. It never represents these as scene or inference inputs.
napi_value CreateExport(napi_env env, napi_callback_info callback_info) {
  std::size_t argc = 1;
  napi_value arguments[1]{};
  std::uint32_t format = 0;
  if (napi_get_cb_info(env, callback_info, &argc, arguments, nullptr, nullptr) != napi_ok || argc != 1
      || napi_get_value_uint32(env, arguments[0], &format) != napi_ok) return nullptr;
  if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
    napi_throw_range_error(env, nullptr, "Unsupported verification format");
    return nullptr;
  }
  const auto inventory = phase1::EnumeratePhysicalNvidiaAdapters();
  const phase1::PhysicalAdapter* display = nullptr;
  if (SUCCEEDED(inventory.result)) {
    for (const auto& candidate : inventory.adapters) {
      for (UINT index = 0;; ++index) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        if (candidate.adapter->EnumOutputs(index, &output) == DXGI_ERROR_NOT_FOUND) break;
        if (!output) break;
        DXGI_OUTPUT_DESC description{};
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (SUCCEEDED(output->GetDesc(&description)) && description.AttachedToDesktop
            && GetMonitorInfoW(description.Monitor, &monitor) && (monitor.dwFlags & MONITORINFOF_PRIMARY)) display = &candidate;
      }
    }
  }
  if (display == nullptr) {
    napi_throw_error(env, nullptr, "No actual primary-monitor NVIDIA adapter");
    return nullptr;
  }
  Microsoft::WRL::ComPtr<ID3D12Device> device;
  Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
  Microsoft::WRL::ComPtr<ID3D12Fence> producer;
  Microsoft::WRL::ComPtr<ID3D12Resource> source;
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  const D3D12_HEAP_PROPERTIES heap{.Type = D3D12_HEAP_TYPE_DEFAULT, .CreationNodeMask = 1, .VisibleNodeMask = 1};
  D3D12_RESOURCE_DESC description{};
  description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  description.Width = 16;
  description.Height = 16;
  description.DepthOrArraySize = 1;
  description.MipLevels = 1;
  description.Format = static_cast<DXGI_FORMAT>(format);
  description.SampleDesc.Count = 1;
  if (FAILED(D3D12CreateDevice(display->adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))
      || FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)))
      || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&producer)))
      || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&source)))
      || FAILED(queue->Signal(producer.Get(), 1))) {
    napi_throw_error(env, nullptr, "Actual D3D12 resource setup failed");
    return nullptr;
  }
  HRESULT result = E_FAIL;
  auto owner = phase1::ElectronTextureFrame::Submit(queue.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                    producer.Get(), 1, 1, 16 * 1024 * 1024, &result);
  if (!owner || FAILED(result)) {
    napi_throw_error(env, nullptr, "Actual texture export failed");
    return nullptr;
  }
  phase1::ElectronTextureInfo info;
  const auto started = GetTickCount64();
  do {
    result = owner->GetCompletedTexture(&info);
    if (result == S_FALSE) Sleep(1);
  } while (result == S_FALSE && GetTickCount64() - started < 5000);
  if (result != S_OK) {
    napi_throw_error(env, nullptr, "Actual texture copy did not complete");
    return nullptr;
  }
  napi_value request = nullptr;
  const phase1::ElectronColorSpace color{
      "bt709", format == DXGI_FORMAT_R16G16B16A16_FLOAT ? "scrgb-linear-80-nits" : "srgb", "rgb", "full"};
  if (phase1::CreateElectronImportRequest(env, owner, color, &request, &result) != napi_ok || result != S_OK || request == nullptr) {
    napi_throw_error(env, nullptr, "Node-API import request failed");
    return nullptr;
  }
  // The only native owner after return is the actual JavaScript callback.
  return request;
}

napi_value HandleIsOpen(napi_env env, napi_callback_info callback_info) {
  std::size_t argc = 1, length = 0;
  napi_value arguments[1]{};
  void* bytes = nullptr;
  if (napi_get_cb_info(env, callback_info, &argc, arguments, nullptr, nullptr) != napi_ok || argc != 1
      || napi_get_buffer_info(env, arguments[0], &bytes, &length) != napi_ok || length != sizeof(HANDLE)) return nullptr;
  HANDLE handle = nullptr, duplicate = nullptr;
  std::memcpy(&handle, bytes, sizeof(handle));
  const bool valid = DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE;
  if (valid) CloseHandle(duplicate);
  napi_value result = nullptr;
  if (napi_get_boolean(env, valid, &result) != napi_ok) return nullptr;
  return result;
}

NAPI_MODULE_INIT() {
  const napi_property_descriptor methods[]{
      {"createExport", nullptr, CreateExport, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"handleIsOpen", nullptr, HandleIsOpen, nullptr, nullptr, nullptr, napi_default, nullptr}};
  if (napi_define_properties(env, exports, std::size(methods), methods) != napi_ok) return nullptr;
  return exports;
}
