/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>

#include "../gpu_lease.hpp"
#include "phase1_contract.hpp"
#include "queue_dispatch.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

// Native-only seams for creation/identity queries. No queue submission occurs
// during binding. Tests replace every seam; production requires verified native
// aliases and original queue entrypoints from the future carrier/interposer.
struct NativeFenceApi {
  HRESULT (*device_identity)(ID3D12Device*, IUnknown**) noexcept = [](ID3D12Device* device, IUnknown** result) noexcept {
    return device->QueryInterface(IID_PPV_ARGS(result));
  };
  HRESULT (*queue_identity)(ID3D12CommandQueue*, IUnknown**) noexcept = [](ID3D12CommandQueue* queue, IUnknown** result) noexcept {
    return queue->QueryInterface(IID_PPV_ARGS(result));
  };
  HRESULT (*queue_device_identity)(ID3D12CommandQueue*, IUnknown**) noexcept = [](ID3D12CommandQueue* queue, IUnknown** result) noexcept {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    const HRESULT status = queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(status)) return status;
    if (!device) return E_UNEXPECTED;
    return device->QueryInterface(IID_PPV_ARGS(result));
  };
  HRESULT (*fence_device_identity)(ID3D12Fence*, IUnknown**) noexcept = [](ID3D12Fence* fence, IUnknown** result) noexcept {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    const HRESULT status = fence->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
    if (FAILED(status)) return status;
    if (!device) return E_UNEXPECTED;
    return device->QueryInterface(IID_PPV_ARGS(result));
  };
  LUID (*adapter_luid)(ID3D12Device*) noexcept = [](ID3D12Device* device) noexcept { return device->GetAdapterLuid(); };
  D3D12_COMMAND_QUEUE_DESC (*queue_desc)(ID3D12CommandQueue*) noexcept = [](ID3D12CommandQueue* queue) noexcept { return queue->GetDesc(); };
  HRESULT (*create_fence)(ID3D12Device*, UINT64, D3D12_FENCE_FLAGS, ID3D12Fence**) noexcept = [](ID3D12Device* device, UINT64 value, D3D12_FENCE_FLAGS flags, ID3D12Fence** result) noexcept {
    return device->CreateFence(value, flags, IID_PPV_ARGS(result));
  };
  HRESULT (*create_shared_handle)(ID3D12Device*, ID3D12Fence*, HANDLE*) noexcept = [](ID3D12Device* device, ID3D12Fence* fence, HANDLE* result) noexcept {
    return device->CreateSharedHandle(fence, nullptr, GENERIC_ALL, nullptr, result);
  };
  HRESULT (*open_shared_fence)(ID3D12Device*, HANDLE, ID3D12Fence**) noexcept = [](ID3D12Device* device, HANDLE handle, ID3D12Fence** result) noexcept {
    return device->OpenSharedHandle(handle, IID_PPV_ARGS(result));
  };
  BOOL (*close_handle)(HANDLE) noexcept = [](HANDLE handle) noexcept { return CloseHandle(handle); };
};

struct NativeDeviceQueue {
  ID3D12Device* device = nullptr;
  NativeQueueEndpoint endpoint;
  LUID expected_adapter{};
  std::uint64_t device_generation = 0;
};

struct DeviceGenerations {
  std::uint64_t primary = 0;
  std::uint64_t secondary = 0;
};

enum class FenceBindingError : std::uint8_t {
  NONE,
  INVALID_INPUT,
  UNVERIFIED_NATIVE_ALIASES,
  IDENTITY_QUERY_FAILED,
  DEVICE_IDENTITY_MISMATCH,
  ADAPTER_MISMATCH,
  UNSUPPORTED_QUEUE,
  FENCE_CREATION_FAILED,
  HANDLE_CREATION_FAILED,
  FENCE_OPEN_FAILED,
  FENCE_DEVICE_MISMATCH,
  INVALID_GATE,
  STALE_DEVICE_GENERATION,
  VALUE_EXHAUSTED,
  FAULTED_BINDING,
};

struct FenceBindingReport {
  FenceBindingError error = FenceBindingError::NONE;
  HRESULT result = S_OK;
  LUID primary_adapter{};
  LUID secondary_adapter{};
};

// The counter belongs to one owner, is never reset, and must be protected by
// its dispatch gate. UINT64_MAX is reserved for device removal, not a value.
[[nodiscard]] inline std::optional<std::uint64_t> TryReserveFenceValue(std::uint64_t* last_assigned) {
  if (last_assigned == nullptr || *last_assigned >= UINT64_MAX - 1) return std::nullopt;
  return ++*last_assigned;
}

struct BoundDispatchReceipt {
  FenceBindingError binding_error = FenceBindingError::NONE;
  DispatchReceipt dispatch;
};

