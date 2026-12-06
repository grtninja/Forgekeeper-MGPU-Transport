/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <memory>

#include "../submission_tracker.hpp"
#include "phase1_contract.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

// Inputs must be verified native resource/list aliases.
// One directional, one-recording transport for an actual texture pair. Two
// instances form the producer->secondary input and secondary->primary output
// paths. No host readback, CPU staging copy, queue submission or wait occurs.
// Queue ordering comes from the native fence binding/segment dispatcher.
//
// Reuses Bridge's shared heap + two placed buffer views. The 2026-11-08 lab
// established real shared cross-adapter access, but this source is not a claim
// that every NR format/guide or this new recording path was hardware validated.
class TextureTransport {
 public:
  [[nodiscard]] static std::shared_ptr<TextureTransport> Create(
      ID3D12Resource* source_texture, ID3D12Resource* destination_texture,
      std::uint64_t maximum_allocation_bytes, HRESULT* result) {
    if (result == nullptr) return {};
    *result = E_INVALIDARG;
    if (source_texture == nullptr || destination_texture == nullptr || maximum_allocation_bytes == 0) return {};
    const auto source_desc = source_texture->GetDesc();
    const auto destination_desc = destination_texture->GetDesc();
    // Other planes, arrays, mips, MSAA and format conversion need explicit
    // transfer contracts. Do not silently copy only their first subresource.
    const auto supported = [](const D3D12_RESOURCE_DESC& desc) {
      return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
             && desc.Width != 0 && desc.Height != 0 && desc.DepthOrArraySize == 1
             && desc.MipLevels == 1 && desc.SampleDesc.Count == 1
             && desc.SampleDesc.Quality == 0 && desc.Format != DXGI_FORMAT_UNKNOWN;
    };
    if (!supported(source_desc) || !supported(destination_desc)
        || source_desc.Width != destination_desc.Width || source_desc.Height != destination_desc.Height
        || source_desc.Format != destination_desc.Format) return {};
    auto transport = std::shared_ptr<TextureTransport>(new TextureTransport());
    transport->source_texture_ = source_texture;
    transport->destination_texture_ = destination_texture;
    *result = source_texture->GetDevice(IID_PPV_ARGS(transport->source_device_.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = destination_texture->GetDevice(IID_PPV_ARGS(transport->destination_device_.GetAddressOf()));
    if (FAILED(*result)) return {};
    if (transport->source_device_->GetNodeCount() != 1 || transport->destination_device_->GetNodeCount() != 1) {
      *result = E_INVALIDARG;
      return {};
    }
    *result = transport->source_device_.As(&transport->source_identity_);
    if (FAILED(*result)) return {};
    *result = transport->destination_device_.As(&transport->destination_identity_);
    if (FAILED(*result)) return {};
    if (transport->source_identity_ == transport->destination_identity_
        || SameLuid(transport->source_device_->GetAdapterLuid(), transport->destination_device_->GetAdapterLuid())) {
      *result = E_INVALIDARG;
      return {};
    }
    D3D12_FEATURE_DATA_FORMAT_INFO format_info{.Format = source_desc.Format};
    *result = transport->source_device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format_info, sizeof(format_info));
    if (FAILED(*result)) return {};
    if (format_info.PlaneCount != 1) {
      *result = E_INVALIDARG;
      return {};
    }
    *result = transport->destination_device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format_info, sizeof(format_info));
    if (FAILED(*result)) return {};
    if (format_info.PlaneCount != 1) {
      *result = E_INVALIDARG;
      return {};
    }
    UINT source_rows = 0;
    UINT destination_rows = 0;
    UINT64 source_row_bytes = 0;
    UINT64 destination_row_bytes = 0;
    UINT64 source_total = 0;
    UINT64 destination_total = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT destination_footprint{};
    transport->source_device_->GetCopyableFootprints(&source_desc, 0, 1, 0, &transport->footprint_, &source_rows, &source_row_bytes, &source_total);
    transport->destination_device_->GetCopyableFootprints(&destination_desc, 0, 1, 0, &destination_footprint, &destination_rows, &destination_row_bytes, &destination_total);
    const auto& source_layout = transport->footprint_.Footprint;
    const auto& destination_layout = destination_footprint.Footprint;
    if (source_total == 0 || source_total == UINT64_MAX || source_total > maximum_allocation_bytes
        || source_total != destination_total || source_rows == 0 || source_rows != destination_rows
        || source_row_bytes == 0 || source_row_bytes != destination_row_bytes
        || transport->footprint_.Offset != destination_footprint.Offset
        || source_layout.Format != destination_layout.Format || source_layout.Width != destination_layout.Width
        || source_layout.Height != destination_layout.Height || source_layout.Depth != destination_layout.Depth
        || source_layout.RowPitch != destination_layout.RowPitch || source_layout.RowPitch < source_row_bytes) {
      *result = E_INVALIDARG;
      return {};
    }
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = source_total;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    const auto source_allocation = transport->source_device_->GetResourceAllocationInfo(0, 1, &buffer_desc);
    const auto destination_allocation = transport->destination_device_->GetResourceAllocationInfo(0, 1, &buffer_desc);
    const auto alignment = std::max(source_allocation.Alignment, destination_allocation.Alignment);
    const auto allocation_size = std::max(source_allocation.SizeInBytes, destination_allocation.SizeInBytes);
    if (source_allocation.SizeInBytes == 0 || destination_allocation.SizeInBytes == 0
        || source_allocation.Alignment == 0 || destination_allocation.Alignment == 0
        || alignment == 0 || (alignment & (alignment - 1)) != 0
        || allocation_size == UINT64_MAX || allocation_size > UINT64_MAX - (alignment - 1)) {
      *result = E_INVALIDARG;
      return {};
    }
    transport->allocation_bytes_ = (allocation_size + alignment - 1) & ~(alignment - 1);
    if (transport->allocation_bytes_ > maximum_allocation_bytes) {
      *result = E_OUTOFMEMORY;
      return {};
    }
    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = transport->allocation_bytes_;
    heap_desc.Alignment = alignment;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Properties.CreationNodeMask = 1;
    heap_desc.Properties.VisibleNodeMask = 1;
    heap_desc.Flags = D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER;
    *result = transport->source_device_->CreateHeap(&heap_desc, IID_PPV_ARGS(transport->source_heap_.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = transport->source_device_->CreatePlacedResource(transport->source_heap_.Get(), 0, &buffer_desc,
                                                              D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                              IID_PPV_ARGS(transport->source_buffer_.GetAddressOf()));
    if (FAILED(*result)) return {};
    struct SharedHandle {
      HANDLE value = nullptr;
      ~SharedHandle() {
        if (value != nullptr && value != INVALID_HANDLE_VALUE) CloseHandle(value);
      }
    } handle;
    *result = transport->source_device_->CreateSharedHandle(transport->source_heap_.Get(), nullptr, GENERIC_ALL, nullptr, &handle.value);
    if (FAILED(*result)) return {};
    if (handle.value == nullptr || handle.value == INVALID_HANDLE_VALUE) {
      *result = E_UNEXPECTED;
      return {};
    }
    *result = transport->destination_device_->OpenSharedHandle(handle.value, IID_PPV_ARGS(transport->destination_heap_.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = transport->destination_device_->CreatePlacedResource(transport->destination_heap_.Get(), 0, &buffer_desc,
                                                                   D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                   IID_PPV_ARGS(transport->destination_buffer_.GetAddressOf()));
    if (FAILED(*result)) return {};
    *result = S_OK;
    return transport;
  }

  // Record on the sealed producer's device before its ready Signal. The known
  // state must come from real recording state, never an inferred COMMON state.
  [[nodiscard]] HRESULT RecordSource(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES known_texture_state) {
    return RecordCopy(list, true, known_texture_state);
  }

  // Record on the receiving device after its queue Wait. Restores the target
  // to its caller-declared state for NR evaluation or the primary decode pass.
  [[nodiscard]] HRESULT RecordDestination(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES known_texture_state) {
    return RecordCopy(list, false, known_texture_state);
  }

 private:
  TextureTransport() = default;

  HRESULT RecordCopy(ID3D12GraphicsCommandList* list, bool source, D3D12_RESOURCE_STATES known_texture_state) {
    if (list == nullptr || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return E_INVALIDARG;
    if ((source && source_recorded_) || (!source && (destination_recorded_ || !source_recorded_))) return E_UNEXPECTED;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    HRESULT result = list->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(result)) return result;
    Microsoft::WRL::ComPtr<IUnknown> identity;
    result = device.As(&identity);
    if (FAILED(result)) return result;
    auto* expected_identity = (source ? source_identity_.Get() : destination_identity_.Get());
    if (identity.Get() != expected_identity) return E_INVALIDARG;
    auto* texture = (source ? source_texture_.Get() : destination_texture_.Get());
    auto* buffer = (source ? source_buffer_.Get() : destination_buffer_.Get());
    auto* heap = (source ? source_heap_.Get() : destination_heap_.Get());
    // Register before mutating the recording. The shared owner itself is used
    // by both device generations so one removed device cannot retire it alone.
    submission::TrackUse(list, this);
    submission::TrackUse(list, texture);
    submission::TrackUse(list, buffer);
    submission::TrackUse(list, heap);
    const auto texture_copy_state = (source ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST);
    const auto buffer_copy_state = (source ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_RESOURCE_BARRIER barriers[2]{};
    UINT barrier_count = 0;
    if (known_texture_state != texture_copy_state) {
      auto& barrier = barriers[barrier_count++];
      barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition.pResource = texture;
      barrier.Transition.Subresource = 0;
      barrier.Transition.StateBefore = known_texture_state;
      barrier.Transition.StateAfter = texture_copy_state;
    }
    auto& buffer_barrier = barriers[barrier_count++];
    buffer_barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    buffer_barrier.Transition.pResource = buffer;
    buffer_barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    buffer_barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    buffer_barrier.Transition.StateAfter = buffer_copy_state;
    list->ResourceBarrier(barrier_count, barriers);
    D3D12_TEXTURE_COPY_LOCATION texture_location{};
    texture_location.pResource = texture;
    texture_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    texture_location.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION buffer_location{};
    buffer_location.pResource = buffer;
    buffer_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    buffer_location.PlacedFootprint = footprint_;
    if (source) {
      list->CopyTextureRegion(&buffer_location, 0, 0, 0, &texture_location, nullptr);
    } else {
      list->CopyTextureRegion(&texture_location, 0, 0, 0, &buffer_location, nullptr);
    }
    for (UINT index = 0; index < barrier_count; ++index) {
      std::swap(barriers[index].Transition.StateBefore, barriers[index].Transition.StateAfter);
    }
    list->ResourceBarrier(barrier_count, barriers);
    if (source) {
      source_recorded_ = true;
    } else {
      destination_recorded_ = true;
    }
    return S_OK;
  }

  // All owners are module-local. The carrier retains this object through both
  // devices' exact completion and until its recordings cannot be replayed.
  Microsoft::WRL::ComPtr<ID3D12Device> source_device_;
  Microsoft::WRL::ComPtr<ID3D12Device> destination_device_;
  Microsoft::WRL::ComPtr<IUnknown> source_identity_;
  Microsoft::WRL::ComPtr<IUnknown> destination_identity_;
  Microsoft::WRL::ComPtr<ID3D12Heap> source_heap_;
  Microsoft::WRL::ComPtr<ID3D12Heap> destination_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> source_texture_;
  Microsoft::WRL::ComPtr<ID3D12Resource> destination_texture_;
  Microsoft::WRL::ComPtr<ID3D12Resource> source_buffer_;
  Microsoft::WRL::ComPtr<ID3D12Resource> destination_buffer_;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_{};
  std::uint64_t allocation_bytes_ = 0;
  bool source_recorded_ = false;
  bool destination_recorded_ = false;
};

}  // namespace renodx::addons::dlss5::mgpu_phase1
