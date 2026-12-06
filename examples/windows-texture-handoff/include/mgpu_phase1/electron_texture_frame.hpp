/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string_view>

namespace renodx::addons::dlss5::mgpu_phase1 {

// Main-process NT handle bytes, matching Electron SharedTextureHandle.ntHandle.
// These bytes are not a cross-process handle or a serialized ownership token.
struct ElectronTextureInfo {
  std::array<std::byte, sizeof(HANDLE)> nt_handle{};
  std::string_view pixel_format;
  unsigned width = 0;
  unsigned height = 0;
  std::uint64_t frame_id = 0;
};

// Export the finished scene-color surface, not the private NR-encoded tensor
// surface or a whole BrowserWindow containing controls. This owner performs
// only a GPU copy. It does not infer color space, manufacture guides, load NGX,
// render UI, or claim Electron's sharedTexture API exists in a given package.
// The main-process addon must retain this shared owner until Electron invokes
// allReferencesReleased. A resolved sendSharedTexture promise is insufficient.
class ElectronTextureFrame {
 public:
  [[nodiscard]] static std::shared_ptr<ElectronTextureFrame> Submit(
      ID3D12CommandQueue* queue, ID3D12Resource* scene_color,
      D3D12_RESOURCE_STATES source_state, ID3D12Fence* producer_fence,
      UINT64 producer_value, std::uint64_t frame_id,
      std::uint64_t maximum_bytes_per_allocation, HRESULT* result) {
    if (result == nullptr) return {};
    *result = E_INVALIDARG;
    if (queue == nullptr || scene_color == nullptr || producer_fence == nullptr
        || producer_value == 0 || producer_value == UINT64_MAX || frame_id == 0 || maximum_bytes_per_allocation == 0
        || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return {};
    const auto description = scene_color->GetDesc();
    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
        || description.Width == 0 || description.Width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
        || description.Height == 0 || description.Height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION
        || description.DepthOrArraySize != 1 || description.MipLevels != 1
        || description.SampleDesc.Count != 1 || description.SampleDesc.Quality != 0) return {};
    std::string_view pixel_format;
    switch (description.Format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM:     pixel_format = "rgba"; break;
      case DXGI_FORMAT_B8G8R8A8_UNORM:     pixel_format = "bgra"; break;
      case DXGI_FORMAT_R16G16B16A16_FLOAT: pixel_format = "rgbaf16"; break;
      default:                             return {};
    }
    auto owner = std::shared_ptr<ElectronTextureFrame>(new ElectronTextureFrame());
    auto& state = *owner->state_;
    *result = queue->GetDevice(IID_PPV_ARGS(state.device.GetAddressOf()));
    if (FAILED(*result)) return {};
    if (state.device->GetNodeCount() != 1) {
      *result = E_INVALIDARG;
      return {};
    }
    Microsoft::WRL::ComPtr<IUnknown> queue_identity;
    *result = state.device.As(&queue_identity);
    if (FAILED(*result)) return {};
    for (ID3D12DeviceChild* child : {static_cast<ID3D12DeviceChild*>(scene_color), static_cast<ID3D12DeviceChild*>(producer_fence)}) {
      Microsoft::WRL::ComPtr<ID3D12Device> actual;
      Microsoft::WRL::ComPtr<IUnknown> actual_identity;
      *result = child->GetDevice(IID_PPV_ARGS(actual.GetAddressOf()));
      if (FAILED(*result)) return {};
      *result = actual.As(&actual_identity);
      if (FAILED(*result)) return {};
      if (actual_identity != queue_identity) {
        *result = E_INVALIDARG;
        return {};
      }
    }
    if (producer_fence->GetCompletedValue() == UINT64_MAX) {
      *result = DXGI_ERROR_DEVICE_REMOVED;
      return {};
    }
    state.queue = queue;
    state.source = scene_color;
    state.producer = producer_fence;
    state.info = {.pixel_format = pixel_format,
                  .width = static_cast<unsigned>(description.Width),
                  .height = description.Height,
                  .frame_id = frame_id};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;
    auto shared_description = description;
    shared_description.Alignment = 0;
    shared_description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // D3D11's shared-texture contract requires a render-target-capable,
    // shader-readable surface. A copy-only D3D12 surface fails its import.
    shared_description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    const auto allocation = state.device->GetResourceAllocationInfo(0, 1, &shared_description);
    if (allocation.SizeInBytes == 0 || allocation.SizeInBytes == UINT64_MAX || allocation.SizeInBytes > maximum_bytes_per_allocation) {
      *result = E_OUTOFMEMORY;
      return {};
    }
    *result = state.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &shared_description,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(state.shared.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = state.device->CreateSharedHandle(state.shared.Get(), nullptr, GENERIC_ALL, nullptr, &state.handle);
    if (FAILED(*result)) return {};
    std::memcpy(state.info.nt_handle.data(), &state.handle, sizeof(state.handle));
    *result = state.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(state.allocator.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = state.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, state.allocator.Get(), nullptr, IID_PPV_ARGS(state.commands.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = state.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(state.completed.GetAddressOf()));
    if (FAILED(*result)) return {};
    D3D12_RESOURCE_BARRIER source_barrier{};
    source_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    source_barrier.Transition = {scene_color, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, source_state, D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) state.commands->ResourceBarrier(1, &source_barrier);
    state.commands->CopyResource(state.shared.Get(), scene_color);
    if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
      source_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      source_barrier.Transition.StateAfter = source_state;
      state.commands->ResourceBarrier(1, &source_barrier);
    }
    D3D12_RESOURCE_BARRIER exported_barrier{};
    exported_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    exported_barrier.Transition = {state.shared.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                   D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
    state.commands->ResourceBarrier(1, &exported_barrier);
    *result = state.commands->Close();
    if (FAILED(*result)) return {};
    *result = queue->Wait(producer_fence, producer_value);
    if (FAILED(*result)) return {};
    ID3D12CommandList* lists[]{state.commands.Get()};
    state.queued = true;
    queue->ExecuteCommandLists(1, lists);
    *result = queue->Signal(state.completed.Get(), 1);
    if (FAILED(*result)) {
      state.unproven = true;
      return {};
    }
    return owner;
  }

  ~ElectronTextureFrame() {
    if (!state_->queued) return;
    // Do not destroy an allocator, source, or destination while queued work
    // may still reference it. Preserve an uncertain generation for teardown.
    if (state_->unproven) {
      state_.release();
      return;
    }
    if (state_->completed->GetCompletedValue() < 1) {
      state_->completion_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (state_->completion_event == nullptr) {
        state_.release();
        return;
      }
      const auto armed = state_->completed->SetEventOnCompletion(1, state_->completion_event);
      const auto waited = SUCCEEDED(armed) ? WaitForSingleObject(state_->completion_event, 10000) : WAIT_FAILED;
      // Keep an armed event alive with an uncertain queued generation too.
      // It must not be closed/reused while the fence can still signal it.
      if (waited != WAIT_OBJECT_0) state_.release();
    }
  }

  // S_FALSE is pending, not a publishable handle. The consumer must supply the
  // true colorSpace separately; pixelFormat does not encode transfer/gamut.
  [[nodiscard]] HRESULT GetCompletedTexture(ElectronTextureInfo* info) const {
    if (info == nullptr) return E_INVALIDARG;
    *info = {};
    if (state_->unproven) return E_FAIL;
    const auto completed = state_->completed->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed < 1) return S_FALSE;
    *info = state_->info;
    return S_OK;
  }

  ElectronTextureFrame(const ElectronTextureFrame&) = delete;
  ElectronTextureFrame& operator=(const ElectronTextureFrame&) = delete;

 private:
  struct State {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    Microsoft::WRL::ComPtr<ID3D12Resource> shared;
    Microsoft::WRL::ComPtr<ID3D12Fence> producer;
    Microsoft::WRL::ComPtr<ID3D12Fence> completed;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> commands;
    ElectronTextureInfo info;
    HANDLE handle = nullptr;
    HANDLE completion_event = nullptr;
    bool queued = false;
    bool unproven = false;
    ~State() {
      if (completion_event != nullptr) CloseHandle(completion_event);
      if (handle != nullptr) CloseHandle(handle);
    }
  };
  ElectronTextureFrame() : state_(std::make_unique<State>()) {}
  std::unique_ptr<State> state_;
};
}  // namespace renodx::addons::dlss5::mgpu_phase1
