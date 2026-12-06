// Copyright (c) 2026 Eddie Silvia / Forgekeeper
// SPDX-License-Identifier: MIT
#include <algorithm>
#include <set>
#include <stdexcept>

#include "transport_lab.hpp"

struct TransportArgs {
    std::wstring out;
    UINT64 requestedBytes = 0;
    UINT samples = 3;
    UINT warmups = 1;
    std::vector<std::string> pci;
    bool run = false;
    bool inventory = false;
    bool selftest = false;
};

static UINT64 ParseUnsigned(const std::wstring& text) {
    if (text.empty() || text.find_first_not_of(L"0123456789") != std::wstring::npos)
        throw std::runtime_error("Expected unsigned decimal argument");
    size_t used = 0;
    const auto value = std::stoull(text, &used);
    if (used != text.size()) throw std::runtime_error("Trailing numeric argument text");
    return value;
}

static TransportArgs ParseTransportArgs(int argc, wchar_t** argv) {
    TransportArgs a;
    for (int i = 1; i < argc; ++i) {
        const std::wstring key = argv[i];
        if (key == L"--run") a.run = true;
        else if (key == L"--inventory") a.inventory = true;
        else if (key == L"--selftest") a.selftest = true;
        else {
            if (i + 1 >= argc) throw std::runtime_error("Missing argument value");
            const std::wstring value = argv[++i];
            if (key == L"--out") a.out = value;
            else if (key == L"--bytes") a.requestedBytes = ParseUnsigned(value);
            else if (key == L"--samples") {
                const auto n = ParseUnsigned(value);
                if (n < 1 || n > 3) throw std::runtime_error("Samples must be 1..3");
                a.samples = static_cast<UINT>(n);
            } else if (key == L"--warmups") {
                const auto n = ParseUnsigned(value);
                if (n > 1) throw std::runtime_error("Warmups must be 0 or 1");
                a.warmups = static_cast<UINT>(n);
            } else if (key == L"--adapters") {
                std::istringstream input(WideToUtf8(value));
                for (std::string item; std::getline(input, item, ',');) a.pci.push_back(item);
            } else throw std::runtime_error("Unknown argument");
        }
    }
    if (static_cast<int>(a.run) + static_cast<int>(a.inventory) + static_cast<int>(a.selftest) != 1)
        throw std::runtime_error("Choose exactly one of --run, --inventory, --selftest");
    if (a.selftest) return a;
    if (a.pci.size() != 3 || std::set<std::string>(a.pci.begin(), a.pci.end()).size() != 3)
        throw std::runtime_error("Exactly three distinct explicit PCI adapter identities required");
    for (const auto& id : a.pci) {
        if (id.size() != 16 || id.substr(0, 9) != "00000000:" || id[11] != ':' || id[14] != '.')
            throw std::runtime_error("Expected canonical PCI ID 00000000:bb:dd.f");
    }
    if (a.run && a.requestedBytes != 1048576 && a.requestedBytes != 4194304 && a.requestedBytes != 16777216)
        throw std::runtime_error("Transport mode accepts exactly 1, 4 or 16 MiB; no silent clamp");
    return a;
}