// Module-local owner. Keep this shared owner alive with all submitted storage
// until proven completion, including partial enqueue failure. Creation handles
// are scoped; COM identities and both views of each fence remain co-owned.
// This does not install hooks, create devices/queues, or allocate transport.
class NativeFenceBinding {
 public:
  [[nodiscard]] static std::shared_ptr<NativeFenceBinding> Create(
      const NativeDeviceQueue& primary, const NativeDeviceQueue& secondary,
      bool native_aliases_verified, const NativeFenceApi& api, FenceBindingReport* report) {
    if (report == nullptr) return {};
    *report = {};
    if (!native_aliases_verified) {
      report->error = FenceBindingError::UNVERIFIED_NATIVE_ALIASES;
      return {};
    }
    const auto valid_input = [](const NativeDeviceQueue& input) {
      return input.device != nullptr && input.endpoint.queue != nullptr
             && input.endpoint.execute != nullptr && input.endpoint.signal != nullptr && input.endpoint.wait != nullptr
             && input.device_generation != 0;
    };
    if (!valid_input(primary) || !valid_input(secondary)
        || api.device_identity == nullptr || api.queue_identity == nullptr || api.queue_device_identity == nullptr
        || api.fence_device_identity == nullptr || api.adapter_luid == nullptr || api.queue_desc == nullptr
        || api.create_fence == nullptr || api.create_shared_handle == nullptr || api.open_shared_fence == nullptr
        || api.close_handle == nullptr) {
      report->error = FenceBindingError::INVALID_INPUT;
      return {};
    }
    auto binding = std::shared_ptr<NativeFenceBinding>(new NativeFenceBinding());
    const auto capture_identity = [&](const NativeDeviceQueue& input, Microsoft::WRL::ComPtr<IUnknown>* device,
                                      Microsoft::WRL::ComPtr<IUnknown>* queue) {
      report->error = FenceBindingError::IDENTITY_QUERY_FAILED;
      report->result = api.device_identity(input.device, device->GetAddressOf());
      if (FAILED(report->result) || !*device) return false;
      report->result = api.queue_identity(input.endpoint.queue, queue->GetAddressOf());
      if (FAILED(report->result) || !*queue) return false;
      Microsoft::WRL::ComPtr<IUnknown> queue_device;
      report->result = api.queue_device_identity(input.endpoint.queue, queue_device.GetAddressOf());
      if (FAILED(report->result) || !queue_device) return false;
      if (queue_device.Get() != device->Get()) {
        report->error = FenceBindingError::DEVICE_IDENTITY_MISMATCH;
        return false;
      }
      return true;
    };
    if (!capture_identity(primary, &binding->primary_device_, &binding->primary_queue_)
        || !capture_identity(secondary, &binding->secondary_device_, &binding->secondary_queue_)) return {};
    if (binding->primary_device_ == binding->secondary_device_ || binding->primary_queue_ == binding->secondary_queue_) {
      report->error = FenceBindingError::DEVICE_IDENTITY_MISMATCH;
      return {};
    }
    report->primary_adapter = api.adapter_luid(primary.device);
    report->secondary_adapter = api.adapter_luid(secondary.device);
    if (!SameLuid(report->primary_adapter, primary.expected_adapter)
        || !SameLuid(report->secondary_adapter, secondary.expected_adapter)
        || SameLuid(report->primary_adapter, report->secondary_adapter)) {
      report->error = FenceBindingError::ADAPTER_MISMATCH;
      return {};
    }
    const auto primary_desc = api.queue_desc(primary.endpoint.queue);
    const auto secondary_desc = api.queue_desc(secondary.endpoint.queue);
    // The continuation carries host graphics state; a copy/compute primary is
    // not interchangeable. Secondary NR may use a direct or compute queue.
    if (primary_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT
        || (secondary_desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT && secondary_desc.Type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
        || primary_desc.NodeMask > 1 || secondary_desc.NodeMask > 1) {
      report->error = FenceBindingError::UNSUPPORTED_QUEUE;
      return {};
    }
    const auto create_pair = [&](ID3D12Device* signal_device, ID3D12Device* wait_device,
                                 FenceRef* signal_fence, FenceRef* wait_fence) {
      report->error = FenceBindingError::FENCE_CREATION_FAILED;
      report->result = api.create_fence(signal_device, 0,
                                        D3D12_FENCE_FLAG_SHARED | D3D12_FENCE_FLAG_SHARED_CROSS_ADAPTER,
                                        &signal_fence->fence);
      if (FAILED(report->result) || signal_fence->empty()) return false;
      struct ScopedHandle {
        HANDLE value = nullptr;
        BOOL (*close)(HANDLE) noexcept = nullptr;
        ~ScopedHandle() {
          if (value != nullptr && value != INVALID_HANDLE_VALUE) close(value);
        }
      } handle{.close = api.close_handle};
      report->error = FenceBindingError::HANDLE_CREATION_FAILED;
      report->result = api.create_shared_handle(signal_device, signal_fence->fence, &handle.value);
      if (FAILED(report->result) || handle.value == nullptr || handle.value == INVALID_HANDLE_VALUE) return false;
      report->error = FenceBindingError::FENCE_OPEN_FAILED;
      report->result = api.open_shared_fence(wait_device, handle.value, &wait_fence->fence);
      return SUCCEEDED(report->result) && !wait_fence->empty();
    };
    if (!create_pair(primary.device, secondary.device, &binding->producer_on_primary_, &binding->producer_on_secondary_)
        || !create_pair(secondary.device, primary.device, &binding->secondary_on_secondary_, &binding->secondary_on_primary_)) return {};
    report->error = FenceBindingError::FENCE_CREATION_FAILED;
    report->result = api.create_fence(primary.device, 0, D3D12_FENCE_FLAG_NONE, &binding->primary_completed_.fence);
    if (FAILED(report->result) || binding->primary_completed_.empty()) return {};
    const std::array<std::pair<ID3D12Fence*, IUnknown*>, 5> endpoints{{{binding->producer_on_primary_.fence, binding->primary_device_.Get()},
                                                                       {binding->producer_on_secondary_.fence, binding->secondary_device_.Get()},
                                                                       {binding->secondary_on_secondary_.fence, binding->secondary_device_.Get()},
                                                                       {binding->secondary_on_primary_.fence, binding->primary_device_.Get()},
                                                                       {binding->primary_completed_.fence, binding->primary_device_.Get()}}};
    for (std::size_t index = 0; index < endpoints.size(); ++index) {
      const auto& [fence, expected_device] = endpoints[index];
      for (std::size_t previous = 0; previous < index; ++previous) {
        if (fence == endpoints[previous].first) {
          report->error = FenceBindingError::FENCE_DEVICE_MISMATCH;
          return {};
        }
      }
      Microsoft::WRL::ComPtr<IUnknown> actual_device;
      report->error = FenceBindingError::FENCE_DEVICE_MISMATCH;
      report->result = api.fence_device_identity(fence, actual_device.GetAddressOf());
      if (FAILED(report->result) || actual_device.Get() != expected_device) return {};
    }
    binding->primary_ = primary.endpoint;
    binding->secondary_ = secondary.endpoint;
    binding->generations_ = {.primary = primary.device_generation, .secondary = secondary.device_generation};
    report->error = FenceBindingError::NONE;
    report->result = S_OK;
    return binding;
  }

  // All host and offload operations on these queues must acquire this same
  // gate through the future native interposer, not only calls to Dispatch.
  [[nodiscard]] std::unique_lock<std::shared_mutex> AcquireGate() { return std::unique_lock(queue_gate_); }

  [[nodiscard]] BoundDispatchReceipt Dispatch(
      const ClosedSegmentPlan& segments, DispatchEvidence evidence, DeviceGenerations generations,
      const std::unique_lock<std::shared_mutex>& gate, DeferredAdmission* admission,
      const DispatchPreparation* preparation = nullptr) {
    if (!gate.owns_lock() || gate.mutex() != &queue_gate_) {
      return {.binding_error = FenceBindingError::INVALID_GATE};
    }
    if (generations.primary != generations_.primary || generations.secondary != generations_.secondary) {
      return {.binding_error = FenceBindingError::STALE_DEVICE_GENERATION};
    }
    if (faulted_) return {.binding_error = FenceBindingError::FAULTED_BINDING};
    const auto value = TryReserveFenceValue(&last_assigned_);
    if (!value) return {.binding_error = FenceBindingError::VALUE_EXHAUSTED};
    // Reservation and enqueue share one gate acquisition. Even a declined or
    // failed dispatch burns its value. No public reservation can be queued late
    // and rewind a value already assigned to a later submission.
    auto plan = segments;
    plan.producer_ready = {.signaling_endpoint = producer_on_primary_.fence, .waiting_endpoint = producer_on_secondary_.fence, .value = *value};
    plan.secondary_ready = {.signaling_endpoint = secondary_on_secondary_.fence, .waiting_endpoint = secondary_on_primary_.fence, .value = *value};
    plan.primary_completed = {.fence = primary_completed_.fence, .value = *value};
    evidence.shared_fences_and_exclusive_values_verified = true;
    auto receipt = DispatchClosedSegments(primary_, secondary_, plan, evidence, gate, admission, preparation);
    if (receipt.status == DispatchStatus::FAULTED) {
      faulted_ = true;
    }
    return {.dispatch = receipt};
  }

 private:
  NativeFenceBinding() = default;
  std::shared_mutex queue_gate_;
  Microsoft::WRL::ComPtr<IUnknown> primary_device_;
  Microsoft::WRL::ComPtr<IUnknown> secondary_device_;
  Microsoft::WRL::ComPtr<IUnknown> primary_queue_;
  Microsoft::WRL::ComPtr<IUnknown> secondary_queue_;
  FenceRef producer_on_primary_;
  FenceRef producer_on_secondary_;
  FenceRef secondary_on_secondary_;
  FenceRef secondary_on_primary_;
  FenceRef primary_completed_;
  NativeQueueEndpoint primary_;
  NativeQueueEndpoint secondary_;
  DeviceGenerations generations_;
  std::uint64_t last_assigned_ = 0;
  // No recovery/reset API: partial enqueue requires a separate proved teardown.
  bool faulted_ = false;
};

}  // namespace renodx::addons::dlss5::mgpu_phase1
