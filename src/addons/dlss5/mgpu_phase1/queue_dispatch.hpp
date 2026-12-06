/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <d3d12.h>

#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <span>

#include "deferred_admission.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

// These must be the verified native entry points owned by the queue interposer,
// not virtual calls that re-enter its submission gate. This file installs no hook.
struct NativeQueueEndpoint {
  using Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
  using Signal = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
  using Wait = HRESULT(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);

  ID3D12CommandQueue* queue = nullptr;
  Execute execute = nullptr;
  Signal signal = nullptr;
  Wait wait = nullptr;
};

// The two endpoints are views of one shared fence, opened on the two devices.
// Producer-ready and secondary-ready must be distinct shared fence objects.
// Values are exclusively reserved by the caller and must never be rewound.
struct SharedFencePoint {
  ID3D12Fence* signaling_endpoint = nullptr;
  ID3D12Fence* waiting_endpoint = nullptr;
  std::uint64_t value = 0;
};

// A dedicated primary-device fence signaled after the complete continuation.
// Neither ready fence proves that primary consumers have finished.
struct LocalFencePoint {
  ID3D12Fence* fence = nullptr;
  std::uint64_t value = 0;
};

struct ClosedSegmentPlan {
  // Includes preceding host lists followed by the sealed producer prefix.
  std::span<ID3D12CommandList* const> producer;
  // Includes import, feature 18 and export on the secondary device.
  std::span<ID3D12CommandList* const> secondary;
  // Includes return copy, the host continuation and following host lists.
  std::span<ID3D12CommandList* const> continuation;
  SharedFencePoint producer_ready;
  SharedFencePoint secondary_ready;
  LocalFencePoint primary_completed;
  std::uint64_t recording_generation = 0;
};

// Optional exact-use reservation performed only after validated commitment,
// before any native queue operation. It must not submit GPU work or re-enter
// the queue gate. Failure is terminal for the committed plan, never fallback.
struct DispatchPreparation {
  void* context = nullptr;
  bool (*prepare)(void*, const ClosedSegmentPlan&) = nullptr;
};

// Evidence supplied by the future carrier/binder, never inferred from non-null
// pointers. This API remains unregistered until these proofs exist at runtime.
struct DispatchEvidence {
  bool native_entrypoints_verified = false;
  bool all_queue_operations_share_gate = false;
  bool closed_lists_match_queue_devices_and_types = false;
  bool resource_decay_accounted_for = false;
  bool owned_storage_retained_through_completion = false;
  bool exclusive_feature18_owner = false;
  bool shared_fences_and_exclusive_values_verified = false;
};

enum class DispatchStatus : std::uint8_t { DECLINED,
                                           FAULTED,
                                           QUEUED };
enum class DispatchStage : std::uint8_t {
  PREFLIGHT,
  PRODUCER_EXECUTE,
  PRODUCER_SIGNAL,
  SECONDARY_WAIT,
  SECONDARY_EXECUTE,
  SECONDARY_SIGNAL,
  PRIMARY_WAIT,
  CONTINUATION_EXECUTE,
  PRIMARY_COMPLETION_SIGNAL,
  SUBMISSION_PREPARATION,
};
enum class DispatchError : std::uint8_t {
  NONE,
  INVALID_GATE,
  INVALID_ADMISSION,
  INCOMPLETE_EVIDENCE,
  INVALID_PLAN,
  DRIVER_FAILURE,
  CALLBACK_EXCEPTION,
  TRACKING_FAILURE,
};

struct DispatchReceipt {
  DispatchStatus status = DispatchStatus::DECLINED;
  DispatchStage stage = DispatchStage::PREFLIGHT;
  DispatchError error = DispatchError::NONE;
  HRESULT result = S_OK;
  std::uint64_t recording_generation = 0;
  std::uint32_t api_calls_attempted = 0;
  std::uint32_t api_calls_completed = 0;
  // Borrowed until captured by DispatchCompletion; caller retains their owners.
  LocalFencePoint primary_completed;
  LocalFencePoint secondary_completed;
};

