// Copyright (c) 2026 Eddie Silvia / Forgekeeper
// SPDX-License-Identifier: MIT
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <d3d12.h>
#include <d3dkmthk.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <chrono>
#include <cstring>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "gdi32.lib")

using Microsoft::WRL::ComPtr;


struct AdapterRecord {
    UINT enumIndex = 0;
    DXGI_ADAPTER_DESC1 desc{};
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    HRESULT deviceHr = E_FAIL;
    UINT nodeCount = 0;
    DXGI_QUERY_VIDEO_MEMORY_INFO localMemory{};
    HRESULT localMemoryHr = E_FAIL;
    DXGI_QUERY_VIDEO_MEMORY_INFO nonLocalMemory{};
    HRESULT nonLocalMemoryHr = E_FAIL;
    NTSTATUS kmtOpenStatus = -1;
    NTSTATUS kmtAddressStatus = -1;
    NTSTATUS kmtCloseStatus = -1;
    bool kmtAddressOk = false;
    D3DKMT_ADAPTERADDRESS kmtAddress{};
};

static std::string WideToUtf8(const std::wstring& value) {
    if (value.empty()) {
        return std::string();
    }
    int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), size, nullptr, nullptr);
    return out;
}

static std::string JsonEscape(const std::string& value) {
    std::ostringstream out;
    for (unsigned char c : value) {
        switch (c) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\b': out << "\\b"; break;
        case '\f': out << "\\f"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 0x20) {
                out << "\\u" << std::hex << std::setw(4) << std::setfill('0') << static_cast<int>(c);
            } else {
                out << c;
            }
        }
    }
    return out.str();
}

static std::string HrHex(HRESULT hr) {
    std::ostringstream out;
    out << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<unsigned long>(static_cast<uint32_t>(hr));
    return out.str();
}


static bool NtOk(NTSTATUS status) {
    return status >= 0;
}

static bool ValidPciAddress(const D3DKMT_ADAPTERADDRESS& address) {
    return address.BusNumber <= 255 && address.DeviceNumber <= 31 && address.FunctionNumber <= 7;
}

static std::string PciBusIdFromAddress(const D3DKMT_ADAPTERADDRESS& address) {
    if (!ValidPciAddress(address)) return "";
    std::ostringstream out;
    out << "00000000:"
        << std::hex << std::nouppercase << std::setfill('0')
        << std::setw(2) << (address.BusNumber & 0xff) << ":"
        << std::setw(2) << (address.DeviceNumber & 0x1f) << "."
        << std::dec << (address.FunctionNumber & 0x7);
    return out.str();
}

static std::string NowIsoLocal() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::ostringstream out;
    out << std::setfill('0')
        << std::setw(4) << st.wYear << "-"
        << std::setw(2) << st.wMonth << "-"
        << std::setw(2) << st.wDay << "T"
        << std::setw(2) << st.wHour << ":"
        << std::setw(2) << st.wMinute << ":"
        << std::setw(2) << st.wSecond << "."
        << std::setw(3) << st.wMilliseconds;
    return out.str();
}


static D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    props.CreationNodeMask = 1;
    props.VisibleNodeMask = 1;
    return props;
}

static D3D12_RESOURCE_DESC BufferDesc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Alignment = 0;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    return desc;
}

static D3D12_RESOURCE_DESC CrossAdapterTextureDesc(UINT width = 1024, UINT height = 1024) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    return desc;
}

static D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

static HRESULT WaitBounded(HANDLE eventHandle, DWORD timeoutMs = 5000) {
    const DWORD result = WaitForSingleObject(eventHandle, timeoutMs);
    if (result == WAIT_OBJECT_0) return S_OK;
    return HRESULT_FROM_WIN32(result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
}

static HRESULT WaitForQueue(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Fence** fenceOut = nullptr) {
    ComPtr<ID3D12Fence> fence;
    HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr)) {
        return hr;
    }
    HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!eventHandle) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    const UINT64 fenceValue = 1;
    hr = queue->Signal(fence.Get(), fenceValue);
    if (SUCCEEDED(hr)) {
        hr = fence->SetEventOnCompletion(fenceValue, eventHandle);
    }
    if (SUCCEEDED(hr)) {
        hr = WaitBounded(eventHandle);
    }
    CloseHandle(eventHandle);
    if (fenceOut && SUCCEEDED(hr)) {
        *fenceOut = fence.Detach();
    }
    return hr;
}