static bool SelfTest() {
    bool ok = true;
    unsigned checks = 0;
    auto check = [&](bool value) { ++checks; ok = ok && value; };
    D3DKMT_ADAPTERADDRESS good{};
    good.BusNumber = 21;
    check(ValidPciAddress(good));
    check(PciBusIdFromAddress(good) == "00000000:15:00.0");
    auto bad = good; bad.DeviceNumber = 65535; bad.FunctionNumber = 65535;
    check(!ValidPciAddress(bad));
    check(PciBusIdFromAddress(bad).empty());
    bad = good; bad.BusNumber = 256; check(!ValidPciAddress(bad));
    check(ParseUnsigned(L"1048576") == 1048576);
    for (const auto* invalid : {L"-1", L"+1", L"1x", L"", L"1.0"}) {
        bool rejected = false;
        try { (void)ParseUnsigned(invalid); } catch (...) { rejected = true; }
        check(rejected);
    }
    const UINT rows = 3, pitch = 256; const UINT64 rowBytes = 68, offset = 13;
    std::vector<uint8_t> bytes(offset + static_cast<size_t>(rows) * pitch, 0xcc);
    for (UINT y = 0; y < rows; ++y)
        for (UINT64 x = 0; x < rowBytes; ++x) bytes[offset + y * pitch + x] = PatternByte(x, y, 71);
    UINT64 mismatch = 0, checksum = 0; UINT checked = 0;
    check(VerifyFullPattern(bytes.data(), offset, pitch, rows, rowBytes, 71, mismatch, checked, checksum));
    check(checked == rows * rowBytes && mismatch == 0);
    const auto firstChecksum = checksum;
    bytes[offset + 2 * pitch + rowBytes - 1] ^= 1;
    check(!VerifyFullPattern(bytes.data(), offset, pitch, rows, rowBytes, 71, mismatch, checked, checksum));
    check(mismatch == 1 && checked == rows * rowBytes && checksum != firstChecksum);
    bytes[offset + 2 * pitch + rowBytes - 1] ^= 1;
    bytes[offset + rowBytes + 5] ^= 1; // Padding is not meaningful texture content.
    check(VerifyFullPattern(bytes.data(), offset, pitch, rows, rowBytes, 71, mismatch, checked, checksum));
    check(!VerifyFullPattern(bytes.data(), offset, pitch, rows, rowBytes, 72, mismatch, checked, checksum));
    HANDLE e = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    check(e != nullptr);
    if (e) {
        check(WaitBounded(e, 5) == HRESULT_FROM_WIN32(ERROR_TIMEOUT));
        SetEvent(e); check(WaitBounded(e, 5) == S_OK); CloseHandle(e);
    }
    check(FAILED(WaitBounded(INVALID_HANDLE_VALUE, 5)));
    std::cout << "{\"selftest_ok\":" << (ok ? "true" : "false")
              << ",\"checks\":" << checks << ",\"gpu_devices_created\":false}\n";
    return ok;
}

static std::string AdapterJson(const AdapterRecord& a) {
    std::ostringstream out;
    out << "{\"dxgi_index\":" << a.enumIndex
        << ",\"name\":\"" << JsonEscape(WideToUtf8(a.desc.Description))
        << "\",\"pci\":\"" << PciBusIdFromAddress(a.kmtAddress)
        << "\",\"physical_identity_valid\":" << (a.kmtAddressOk ? "true" : "false")
        << ",\"luid_high\":" << a.desc.AdapterLuid.HighPart
        << ",\"luid_low\":" << a.desc.AdapterLuid.LowPart
        << ",\"raw_bus\":" << a.kmtAddress.BusNumber
        << ",\"raw_device\":" << a.kmtAddress.DeviceNumber
        << ",\"raw_function\":" << a.kmtAddress.FunctionNumber << "}";
    return out.str();
}

