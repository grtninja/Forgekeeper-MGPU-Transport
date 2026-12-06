/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "../submission_tracker.hpp"
#include "dispatch_completion.hpp"
#include "native_fence_binding.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

enum class SegmentTrackingState : std::uint8_t {
  INITIAL,
  RESERVING,
  RESERVED,
  PROOF_ATTACHED,
  UNPROVEN,
};

// Bridges the existing tracker, not a second lifetime registry. The record
// path must TrackUse every referenced object while owning its lifetime. This
// proves only that every submitted list has a tracked generation; it cannot
// discover missing objects. The carrier retains binding/lists/storage until
// both device completion and genuine Reset/destruction make replay impossible.
class TrackedSegmentSubmission {
 public:
  [[nodiscard]] SegmentTrackingState GetState() const { return state_; }

  [[nodiscard]] DispatchPreparation Preparation() {
    return {.context = this, .prepare = [](void* context, const ClosedSegmentPlan& plan) {
              auto* tracking = static_cast<TrackedSegmentSubmission*>(context);
              if (tracking->state_ != SegmentTrackingState::INITIAL) return false;
              tracking->state_ = SegmentTrackingState::RESERVING;
              tracking->generation_ = plan.recording_generation;
              const std::array segments{plan.producer, plan.secondary, plan.continuation};
              // A sealed carrier uses separate physical segments. Duplicate
              // native lists would make generation-to-stage ownership ambiguous.
              std::array<ID3D12CommandList*, 192> seen{};
              std::size_t count = 0;
              for (const auto& lists : segments) {
                if (lists.empty() || lists.size() > 64) return false;
                for (auto* list : lists) {
                  if (list == nullptr) return false;
                  for (std::size_t index = 0; index < count; ++index) {
                    if (seen[index] == list) return false;
                  }
                  seen[count++] = list;
                }
              }
              std::array<std::uint64_t, 192> identities{};
              std::size_t identity_count = 0;
              for (std::size_t index = 0; index < segments.size(); ++index) {
                const auto& lists = segments[index];
                tracking->pending_[index] = submission::BeginSubmission(static_cast<UINT>(lists.size()), lists.data());
                if (tracking->pending_[index].size() != lists.size()) return false;
                for (const auto& reservation : tracking->pending_[index]) {
                  // Pointer-fallback identities do not establish proxy/native
                  // alias coverage. Keep any reserved slots unprovable instead.
                  if ((reservation.list & (std::uint64_t{1} << 63)) != 0) return false;
                  for (std::size_t previous = 0; previous < identity_count; ++previous) {
                    if (identities[previous] == reservation.list) return false;
                  }
                  identities[identity_count++] = reservation.list;
                }
              }
              tracking->state_ = SegmentTrackingState::RESERVED;
              return true;
            }};
  }

  // All reservations precede the first native Execute. Even unsubmitted later
  // segments remain unprovable on partial failure: this intentionally retains
  // more than necessary until explicit recovery, rather than guessing rollback.
  // Exact pending generation IDs survive a Reset racing the native submission.
  [[nodiscard]] bool Resolve(const DispatchReceipt& receipt) {
    if (state_ != SegmentTrackingState::RESERVED && state_ != SegmentTrackingState::RESERVING) return false;
    const bool reserved = state_ == SegmentTrackingState::RESERVED;
    state_ = SegmentTrackingState::UNPROVEN;
    try {
      const auto completion = DispatchCompletion::FromQueuedReceipt(receipt, generation_);
      const bool proved = reserved && completion.Query() != DispatchCompletionState::UNPROVEN;
      submission::CompleteSubmission(pending_[0], (proved ? receipt.primary_completed.fence : nullptr),
                                     (proved ? receipt.primary_completed.value : 0));
      submission::CompleteSubmission(pending_[1], (proved ? receipt.secondary_completed.fence : nullptr),
                                     (proved ? receipt.secondary_completed.value : 0));
      submission::CompleteSubmission(pending_[2], (proved ? receipt.primary_completed.fence : nullptr),
                                     (proved ? receipt.primary_completed.value : 0));
      if (proved) {
        state_ = SegmentTrackingState::PROOF_ATTACHED;
      }
      return proved;
    } catch (...) {
      // A partially attached proof leaves remaining slots pending. Never retry
      // Resolve: it could consume another submission's still-pending slot.
      return false;
    }
  }

 private:
  SegmentTrackingState state_ = SegmentTrackingState::INITIAL;
  std::uint64_t generation_ = 0;
  std::array<std::vector<submission::PendingSubmission>, 3> pending_;
};

struct TrackedDispatchReceipt {
  BoundDispatchReceipt bound;
  SegmentTrackingState tracking = SegmentTrackingState::INITIAL;
};

[[nodiscard]] inline TrackedDispatchReceipt DispatchTrackedSegments(
    const std::shared_ptr<NativeFenceBinding>& binding, const ClosedSegmentPlan& segments,
    DispatchEvidence evidence, DeviceGenerations generations,
    const std::unique_lock<std::shared_mutex>& gate, DeferredAdmission* admission) {
  if (!binding) return {.bound = {.binding_error = FenceBindingError::INVALID_INPUT}};
  TrackedSegmentSubmission tracking;
  const auto preparation = tracking.Preparation();
  const auto receipt = binding->Dispatch(segments, evidence, generations, gate, admission, &preparation);
  (void)tracking.Resolve(receipt.dispatch);
  return {.bound = receipt, .tracking = tracking.GetState()};
}

}  // namespace renodx::addons::dlss5::mgpu_phase1