struct TextureTransferResult {
    HRESULT createResourceHr = E_FAIL;
    HRESULT createHandleHr = E_FAIL;
    HRESULT openHandleHr = E_FAIL;
    HRESULT sourceCopyHr = E_FAIL;
    HRESULT targetCopyHr = E_FAIL;
    bool ok = false;
    bool verificationOk = false;
    double sourceWriteMs = 0.0;
    double targetReadMs = 0.0;
    double sourceGiBPerSecond = 0.0;
    double targetGiBPerSecond = 0.0;
    UINT64 footprintTotalBytes = 0;
    uint8_t patternSeed = 17;
    UINT verifiedSampleBytes = 0;
    uint64_t readbackChecksum = 1469598103934665603ull;
    UINT64 mismatchCount = 0;
    HRESULT sourceTimestampHr = E_NOTIMPL;
    HRESULT targetTimestampHr = E_NOTIMPL;
    double sourceGpuMs = 0.0;
    double targetGpuMs = 0.0;
};


static HRESULT CreateCopyQueueObjects(
    ID3D12Device* device,
    ID3D12CommandQueue** queueOut,
    ID3D12CommandAllocator** allocatorOut,
    ID3D12GraphicsCommandList** listOut) {
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask = 0;
    HRESULT hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queueOut));
    if (FAILED(hr)) return hr;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(allocatorOut));
    if (FAILED(hr)) return hr;
    return device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, *allocatorOut, nullptr, IID_PPV_ARGS(listOut));
}


// The full-data verifier ignores footprint padding, not meaningful texel data.
static uint8_t PatternByte(UINT64 x, UINT64 y, uint8_t seed) {
    UINT64 v = x ^ (y << 32) ^ (static_cast<UINT64>(seed) * 0x9e3779b97f4a7c15ull);
    v ^= v >> 30; v *= 0xbf58476d1ce4e5b9ull;
    v ^= v >> 27; v *= 0x94d049bb133111ebull;
    v ^= v >> 31;
    return static_cast<uint8_t>(v);
}

static bool VerifyFullPattern(const uint8_t* data, UINT64 offset, UINT rowPitch,
                              UINT rows, UINT64 rowBytes, uint8_t seed,
                              UINT64& mismatches, UINT& checked, UINT64& checksum) {
    mismatches = 0; checked = 0; checksum = 1469598103934665603ull;
    for (UINT y = 0; y < rows; ++y) {
        const uint8_t* row = data + offset + static_cast<UINT64>(y) * rowPitch;
        for (UINT64 x = 0; x < rowBytes; ++x) {
            if (row[x] != PatternByte(x, y, seed)) ++mismatches;
            checksum ^= row[x]; checksum *= 1099511628211ull;
            ++checked;
        }
    }
    return mismatches == 0;
}

struct CopyTimestamps {
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    UINT64 frequency = 0;
    HRESULT hr = E_NOTIMPL;
    void Prepare(ID3D12Device* device, ID3D12CommandQueue* queue) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
        hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options));
        if (FAILED(hr) || !options.CopyQueueTimestampQueriesSupported) { hr = E_NOTIMPL; return; }
        hr = queue->GetTimestampFrequency(&frequency);
        if (FAILED(hr) || frequency == 0) { hr = E_FAIL; return; }
        D3D12_QUERY_HEAP_DESC desc{};
        desc.Type = D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP;
        desc.Count = 2;
        hr = device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) return;
        const auto props = HeapProps(D3D12_HEAP_TYPE_READBACK);
        const auto resource = BufferDesc(2 * sizeof(UINT64));
        hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &resource,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback));
    }
    void Begin(ID3D12GraphicsCommandList* list) {
        if (SUCCEEDED(hr)) list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    }
    void End(ID3D12GraphicsCommandList* list) {
        if (SUCCEEDED(hr)) {
            list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
            list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, readback.Get(), 0);
        }
    }
    double Read() {
        if (FAILED(hr)) return 0.0;
        UINT64* times = nullptr;
        const D3D12_RANGE range{0, 2 * sizeof(UINT64)};
        hr = readback->Map(0, &range, reinterpret_cast<void**>(&times));
        if (FAILED(hr) || !times) { hr = E_FAIL; return 0.0; }
        const bool ordered = times[1] >= times[0];
        const UINT64 delta = ordered ? times[1] - times[0] : 0;
        const D3D12_RANGE noWrite{0, 0};
        readback->Unmap(0, &noWrite);
        if (!ordered) { hr = E_FAIL; return 0.0; }
        return static_cast<double>(delta) * 1000.0 / static_cast<double>(frequency);
    }
};

