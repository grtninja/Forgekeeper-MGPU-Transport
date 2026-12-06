#include <d3d12.h>
#include <d3dcompiler.h>
#include <d3dkmthk.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#include "mgpu_phase1/texture_transport.hpp"
#include "mgpu_phase1/tracked_segment_submission.hpp"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;
namespace phase1 = renodx::addons::dlss5::mgpu_phase1;
namespace submission = renodx::addons::dlss5::submission;
namespace {
constexpr UINT EDGE = 256;
constexpr UINT64 BYTES = UINT64{EDGE} * EDGE * 16;

void Require(bool condition, const char* operation) {
  if (condition) return;
  std::cerr << "FAIL operation=" << operation << '\n'
            << std::flush;
  throw std::runtime_error(operation);
}
void Check(HRESULT result, const char* operation) {
  if (SUCCEEDED(result)) return;
  std::cerr << "FAIL operation=" << operation << " hr=0x" << std::hex << static_cast<std::uint32_t>(result) << std::dec << '\n'
            << std::flush;
  throw std::runtime_error(operation);
}
struct SelectedAdapter {
  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<ID3D12Device> device;
  DXGI_ADAPTER_DESC1 desc{};
  std::string pci;
};

// Same KMT identity join and invalid-sentinel rejection as the preserved real
// transport lab. Enumeration does not create devices on excluded adapters.
SelectedAdapter SelectAdapter(const std::string& requested) {
  ComPtr<IDXGIFactory6> factory;
  Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
  SelectedAdapter selected;
  unsigned matches = 0;
  for (UINT index = 0;; ++index) {
    ComPtr<IDXGIAdapter1> adapter;
    const HRESULT enumerated = factory->EnumAdapters1(index, &adapter);
    if (enumerated == DXGI_ERROR_NOT_FOUND) break;
    Check(enumerated, "EnumAdapters1");
    DXGI_ADAPTER_DESC1 desc{};
    Check(adapter->GetDesc1(&desc), "GetDesc1");
    if (desc.VendorId != 0x10de || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
    D3DKMT_OPENADAPTERFROMLUID opened{};
    opened.AdapterLuid = desc.AdapterLuid;
    if (D3DKMTOpenAdapterFromLuid(&opened) < 0) continue;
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
    D3DKMT_CLOSEADAPTER close{};
    close.hAdapter = opened.hAdapter;
    const NTSTATUS closed = D3DKMTCloseAdapter(&close);
    Require(closed >= 0, "D3DKMTCloseAdapter");
    if (status < 0 || address.BusNumber > 255 || address.DeviceNumber > 31 || address.FunctionNumber > 7) continue;
    std::ostringstream pci;
    pci << "00000000:" << std::hex << std::setfill('0') << std::setw(2) << address.BusNumber
        << ':' << std::setw(2) << address.DeviceNumber << '.' << address.FunctionNumber;
    if (pci.str() != requested) continue;
    ++matches;
    selected.adapter = adapter;
    selected.desc = desc;
    selected.pci = pci.str();
  }
  Require(matches == 1, "unique physical PCI adapter");
  Check(D3D12CreateDevice(selected.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&selected.device)), "D3D12CreateDevice");
  Require(selected.device->GetNodeCount() == 1, "single node physical device");
  const auto actual = selected.device->GetAdapterLuid();
  Require(phase1::SameLuid(actual, selected.desc.AdapterLuid), "actual device LUID matches selected adapter");
  char name[256]{};
  WideCharToMultiByte(CP_UTF8, 0, selected.desc.Description, -1, name, sizeof(name), nullptr, nullptr);
  std::cout << "DEVICE pci=" << selected.pci << " name=" << name << " luid=" << actual.HighPart << ':' << actual.LowPart << '\n';
  return selected;
}
D3D12_HEAP_PROPERTIES Heap(D3D12_HEAP_TYPE type) {
  return {.Type = type, .CreationNodeMask = 1, .VisibleNodeMask = 1};
}
ComPtr<ID3D12Resource> Texture(ID3D12Device* device, D3D12_RESOURCE_STATES state) {
  const auto heap = Heap(D3D12_HEAP_TYPE_DEFAULT);
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = EDGE;
  desc.Height = EDGE;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_R32G32B32A32_UINT;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> resource;
  Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)), "Create local texture");
  return resource;
}
ComPtr<ID3D12Resource> Buffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
  const auto heap = Heap(type);
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = bytes;
  desc.Height = 1;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> resource;
  Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)), "Create staging buffer");
  return resource;
}
struct Recording {
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
};
Recording NewRecording(ID3D12Device* device) {
  Recording recording;
  Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&recording.allocator)), "CreateCommandAllocator");
  Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, recording.allocator.Get(), nullptr, IID_PPV_ARGS(&recording.list)), "CreateCommandList");
  return recording;
}
ComPtr<ID3D12CommandQueue> NewQueue(ID3D12Device* device) {
  D3D12_COMMAND_QUEUE_DESC desc{};
  desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> queue;
  Check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
  return queue;
}
// These forward directly to real, locally created native COM queues. There is
// no recording substitute, injected error, fake fence or virtual GPU here.
void STDMETHODCALLTYPE NativeExecute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
  queue->ExecuteCommandLists(count, lists);
}
HRESULT STDMETHODCALLTYPE NativeSignal(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) { return queue->Signal(fence, value); }
HRESULT STDMETHODCALLTYPE NativeWait(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) { return queue->Wait(fence, value); }
std::uint32_t InputWord(UINT pixel, UINT channel) {
  return (pixel * 0x9e3779b9u) ^ (0x13579bdfu + channel * 0x1020304u);
}
struct InFlightGuard {
  bool armed = false;
  ~InFlightGuard() {
    if (armed) {
      std::cerr << "ABORT unproved GPU completion; terminating only this process without releasing live owners\n"
                << std::flush;
      TerminateProcess(GetCurrentProcess(), 90);
      std::abort();
    }
  }
};
}  // namespace

