#pragma once

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace renodx::addons::dlss5::mgpu_phase1 {

// Phase 1 only observes the existing feature-18 consumer. It does not register
// a second consumer or a secondary-device execution backend.
inline constexpr std::size_t kFeature18ConsumerCount = 1;
inline constexpr std::size_t kFeature18ObserverBoundaryCount = 1;
inline constexpr std::size_t kSecondaryFeature18BackendCount = 0;
inline constexpr bool kNativeFeature11OwnedByGame = true;

static_assert(kFeature18ConsumerCount == 1);
static_assert(kFeature18ObserverBoundaryCount == 1);
static_assert(kSecondaryFeature18BackendCount == 0);
static_assert(kNativeFeature11OwnedByGame);

struct AdapterIdentity {
  LUID luid{};
  std::array<std::uint8_t, 16> nvidia_uuid{};
};

inline bool SameLuid(const LUID& left, const LUID& right) noexcept {
  return left.HighPart == right.HighPart && left.LowPart == right.LowPart;
}

inline bool SameAdapter(
    const AdapterIdentity& expected,
    const AdapterIdentity& observed) noexcept {
  return SameLuid(expected.luid, observed.luid)
      && expected.nvidia_uuid == observed.nvidia_uuid;
}

inline bool DistinctAdapters(
    const AdapterIdentity& render,
    const AdapterIdentity& neural) noexcept {
  return !SameLuid(render.luid, neural.luid)
      && render.nvidia_uuid != neural.nvidia_uuid;
}

enum class SecondaryStatus : std::uint8_t {
  kUntouched,
  kReadyOnPrimaryList,
};

// The original feature-18 call is made exactly once when there is no evaluator
// or when the evaluator returns kUntouched. A ready result is accepted only as
// a completed replacement already ordered into the primary command list.
template <typename NativeResult, typename Request, typename Evaluator,
          typename OriginalCall>
NativeResult EvaluateFeature18(
    Evaluator evaluator,
    const Request& request,
    OriginalCall&& original_call) {
  if (evaluator != nullptr) {
    const auto secondary = evaluator(request);
    if (secondary.status == SecondaryStatus::kReadyOnPrimaryList) {
      return secondary.result;
    }
  }
  return std::forward<OriginalCall>(original_call)();
}

}  // namespace renodx::addons::dlss5::mgpu_phase1