static TextureTransferResult RunCrossAdapterTextureTransferWithSeed(AdapterRecord& source, AdapterRecord& target, UINT iterations, uint8_t patternSeed, UINT textureWidth = 1024, UINT textureHeight = 1024) {
    TextureTransferResult result;
    result.patternSeed = patternSeed;
    if (!source.device || !target.device) {
        result.createResourceHr = source.device ? target.deviceHr : source.deviceHr;
        return result;
    }

    D3D12_RESOURCE_DESC textureDesc = CrossAdapterTextureDesc(textureWidth, textureHeight);
    D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> sourceSharedTexture;
    result.createResourceHr = source.device->CreateCommittedResource(
        &defaultHeap,
        D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER,
        &textureDesc,
        D3D12_RESOURCE_STATE_COMMON,
        nullptr,
        IID_PPV_ARGS(&sourceSharedTexture));
    if (FAILED(result.createResourceHr)) return result;

    HANDLE sharedHandle = nullptr;
    result.createHandleHr = source.device->CreateSharedHandle(sourceSharedTexture.Get(), nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    if (FAILED(result.createHandleHr) || !sharedHandle) return result;

    ComPtr<ID3D12Resource> targetSharedTexture;
    result.openHandleHr = target.device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&targetSharedTexture));
    CloseHandle(sharedHandle);
    if (FAILED(result.openHandleHr) || !targetSharedTexture) return result;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sourceFootprint{};
    UINT sourceRows = 0;
    UINT64 sourceRowBytes = 0;
    UINT64 sourceTotalBytes = 0;
    source.device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &sourceFootprint, &sourceRows, &sourceRowBytes, &sourceTotalBytes);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT targetFootprint{};
    UINT targetRows = 0;
    UINT64 targetRowBytes = 0;
    UINT64 targetTotalBytes = 0;
    target.device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &targetFootprint, &targetRows, &targetRowBytes, &targetTotalBytes);
    result.footprintTotalBytes = targetTotalBytes;

    D3D12_HEAP_PROPERTIES uploadHeap = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    D3D12_RESOURCE_DESC uploadDesc = BufferDesc(sourceTotalBytes);
    ComPtr<ID3D12Resource> upload;
    result.sourceCopyHr = source.device->CreateCommittedResource(
        &uploadHeap,
        D3D12_HEAP_FLAG_NONE,
        &uploadDesc,
        D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr,
        IID_PPV_ARGS(&upload));
    if (FAILED(result.sourceCopyHr)) return result;

    uint8_t* mapped = nullptr;
    result.sourceCopyHr = upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    if (FAILED(result.sourceCopyHr) || !mapped) return result;
    for (UINT y = 0; y < sourceRows; ++y) {
        uint8_t* row = mapped + sourceFootprint.Offset + static_cast<size_t>(y) * sourceFootprint.Footprint.RowPitch;
        for (UINT64 x = 0; x < sourceRowBytes; ++x) {
            row[x] = PatternByte(x, y, patternSeed);
        }
    }
    upload->Unmap(0, nullptr);

    D3D12_HEAP_PROPERTIES readbackHeap = HeapProps(D3D12_HEAP_TYPE_READBACK);
    D3D12_RESOURCE_DESC readbackDesc = BufferDesc(targetTotalBytes);
    ComPtr<ID3D12Resource> readback;
    result.targetCopyHr = target.device->CreateCommittedResource(
        &readbackHeap,
        D3D12_HEAP_FLAG_NONE,
        &readbackDesc,
        D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr,
        IID_PPV_ARGS(&readback));
    if (FAILED(result.targetCopyHr)) return result;

    ComPtr<ID3D12CommandQueue> sourceQueue;
    ComPtr<ID3D12CommandAllocator> sourceAllocator;
    ComPtr<ID3D12GraphicsCommandList> sourceList;
    result.sourceCopyHr = CreateCopyQueueObjects(source.device.Get(), &sourceQueue, &sourceAllocator, &sourceList);
    if (FAILED(result.sourceCopyHr)) return result;

    CopyTimestamps sourceTimestamps;
    sourceTimestamps.Prepare(source.device.Get(), sourceQueue.Get());
    sourceTimestamps.Begin(sourceList.Get());
    D3D12_TEXTURE_COPY_LOCATION srcLocation{};
    srcLocation.pResource = upload.Get();
    srcLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLocation.PlacedFootprint = sourceFootprint;
    D3D12_TEXTURE_COPY_LOCATION dstLocation{};
    dstLocation.pResource = sourceSharedTexture.Get();
    dstLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLocation.SubresourceIndex = 0;
    auto toCopyDest = TransitionBarrier(sourceSharedTexture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    sourceList->ResourceBarrier(1, &toCopyDest);
    for (UINT i = 0; i < iterations; ++i) {
        sourceList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, nullptr);
    }
    auto toCommon = TransitionBarrier(sourceSharedTexture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    sourceList->ResourceBarrier(1, &toCommon);
    sourceTimestamps.End(sourceList.Get());
    result.sourceCopyHr = sourceList->Close();
    if (FAILED(result.sourceCopyHr)) return result;

    ID3D12CommandList* sourceLists[] = { sourceList.Get() };
    auto t0 = std::chrono::high_resolution_clock::now();
    sourceQueue->ExecuteCommandLists(1, sourceLists);
    result.sourceCopyHr = WaitForQueue(source.device.Get(), sourceQueue.Get());
    auto t1 = std::chrono::high_resolution_clock::now();
    if (FAILED(result.sourceCopyHr)) return result;
    result.sourceWriteMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.sourceGpuMs = sourceTimestamps.Read();
    result.sourceTimestampHr = sourceTimestamps.hr;

    ComPtr<ID3D12CommandQueue> targetQueue;
    ComPtr<ID3D12CommandAllocator> targetAllocator;
    ComPtr<ID3D12GraphicsCommandList> targetList;
    result.targetCopyHr = CreateCopyQueueObjects(target.device.Get(), &targetQueue, &targetAllocator, &targetList);
    if (FAILED(result.targetCopyHr)) return result;

    CopyTimestamps targetTimestamps;
    targetTimestamps.Prepare(target.device.Get(), targetQueue.Get());
    targetTimestamps.Begin(targetList.Get());
    D3D12_TEXTURE_COPY_LOCATION readSrc{};
    readSrc.pResource = targetSharedTexture.Get();
    readSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    readSrc.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION readDst{};
    readDst.pResource = readback.Get();
    readDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    readDst.PlacedFootprint = targetFootprint;
    auto targetToCopySource = TransitionBarrier(targetSharedTexture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    targetList->ResourceBarrier(1, &targetToCopySource);
    for (UINT i = 0; i < iterations; ++i) {
        targetList->CopyTextureRegion(&readDst, 0, 0, 0, &readSrc, nullptr);
    }
    auto targetToCommon = TransitionBarrier(targetSharedTexture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    targetList->ResourceBarrier(1, &targetToCommon);
    targetTimestamps.End(targetList.Get());
    result.targetCopyHr = targetList->Close();
    if (FAILED(result.targetCopyHr)) return result;

    ID3D12CommandList* targetLists[] = { targetList.Get() };
    t0 = std::chrono::high_resolution_clock::now();
    targetQueue->ExecuteCommandLists(1, targetLists);
    result.targetCopyHr = WaitForQueue(target.device.Get(), targetQueue.Get());
    t1 = std::chrono::high_resolution_clock::now();
    if (FAILED(result.targetCopyHr)) return result;
    result.targetReadMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    result.targetGpuMs = targetTimestamps.Read();
    result.targetTimestampHr = targetTimestamps.hr;

    const double totalGiB = (static_cast<double>(targetTotalBytes) * static_cast<double>(iterations)) / (1024.0 * 1024.0 * 1024.0);
    result.sourceGiBPerSecond = result.sourceWriteMs > 0.0 ? totalGiB / (result.sourceWriteMs / 1000.0) : 0.0;
    result.targetGiBPerSecond = result.targetReadMs > 0.0 ? totalGiB / (result.targetReadMs / 1000.0) : 0.0;

    uint8_t* readMapped = nullptr;
    result.targetCopyHr = readback->Map(0, nullptr, reinterpret_cast<void**>(&readMapped));
    if (SUCCEEDED(result.targetCopyHr) && readMapped) {
        result.verificationOk = VerifyFullPattern(readMapped, targetFootprint.Offset,
            targetFootprint.Footprint.RowPitch, targetRows, targetRowBytes, patternSeed,
            result.mismatchCount, result.verifiedSampleBytes, result.readbackChecksum);
        readback->Unmap(0, nullptr);
    }
    result.ok = SUCCEEDED(result.sourceCopyHr) && SUCCEEDED(result.targetCopyHr) && result.verificationOk;
    return result;
}

static std::vector<AdapterRecord> EnumerateAdapters(bool createDevices = true) {
    std::vector<AdapterRecord> records;
    ComPtr<IDXGIFactory6> factory6;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory6));
    if (FAILED(hr)) {
        return records;
    }

    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory6->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr) || !adapter) {
            continue;
        }

        AdapterRecord rec;
        rec.enumIndex = i;
        rec.adapter = adapter;
        rec.adapter->GetDesc1(&rec.desc);

        ComPtr<IDXGIAdapter3> adapter3;
        if (SUCCEEDED(rec.adapter.As(&adapter3)) && adapter3) {
            rec.localMemoryHr = adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &rec.localMemory);
            rec.nonLocalMemoryHr = adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &rec.nonLocalMemory);
        }

        if ((rec.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
            if (createDevices) {
                rec.deviceHr = D3D12CreateDevice(rec.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&rec.device));
                if (SUCCEEDED(rec.deviceHr) && rec.device) rec.nodeCount = rec.device->GetNodeCount();
            }
            D3DKMT_OPENADAPTERFROMLUID openFromLuid{};
            openFromLuid.AdapterLuid = rec.desc.AdapterLuid;
            rec.kmtOpenStatus = D3DKMTOpenAdapterFromLuid(&openFromLuid);
            if (NtOk(rec.kmtOpenStatus)) {
                D3DKMT_QUERYADAPTERINFO query{};
                query.hAdapter = openFromLuid.hAdapter;
                query.Type = KMTQAITYPE_ADAPTERADDRESS;
                query.pPrivateDriverData = &rec.kmtAddress;
                query.PrivateDriverDataSize = sizeof(rec.kmtAddress);
                rec.kmtAddressStatus = D3DKMTQueryAdapterInfo(&query);
                if (!NtOk(rec.kmtAddressStatus)) {
                    query.Type = KMTQAITYPE_ADAPTERADDRESS_RENDER;
                    rec.kmtAddressStatus = D3DKMTQueryAdapterInfo(&query);
                }
                rec.kmtAddressOk = NtOk(rec.kmtAddressStatus) && ValidPciAddress(rec.kmtAddress);
                D3DKMT_CLOSEADAPTER closeAdapter{};
                closeAdapter.hAdapter = openFromLuid.hAdapter;
                rec.kmtCloseStatus = D3DKMTCloseAdapter(&closeAdapter);
            }
        } else {
            rec.deviceHr = DXGI_ERROR_UNSUPPORTED;
        }
        records.push_back(rec);
    }
    return records;
}