int main(int argc, char** argv) {
  try {
    Require(argc == 3, "arguments: primary PCI, secondary PCI");
    const auto primary = SelectAdapter(argv[1]);
    const auto secondary = SelectAdapter(argv[2]);
    Require(!phase1::SameLuid(primary.device->GetAdapterLuid(), secondary.device->GetAdapterLuid()), "distinct physical devices");
    auto primary_queue = NewQueue(primary.device.Get());
    auto secondary_queue = NewQueue(secondary.device.Get());
    auto input_primary = Texture(primary.device.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
    auto input_secondary = Texture(secondary.device.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto output_secondary = Texture(secondary.device.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto output_primary = Texture(primary.device.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    HRESULT created = E_FAIL;
    auto forward = phase1::TextureTransport::Create(input_primary.Get(), input_secondary.Get(), 4 * BYTES, &created);
    Check(created, "Create forward TextureTransport");
    Require(static_cast<bool>(forward), "forward transport owner");
    auto reverse = phase1::TextureTransport::Create(output_secondary.Get(), output_primary.Get(), 4 * BYTES, &created);
    Check(created, "Create return TextureTransport");
    Require(static_cast<bool>(reverse), "return transport owner");
    const auto texture_desc = input_primary->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total_bytes = 0;
    primary.device->GetCopyableFootprints(&texture_desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total_bytes);
    Require(rows == EDGE && row_bytes == EDGE * 16 && total_bytes == BYTES, "exact 1 MiB texture footprint");
    auto upload = Buffer(primary.device.Get(), total_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = Buffer(primary.device.Get(), total_bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    void* mapped = nullptr;
    D3D12_RANGE no_read{0, 0};
    Check(upload->Map(0, &no_read, &mapped), "Map upload");
    for (UINT y = 0; y < EDGE; ++y) {
      auto* row = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(mapped) + footprint.Offset + UINT64{y} * footprint.Footprint.RowPitch);
      for (UINT x = 0; x < EDGE; ++x)
        for (UINT channel = 0; channel < 4; ++channel) row[x * 4 + channel] = InputWord(y * EDGE + x, channel);
    }
    D3D12_RANGE uploaded{0, static_cast<SIZE_T>(total_bytes)};
    upload->Unmap(0, &uploaded);
    static constexpr char SHADER[] = R"(
Texture2D<uint4> source_texture : register(t0);
RWTexture2D<uint4> destination_texture : register(u0);
[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= 256 || id.y >= 256) return;
  uint pixel = id.y * 256 + id.x;
  uint4 value = source_texture.Load(int3(id.xy, 0));
  destination_texture[id.xy] = (value ^ uint4(0xa5a5a5a5u,0x5a5a5a5au,0x12345678u,0x87654321u)) + pixel * uint4(1u,3u,5u,7u);
})";
    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    const HRESULT compiled = D3DCompile(SHADER, sizeof(SHADER) - 1, "real_secondary_transform", nullptr, nullptr, "main", "cs_5_0",
                                        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &errors);
    if (errors) std::cerr.write(static_cast<const char*>(errors->GetBufferPointer()), static_cast<std::streamsize>(errors->GetBufferSize()));
    Check(compiled, "D3DCompile real compute shader");
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0] = {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV, .NumDescriptors = 1, .BaseShaderRegister = 0, .OffsetInDescriptorsFromTableStart = 0};
    ranges[1] = {.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV, .NumDescriptors = 1, .BaseShaderRegister = 0, .OffsetInDescriptorsFromTableStart = 1};
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable = {.NumDescriptorRanges = 2, .pDescriptorRanges = ranges};
    D3D12_ROOT_SIGNATURE_DESC root_desc{.NumParameters = 1, .pParameters = &parameter};
    ComPtr<ID3DBlob> root_blob;
    Check(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &root_blob, &errors), "Serialize root signature");
    ComPtr<ID3D12RootSignature> root;
    Check(secondary.device->CreateRootSignature(0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(), IID_PPV_ARGS(&root)), "Create root signature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{};
    pipeline_desc.pRootSignature = root.Get();
    pipeline_desc.CS = {.pShaderBytecode = shader->GetBufferPointer(), .BytecodeLength = shader->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    Check(secondary.device->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)), "Create real compute pipeline");
    D3D12_DESCRIPTOR_HEAP_DESC descriptor_desc{.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, .NumDescriptors = 2, .Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ComPtr<ID3D12DescriptorHeap> descriptors;
    Check(secondary.device->CreateDescriptorHeap(&descriptor_desc, IID_PPV_ARGS(&descriptors)), "Create shader descriptors");
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = texture_desc.Format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    auto cpu_descriptor = descriptors->GetCPUDescriptorHandleForHeapStart();
    secondary.device->CreateShaderResourceView(input_secondary.Get(), &srv, cpu_descriptor);
    cpu_descriptor.ptr += secondary.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = texture_desc.Format;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    secondary.device->CreateUnorderedAccessView(output_secondary.Get(), nullptr, &uav, cpu_descriptor);
    auto producer = NewRecording(primary.device.Get());
    auto work = NewRecording(secondary.device.Get());
    auto continuation = NewRecording(primary.device.Get());
    D3D12_TEXTURE_COPY_LOCATION upload_location{};
    upload_location.pResource = upload.Get();
    upload_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    upload_location.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION input_location{};
    input_location.pResource = input_primary.Get();
    input_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    producer.list->CopyTextureRegion(&input_location, 0, 0, 0, &upload_location, nullptr);
    Check(forward->RecordSource(producer.list.Get(), D3D12_RESOURCE_STATE_COPY_DEST), "Record primary export");
    Check(forward->RecordDestination(work.list.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE), "Record secondary import");
    ID3D12DescriptorHeap* descriptor_heaps[]{descriptors.Get()};
    work.list->SetDescriptorHeaps(1, descriptor_heaps);
    work.list->SetComputeRootSignature(root.Get());
    work.list->SetPipelineState(pipeline.Get());
    work.list->SetComputeRootDescriptorTable(0, descriptors->GetGPUDescriptorHandleForHeapStart());
    work.list->Dispatch(EDGE / 8, EDGE / 8, 1);
    Check(reverse->RecordSource(work.list.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS), "Record secondary result export");
    Check(reverse->RecordDestination(continuation.list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE), "Record primary return import");
    D3D12_TEXTURE_COPY_LOCATION readback_location{};
    readback_location.pResource = readback.Get();
    readback_location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    readback_location.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION output_location{};
    output_location.pResource = output_primary.Get();
    output_location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    continuation.list->CopyTextureRegion(&readback_location, 0, 0, 0, &output_location, nullptr);
    submission::TrackUse(producer.list.Get(), upload.Get());
    submission::TrackUse(work.list.Get(), descriptors.Get());
    submission::TrackUse(work.list.Get(), root.Get());
    submission::TrackUse(work.list.Get(), pipeline.Get());
    submission::TrackUse(continuation.list.Get(), readback.Get());
    for (auto* recording : {&producer, &work, &continuation}) {
      submission::TrackUse(recording->list.Get(), recording->allocator.Get());
      Check(recording->list->Close(), "Close real segment");
    }
    phase1::FenceBindingReport binding_report;
    const phase1::NativeDeviceQueue primary_endpoint{
        .device = primary.device.Get(), .endpoint = {.queue = primary_queue.Get(), .execute = NativeExecute, .signal = NativeSignal, .wait = NativeWait}, .expected_adapter = primary.desc.AdapterLuid, .device_generation = 1};
    const phase1::NativeDeviceQueue secondary_endpoint{
        .device = secondary.device.Get(), .endpoint = {.queue = secondary_queue.Get(), .execute = NativeExecute, .signal = NativeSignal, .wait = NativeWait}, .expected_adapter = secondary.desc.AdapterLuid, .device_generation = 1};
    auto binding = phase1::NativeFenceBinding::Create(primary_endpoint, secondary_endpoint, true, {}, &binding_report);
    Check(binding_report.result, "Create native fence binding");
    if (!binding) std::cerr << "binding_error=" << static_cast<unsigned>(binding_report.error) << '\n';
    Require(static_cast<bool>(binding), "native binding accepted");
    const std::array<ID3D12CommandList*, 1> p{producer.list.Get()}, s{work.list.Get()}, c{continuation.list.Get()};
    const phase1::ClosedSegmentPlan plan{.producer = p, .secondary = s, .continuation = c, .recording_generation = 1};
    phase1::DeferredAdmission admission;
    Require(admission.Reserve({.distinct_adapters = true, .native_aliases_complete = true, .continuation_state_complete = true, .resources_and_lifetimes_valid = true, .queue_serialization_available = true, .recovery_path_available = true}), "Reserve standalone ownership");
    // This isolated process owns every list, resource and queue. The secondary
    // work is explicitly a real arithmetic shader, not NGX/feature-18 rendering.
    InFlightGuard in_flight;
    auto gate = binding->AcquireGate();
    in_flight.armed = true;
    const auto started = std::chrono::steady_clock::now();
    const auto receipt = phase1::DispatchTrackedSegments(binding, plan,
                                                         {.native_entrypoints_verified = true, .all_queue_operations_share_gate = true, .closed_lists_match_queue_devices_and_types = true, .resource_decay_accounted_for = true, .owned_storage_retained_through_completion = true, .exclusive_feature18_owner = true},
                                                         {.primary = 1, .secondary = 1}, gate, &admission);
    std::cout << "DISPATCH binding_error=" << static_cast<unsigned>(receipt.bound.binding_error)
              << " status=" << static_cast<unsigned>(receipt.bound.dispatch.status)
              << " error=" << static_cast<unsigned>(receipt.bound.dispatch.error)
              << " stage=" << static_cast<unsigned>(receipt.bound.dispatch.stage)
              << " calls=" << receipt.bound.dispatch.api_calls_completed
              << " tracking=" << static_cast<unsigned>(receipt.tracking) << '\n'
              << std::flush;
    Require(receipt.bound.dispatch.status == phase1::DispatchStatus::QUEUED
                && receipt.tracking == phase1::SegmentTrackingState::PROOF_ATTACHED,
            "Actual dispatch and tracker completion tokens");
    gate.unlock();
    const auto completion = phase1::DispatchCompletion::FromQueuedReceipt(receipt.bound.dispatch, 1);
    phase1::DispatchCompletionState state;
    do {
      state = completion.Query();
      if (state != phase1::DispatchCompletionState::PENDING) break;
      Require(std::chrono::steady_clock::now() - started < std::chrono::seconds(5), "five-second completion deadline");
      Sleep(1);
    } while (true);
    Require(state == phase1::DispatchCompletionState::COMPLETED, "Both actual device fences completed");
    in_flight.armed = false;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    Require(!submission::ResourceReleasable(forward.get()) && !submission::ResourceReleasable(reverse.get()), "Replayable transport owners retained");
    D3D12_RANGE read_range{0, static_cast<SIZE_T>(total_bytes)};
    mapped = nullptr;
    Check(readback->Map(0, &read_range, &mapped), "Map final primary result");
    const std::array<std::uint32_t, 4> masks{0xa5a5a5a5u, 0x5a5a5a5au, 0x12345678u, 0x87654321u};
    const std::array<std::uint32_t, 4> multipliers{1, 3, 5, 7};
    UINT64 mismatches = 0;
    UINT64 checksum = 1469598103934665603ull;
    for (UINT y = 0; y < EDGE; ++y) {
      const auto* row = reinterpret_cast<const std::uint32_t*>(static_cast<const std::uint8_t*>(mapped) + footprint.Offset + UINT64{y} * footprint.Footprint.RowPitch);
      for (UINT x = 0; x < EDGE; ++x) {
        const UINT pixel = y * EDGE + x;
        for (UINT channel = 0; channel < 4; ++channel) {
          const auto expected = (InputWord(pixel, channel) ^ masks[channel]) + pixel * multipliers[channel];
          if (row[x * 4 + channel] != expected) ++mismatches;
          checksum = (checksum ^ row[x * 4 + channel]) * 1099511628211ull;
        }
      }
    }
    readback->Unmap(0, &no_read);
    Require(mismatches == 0, "Every GPU-transformed output word matches");
    for (auto* recording : {&producer, &work, &continuation}) {
      Check(recording->allocator->Reset(), "Reset completed allocator");
      Check(recording->list->Reset(recording->allocator.Get(), nullptr), "Actual command list Reset");
      submission::OnCommandListReset(recording->list.Get());
      Check(recording->list->Close(), "Close reset list");
    }
    const auto pruned = submission::PruneCompletedGenerations();
    Require(pruned == 3 && submission::ResourceReleasable(forward.get()) && submission::ResourceReleasable(reverse.get()), "Exact retirement after real completion and Reset");
    Check(primary.device->GetDeviceRemovedReason(), "Primary device remains healthy");
    Check(secondary.device->GetDeviceRemovedReason(), "Secondary device remains healthy");
    submission::ResetAll();
    std::cout << "PASS actual_dual_gpu_pipeline primary=" << primary.pci << " secondary=" << secondary.pci
              << " bytes_each_direction=" << BYTES << " verified_words=" << BYTES / 4
              << " mismatches=" << mismatches << " checksum=" << checksum << " completed_api_calls=8"
              << " retired_generations=" << pruned << " submit_to_completion_ms=" << elapsed_ms
              << " actual_gpu_compute=true ngx_or_game_test=false\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "FAILED " << error.what() << '\n';
    return 2;
  }
}