// Synchronously enqueues an already sealed plan; it never waits on the CPU or
// proves GPU completion. Caller owns all lists/allocators/resources/fences until
// completion, including partial failure. A fault after commitment is terminal
// for this plan: no inline NR fallback and no continuation consuming absent NR.
//
// The same held gate MUST protect every submission/wait/signal on both native
// queues, including host traffic. It is checked here for ownership only; this
// utility cannot establish global interception or serialize unknown callers.
inline DispatchReceipt DispatchClosedSegments(
    const NativeQueueEndpoint& primary,
    const NativeQueueEndpoint& secondary,
    const ClosedSegmentPlan& plan,
    const DispatchEvidence& evidence,
    const std::unique_lock<std::shared_mutex>& queue_gate,
    DeferredAdmission* admission,
    const DispatchPreparation* preparation = nullptr) {
  DispatchReceipt receipt{.recording_generation = plan.recording_generation};
  if (!queue_gate.owns_lock() || queue_gate.mutex() == nullptr) {
    receipt.error = DispatchError::INVALID_GATE;
    return receipt;
  }
  if (admission == nullptr || admission->state() != DeferredState::kReserved) {
    receipt.error = DispatchError::INVALID_ADMISSION;
    return receipt;
  }
  if (!(evidence.native_entrypoints_verified
        && evidence.all_queue_operations_share_gate
        && evidence.closed_lists_match_queue_devices_and_types
        && evidence.resource_decay_accounted_for
        && evidence.owned_storage_retained_through_completion
        && evidence.exclusive_feature18_owner
        && evidence.shared_fences_and_exclusive_values_verified)) {
    receipt.error = DispatchError::INCOMPLETE_EVIDENCE;
    return receipt;
  }
  const auto valid_queue = [](const NativeQueueEndpoint& endpoint) {
    return endpoint.queue != nullptr && endpoint.execute != nullptr
           && endpoint.signal != nullptr && endpoint.wait != nullptr;
  };
  const auto valid_lists = [](std::span<ID3D12CommandList* const> lists) {
    // Bounded planning cost. Larger batches must be declined before commitment,
    // never truncated, reordered or partially submitted.
    if (lists.empty() || lists.size() > 64) return false;
    for (auto* list : lists) {
      if (list == nullptr) return false;
    }
    return true;
  };
  const auto valid_fence = [](const SharedFencePoint& point) {
    return point.signaling_endpoint != nullptr && point.waiting_endpoint != nullptr
           && point.value != 0 && point.value != UINT64_MAX;
  };
  if (!valid_queue(primary) || !valid_queue(secondary) || primary.queue == secondary.queue
      || !valid_lists(plan.producer) || !valid_lists(plan.secondary) || !valid_lists(plan.continuation)
      || !valid_fence(plan.producer_ready) || !valid_fence(plan.secondary_ready)
      || plan.producer_ready.signaling_endpoint == plan.secondary_ready.waiting_endpoint
      || plan.producer_ready.waiting_endpoint == plan.secondary_ready.signaling_endpoint
      || plan.primary_completed.fence == nullptr
      || plan.primary_completed.value == 0 || plan.primary_completed.value == UINT64_MAX
      || plan.primary_completed.fence == plan.producer_ready.signaling_endpoint
      || plan.primary_completed.fence == plan.secondary_ready.waiting_endpoint
      || plan.primary_completed.fence == plan.secondary_ready.signaling_endpoint
      || (preparation != nullptr && (preparation->context == nullptr || preparation->prepare == nullptr))
      || plan.recording_generation == 0) {
    receipt.error = DispatchError::INVALID_PLAN;
    return receipt;
  }
  if (!admission->Commit()) {
    receipt.error = DispatchError::INVALID_ADMISSION;
    return receipt;
  }

  // Once committed, even the first void Execute call may have queued work.
  // A failing HRESULT/exception cannot prove rollback or permit inline retry.
  receipt.status = DispatchStatus::FAULTED;
  try {
    if (preparation != nullptr) {
      receipt.stage = DispatchStage::SUBMISSION_PREPARATION;
      if (!preparation->prepare(preparation->context, plan)) {
        receipt.error = DispatchError::TRACKING_FAILURE;
        receipt.result = E_FAIL;
        if (!admission->Fail()) receipt.error = DispatchError::INVALID_ADMISSION;
        return receipt;
      }
    }
    receipt.stage = DispatchStage::PRODUCER_EXECUTE;
    ++receipt.api_calls_attempted;
    primary.execute(primary.queue, static_cast<UINT>(plan.producer.size()), plan.producer.data());
    ++receipt.api_calls_completed;

    receipt.stage = DispatchStage::PRODUCER_SIGNAL;
    ++receipt.api_calls_attempted;
    receipt.result = primary.signal(primary.queue, plan.producer_ready.signaling_endpoint, plan.producer_ready.value);
    if (SUCCEEDED(receipt.result)) {
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::SECONDARY_WAIT;
      ++receipt.api_calls_attempted;
      receipt.result = secondary.wait(secondary.queue, plan.producer_ready.waiting_endpoint, plan.producer_ready.value);
    }
    if (SUCCEEDED(receipt.result)) {
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::SECONDARY_EXECUTE;
      ++receipt.api_calls_attempted;
      secondary.execute(secondary.queue, static_cast<UINT>(plan.secondary.size()), plan.secondary.data());
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::SECONDARY_SIGNAL;
      ++receipt.api_calls_attempted;
      receipt.result = secondary.signal(secondary.queue, plan.secondary_ready.signaling_endpoint, plan.secondary_ready.value);
    }
    if (SUCCEEDED(receipt.result)) {
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::PRIMARY_WAIT;
      ++receipt.api_calls_attempted;
      receipt.result = primary.wait(primary.queue, plan.secondary_ready.waiting_endpoint, plan.secondary_ready.value);
    }
    if (SUCCEEDED(receipt.result)) {
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::CONTINUATION_EXECUTE;
      ++receipt.api_calls_attempted;
      primary.execute(primary.queue, static_cast<UINT>(plan.continuation.size()), plan.continuation.data());
      ++receipt.api_calls_completed;
      receipt.stage = DispatchStage::PRIMARY_COMPLETION_SIGNAL;
      ++receipt.api_calls_attempted;
      receipt.result = primary.signal(primary.queue, plan.primary_completed.fence, plan.primary_completed.value);
    }
    if (SUCCEEDED(receipt.result)) {
      ++receipt.api_calls_completed;
      if (admission->Submit()) {
        receipt.primary_completed = plan.primary_completed;
        receipt.secondary_completed = {.fence = plan.secondary_ready.signaling_endpoint, .value = plan.secondary_ready.value};
        receipt.status = DispatchStatus::QUEUED;
        return receipt;
      }
      receipt.error = DispatchError::INVALID_ADMISSION;
      receipt.result = E_UNEXPECTED;
    } else {
      receipt.error = DispatchError::DRIVER_FAILURE;
    }
  } catch (...) {
    receipt.error = DispatchError::CALLBACK_EXCEPTION;
    receipt.result = E_FAIL;
  }
  if (!admission->Fail()) {
    receipt.error = DispatchError::INVALID_ADMISSION;
  }
  return receipt;
}

}  // namespace renodx::addons::dlss5::mgpu_phase1
