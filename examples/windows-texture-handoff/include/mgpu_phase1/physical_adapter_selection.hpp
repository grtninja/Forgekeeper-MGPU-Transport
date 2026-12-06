/*
 * Copyright (C) 2026
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <d3d12.h>
#include <d3dkmthk.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "phase1_contract.hpp"

namespace renodx::addons::dlss5::mgpu_phase1 {

struct PhysicalAdapter {
  Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
  DXGI_ADAPTER_DESC1 description{};
  std::string pci;
  std::uint32_t attached_outputs = 0;
};

struct PhysicalAdapterInventory {
  HRESULT result = E_FAIL;
  std::vector<PhysicalAdapter> adapters;
  std::uint32_t rejected_nonphysical = 0;
  std::uint32_t rejected_ambiguous = 0;
};

// Actual driver identity queries only: no device, command queue or workload is
// created. DXGI UI ordinals and duplicate names are not physical identities.
[[nodiscard]] inline PhysicalAdapterInventory EnumeratePhysicalNvidiaAdapters() {
  PhysicalAdapterInventory inventory;
  Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
  inventory.result = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
  if (FAILED(inventory.result)) return inventory;
  for (UINT ordinal = 0;; ++ordinal) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    inventory.result = factory->EnumAdapters1(ordinal, &adapter);
    if (inventory.result == DXGI_ERROR_NOT_FOUND) break;
    if (FAILED(inventory.result)) return inventory;
    PhysicalAdapter physical;
    physical.adapter = adapter;
    inventory.result = adapter->GetDesc1(&physical.description);
    if (FAILED(inventory.result)) return inventory;
    if (physical.description.VendorId != 0x10de || (physical.description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
    D3DKMT_OPENADAPTERFROMLUID opened{};
    opened.AdapterLuid = physical.description.AdapterLuid;
    if (D3DKMTOpenAdapterFromLuid(&opened) < 0) {
      ++inventory.rejected_nonphysical;
      continue;
    }
    D3DKMT_ADAPTERADDRESS address{};
    D3DKMT_QUERYADAPTERINFO query{};
    query.hAdapter = opened.hAdapter;
    query.Type = KMTQAITYPE_ADAPTERADDRESS;
    query.pPrivateDriverData = &address;
    query.PrivateDriverDataSize = sizeof(address);
    NTSTATUS status = D3DKMTQueryAdapterInfo(&query);
    if (status < 0) {
      query.Type = KMTQAITYPE_ADAPTERADDRESS_RENDER;
      status = D3DKMTQueryAdapterInfo(&query);
    }
    const D3DKMT_CLOSEADAPTER close{.hAdapter = opened.hAdapter};
    if (D3DKMTCloseAdapter(&close) < 0) {
      inventory.result = E_UNEXPECTED;
      return inventory;
    }
    if (status < 0 || address.BusNumber > 255 || address.DeviceNumber > 31 || address.FunctionNumber > 7) {
      ++inventory.rejected_nonphysical;
      continue;
    }
    char pci[32]{};
    std::snprintf(pci, sizeof(pci), "00000000:%02x:%02x.%x", address.BusNumber, address.DeviceNumber, address.FunctionNumber);
    physical.pci = pci;
    for (UINT output_index = 0;; ++output_index) {
      Microsoft::WRL::ComPtr<IDXGIOutput> output;
      inventory.result = adapter->EnumOutputs(output_index, &output);
      if (inventory.result == DXGI_ERROR_NOT_FOUND) break;
      if (FAILED(inventory.result)) return inventory;
      DXGI_OUTPUT_DESC description{};
      inventory.result = output->GetDesc(&description);
      if (FAILED(inventory.result)) return inventory;
      if (description.AttachedToDesktop) ++physical.attached_outputs;
    }
    inventory.adapters.push_back(std::move(physical));
  }
  // A second alias with a valid-looking PCI address is still ambiguous. Drop
  // every member of such a group rather than silently selecting the first.
  std::vector<std::string> ambiguous;
  for (std::size_t left = 0; left < inventory.adapters.size(); ++left) {
    for (std::size_t right = left + 1; right < inventory.adapters.size(); ++right) {
      if (inventory.adapters[left].pci == inventory.adapters[right].pci
          || SameLuid(inventory.adapters[left].description.AdapterLuid, inventory.adapters[right].description.AdapterLuid)) {
        ambiguous.push_back(inventory.adapters[left].pci);
        ambiguous.push_back(inventory.adapters[right].pci);
      }
    }
  }
  std::erase_if(inventory.adapters, [&](const PhysicalAdapter& adapter) {
    const bool rejected = std::find(ambiguous.begin(), ambiguous.end(), adapter.pci) != ambiguous.end();
    if (rejected) ++inventory.rejected_ambiguous;
    return rejected;
  });
  std::sort(inventory.adapters.begin(), inventory.adapters.end(), [](const PhysicalAdapter& left, const PhysicalAdapter& right) {
    return left.pci < right.pci;
  });
  inventory.result = S_OK;
  return inventory;
}

// The primary LUID comes from the game's actual native device, never from its
// adapter dropdown label. Explicit PCI selection overrides the auto heuristic.
// Auto prefers adequate dedicated capacity, then fewer attached displays,
// then PCI ordering for a deterministic tie. It is not a measured performance
// or free-VRAM claim. A caller must assess current workloads before activation.
[[nodiscard]] inline std::optional<PhysicalAdapter> SelectPhysicalSecondary(
    const PhysicalAdapterInventory& inventory, const LUID& actual_primary,
    std::uint64_t minimum_dedicated_bytes, std::string_view requested_pci = {}) {
  if (FAILED(inventory.result)) return std::nullopt;
  const auto primary = std::find_if(inventory.adapters.begin(), inventory.adapters.end(), [&](const PhysicalAdapter& adapter) {
    return SameLuid(adapter.description.AdapterLuid, actual_primary);
  });
  if (primary == inventory.adapters.end()) return std::nullopt;
  const PhysicalAdapter* selected = nullptr;
  for (const auto& candidate : inventory.adapters) {
    if (SameLuid(candidate.description.AdapterLuid, actual_primary)
        || candidate.description.DedicatedVideoMemory < minimum_dedicated_bytes
        || (!requested_pci.empty() && candidate.pci != requested_pci)) continue;
    if (selected == nullptr
        || candidate.description.DedicatedVideoMemory > selected->description.DedicatedVideoMemory
        || (candidate.description.DedicatedVideoMemory == selected->description.DedicatedVideoMemory
            && candidate.attached_outputs < selected->attached_outputs)) {
      selected = &candidate;
    }
  }
  if (selected == nullptr) return std::nullopt;
  return *selected;
}

}  // namespace renodx::addons::dlss5::mgpu_phase1
