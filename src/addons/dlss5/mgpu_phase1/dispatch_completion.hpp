/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstdint>

#include "../gpu_lease.hpp"
#include "queue_dispatch.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

enum class DispatchCompletionState : std::uint8_t {
  UNPROVEN,
  PENDING,
  COMPLETED,
  TERMINAL_DISCARD,
};

// Owns only the two completion fences, not the submitted resources/allocators.
// Their carrier must retain all storage and establish complete use coverage.
// A failed dispatch cannot acquire this proof: partial work stays retained for
// a separate, verified recovery/teardown path, never a timeout or CPU signal.
class DispatchCompletion {
 public:
  DispatchCompletion() = default;

  // Capture while the caller still owns the receipt's native fence pointers.
  // The receipt comes from DispatchClosedSegments, not an inferred/CPU signal.
  // Generation matching prevents attaching a proof to a different recording.
  [[nodiscard]] static DispatchCompletion FromQueuedReceipt(
      const DispatchReceipt& receipt, std::uint64_t recording_generation) {
    if (recording_generation == 0 || receipt.recording_generation != recording_generation
        || receipt.status != DispatchStatus::QUEUED || receipt.error != DispatchError::NONE
        || FAILED(receipt.result) || receipt.stage != DispatchStage::PRIMARY_COMPLETION_SIGNAL
        || receipt.api_calls_attempted != 8 || receipt.api_calls_completed != 8
        || receipt.primary_completed.fence == nullptr || receipt.secondary_completed.fence == nullptr
        || receipt.primary_completed.fence == receipt.secondary_completed.fence
        || receipt.primary_completed.value == 0 || receipt.primary_completed.value == UINT64_MAX
        || receipt.secondary_completed.value == 0 || receipt.secondary_completed.value == UINT64_MAX) {
      return {};
    }
    DispatchCompletion proof;
    proof.primary_fence_ = FenceRef(receipt.primary_completed.fence);
    proof.secondary_fence_ = FenceRef(receipt.secondary_completed.fence);
    proof.primary_value_ = receipt.primary_completed.value;
    proof.secondary_value_ = receipt.secondary_completed.value;
    return proof;
  }

  // Both endpoints are polled. Removal of one adapter does not prove that the
  // other adapter stopped touching shared storage. Discard is terminal only
  // once each endpoint independently completed or reports its device removed.
  // This is deliberately stricter than QueryGpuLease's first-removed return.
  [[nodiscard]] DispatchCompletionState Query() const {
    if (primary_fence_.empty() || secondary_fence_.empty()) return DispatchCompletionState::UNPROVEN;
    const std::uint64_t primary_completed = primary_fence_->GetCompletedValue();
    const std::uint64_t secondary_completed = secondary_fence_->GetCompletedValue();
    const bool primary_removed = primary_completed == UINT64_MAX;
    const bool secondary_removed = secondary_completed == UINT64_MAX;
    if ((!primary_removed && primary_completed < primary_value_)
        || (!secondary_removed && secondary_completed < secondary_value_)) {
      return DispatchCompletionState::PENDING;
    }
    if (primary_removed || secondary_removed) return DispatchCompletionState::TERMINAL_DISCARD;
    return DispatchCompletionState::COMPLETED;
  }

 private:
  FenceRef primary_fence_;
  FenceRef secondary_fence_;
  std::uint64_t primary_value_ = 0;
  std::uint64_t secondary_value_ = 0;
};

}  // namespace renodx::addons::dlss5::mgpu_phase1
