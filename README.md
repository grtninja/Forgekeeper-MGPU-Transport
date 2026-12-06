# Forgekeeper MGPU Transport

A Windows D3D12 library and executable example for offloading texture work to a
different physical GPU. The source GPU exports a texture through a shared
cross-adapter heap. The worker GPU imports it, executes an actual HLSL compute
shader, and returns the output. GPU queue waits and signals order both
directions without an intervening CPU wait. The example reads back only the
final result and verifies all 262,144 words.

## Build and run

Install Visual Studio 2022 or its Build Tools with Desktop development with
C++ and a Windows SDK, plus CMake. Use a Windows x64 system with two physical
D3D12 adapters. From the repository root:

    cmake -S . -B build -A x64
    cmake --build build --config Release

Find the PCI locations of the two intended adapters in Device Manager. On
NVIDIA systems, the optional inventory command is:

    nvidia-smi --query-gpu=name,pci.bus_id --format=csv

Pass the full source and worker PCI bus IDs (format 00000000:BB:DD.F, as below;
substitute your adapters):

    .\build\Release\mgpu_roundtrip.exe 00000000:03:00.0 00000000:15:00.0

A successful run prints PASS, actual compute, zero mismatches, and eight
completed queue operations. It exits nonzero for unsupported hardware or
failed validation. Passing the same adapter twice is a negative control; it
must exit nonzero. No vendor SDK, driver modification, admin access, model,
game, or game files are required.

## Reuse the transport

The implementation is header-only under src/addons/dlss5/mgpu_phase1.
Start with texture_transport.hpp and the executable example. Create a transport
for each direction, pass an explicit allocation budget and resource states,
and retain both owners until the queue fences complete and the recording is
retired. The code rejects ambiguous physical device selection and unsupported
texture formats or layouts rather than silently choosing the display adapter.

## What is verified

The original implementation was exercised on physical hardware in November
2026. The isolated public candidate was rebuilt with MSVC and verified in
December 2026 on two RTX 5060 Ti cards and one RTX 4060 Ti. All six ordered pairings passed:
1 MiB each direction, eight real
queue operations, zero data mismatches and three retired submission generations.
The same-device control was rejected. The command reports CPU-observed
end-to-end completion time, not isolated PCIe throughput.

This release is the transport layer. It does not claim cross-process frame
generation, game integration, DLSS/NGX evaluation, peer-to-peer DMA, pooled
VRAM, or a validated ComfyUI workflow. Those are separate acceptance checks.

## License

MIT. See LICENSE and NOTICE.md.

## Cross-adapter timing and correctness benchmark

The standalone [108-case D3D12 benchmark](benchmarks/d3d12-transport/README.md)
verifies 1, 4 and 16 MiB transfers with same-adapter controls. It reports
per-queue GPU timings and verified bytes separately from host wait time.

## Field reports

- [WoW render/display split and VRoid Studio DLAA feed](docs/render-display-and-dlaa-field-notes.md)