static int RunTransport(const TransportArgs& args) {
    // First enumerate identity only. Never create a GPU device for a sentinel or unrequested entry.
    const auto all = EnumerateAdapters(false);
    std::vector<AdapterRecord> selected;
    for (const auto& requested : args.pci) {
        const auto matches = std::count_if(all.begin(), all.end(), [&](const auto& a) {
            return a.kmtAddressOk && a.desc.VendorId == 0x10de &&
                   !(a.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                   PciBusIdFromAddress(a.kmtAddress) == requested;
        });
        if (matches != 1) throw std::runtime_error("Requested adapter has zero or ambiguous physical matches");
        selected.push_back(*std::find_if(all.begin(), all.end(), [&](const auto& a) {
            return a.kmtAddressOk && a.desc.VendorId == 0x10de &&
                   PciBusIdFromAddress(a.kmtAddress) == requested;
        }));
    }
    std::ostringstream out;
    out << "{\"schema\":\"physical-d3d12-transport/v1\",\"time_local\":\"" << NowIsoLocal()
        << "\",\"mode\":\"" << (args.inventory ? "identity_only" : "transport")
        << "\",\"requested_bytes\":" << args.requestedBytes
        << ",\"effective_bytes\":" << args.requestedBytes
        << ",\"warmups\":" << args.warmups << ",\"samples\":" << args.samples
        << ",\"fence_timeout_ms\":5000,\"admitted_adapters\":[";
    for (size_t i = 0; i < selected.size(); ++i) { if (i) out << ','; out << AdapterJson(selected[i]); }
    out << "],\"excluded_adapters\":[";
    bool first = true;
    for (const auto& a : all) {
        const bool kept = std::any_of(selected.begin(), selected.end(), [&](const auto& b) { return a.enumIndex == b.enumIndex; });
        if (!kept) { if (!first) out << ','; first = false; out << AdapterJson(a); }
    }
    out << "],\"rows\":[";
    bool allOk = true; unsigned attempted = 0, passed = 0;
    if (args.run) {
        for (auto& a : selected) {
            a.deviceHr = D3D12CreateDevice(a.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&a.device));
            if (FAILED(a.deviceHr)) throw std::runtime_error("Selected physical D3D12 device creation failed");
            a.nodeCount = a.device->GetNodeCount();
        }
        const UINT edge = args.requestedBytes == 1048576 ? 512 : args.requestedBytes == 4194304 ? 1024 : 2048;
        bool firstRow = true;
        for (UINT sample = 0; sample < args.warmups + args.samples && allOk; ++sample) {
            for (size_t si = 0; si < selected.size() && allOk; ++si) {
                for (size_t ti = 0; ti < selected.size() && allOk; ++ti) {
                    const size_t source = (si + sample) % selected.size();
                    const size_t target = (ti + sample) % selected.size();
                    const uint8_t seed = static_cast<uint8_t>(17 + sample * 41 + source * 7 + target * 13);
                    const auto begin = std::chrono::steady_clock::now();
                    auto r = RunCrossAdapterTextureTransferWithSeed(selected[source], selected[target], 1, seed, edge, edge);
                    const double fullMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
                    ++attempted;
                    const bool exact = r.footprintTotalBytes == args.requestedBytes && r.verifiedSampleBytes == args.requestedBytes;
                    const bool rowOk = r.ok && r.verificationOk && exact && r.mismatchCount == 0;
                    if (rowOk) ++passed;
                    allOk = allOk && rowOk;
                    if (!firstRow) out << ','; firstRow = false;
                    out << "{\"sample\":" << sample
                        << ",\"warmup\":" << (sample < args.warmups ? "true" : "false")
                        << ",\"same_adapter_baseline\":" << (source == target ? "true" : "false")
                        << ",\"source_pci\":\"" << args.pci[source] << "\",\"target_pci\":\"" << args.pci[target]
                        << "\",\"pattern_seed\":" << static_cast<unsigned>(seed)
                        << ",\"ok\":" << (rowOk ? "true" : "false")
                        << ",\"footprint_bytes\":" << r.footprintTotalBytes
                        << ",\"verified_bytes\":" << r.verifiedSampleBytes
                        << ",\"mismatch_count\":" << r.mismatchCount
                        << ",\"full_checksum\":" << r.readbackChecksum
                        << ",\"source_cpu_submit_wait_ms\":" << r.sourceWriteMs
                        << ",\"target_cpu_submit_wait_ms\":" << r.targetReadMs
                        << ",\"source_gpu_ms\":" << r.sourceGpuMs
                        << ",\"target_gpu_ms\":" << r.targetGpuMs
                        << ",\"source_timestamp_hr\":\"" << HrHex(r.sourceTimestampHr)
                        << "\",\"target_timestamp_hr\":\"" << HrHex(r.targetTimestampHr)
                        << "\",\"setup_upload_copy_verify_wall_ms\":" << fullMs
                        << ",\"create_resource_hr\":\"" << HrHex(r.createResourceHr)
                        << "\",\"open_shared_hr\":\"" << HrHex(r.openHandleHr)
                        << "\",\"source_hr\":\"" << HrHex(r.sourceCopyHr)
                        << "\",\"target_hr\":\"" << HrHex(r.targetCopyHr) << "\"}";
                }
            }
        }
    }
    out << "],\"attempted\":" << attempted << ",\"passed\":" << passed
        << ",\"all_ok\":" << (allOk ? "true" : "false")
        << ",\"acceptance\":\"shared-resource correctness and bounded timing only; not native P2P, VRAM pooling, neural or game acceptance\"}\n";
    if (args.out.empty()) std::cout << out.str();
    else {
        std::ofstream file(WideToUtf8(args.out), std::ios::binary);
        if (!file) throw std::runtime_error("Output file unavailable");
        file << out.str();
    }
    return allOk ? 0 : 3;
}

int wmain(int argc, wchar_t** argv) {
    try {
        const auto args = ParseTransportArgs(argc, argv);
        if (args.selftest) return SelfTest() ? 0 : 4;
        return RunTransport(args);
    } catch (const std::exception& e) {
        std::cerr << "{\"error\":\"" << JsonEscape(e.what()) << "\"}\n";
        return 2;
    }
}
