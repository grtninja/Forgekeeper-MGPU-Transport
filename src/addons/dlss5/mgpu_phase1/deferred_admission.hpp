#pragma once
#include <cstdint>
namespace renodx::addons::dlss5::mgpu_phase1 {
// Contract for one recording generation. This does not submit GPU work.
enum class DeferredState : std::uint8_t { kInitial, kDeclined, kReserved, kCommitted, kSubmitted, kFaulted };
struct AdmissionEvidence {
  bool distinct_adapters = false;
  bool native_aliases_complete = false;
  bool continuation_state_complete = false;
  bool resources_and_lifetimes_valid = false;
  bool queue_serialization_available = false;
  bool recovery_path_available = false;
};
class DeferredAdmission {
 public:
  [[nodiscard]] DeferredState state() const noexcept { return state_; }
  [[nodiscard]] bool CanFallbackInline() const noexcept { return state_ == DeferredState::kInitial || state_ == DeferredState::kDeclined || state_ == DeferredState::kReserved; }
  [[nodiscard]] bool Reserve(const AdmissionEvidence& e) noexcept {
    if (state_ != DeferredState::kInitial) return false;
    if (!(e.distinct_adapters && e.native_aliases_complete && e.continuation_state_complete && e.resources_and_lifetimes_valid && e.queue_serialization_available && e.recovery_path_available)) { state_ = DeferredState::kDeclined; return false; }
    state_ = DeferredState::kReserved; return true;
  }
  [[nodiscard]] bool Commit() noexcept { if (state_ != DeferredState::kReserved) return false; state_ = DeferredState::kCommitted; return true; }
  [[nodiscard]] bool Submit() noexcept { if (state_ != DeferredState::kCommitted) return false; state_ = DeferredState::kSubmitted; return true; }
  [[nodiscard]] bool Fail() noexcept { if (state_ != DeferredState::kCommitted) return false; state_ = DeferredState::kFaulted; return true; }
 private:
  DeferredState state_ = DeferredState::kInitial;
};
}
