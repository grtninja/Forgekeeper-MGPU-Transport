# D3D12 transport benchmark

This is the benchmark Forgekeeper first ran on physical hardware on November
8, 2026, extracted from the original adapter/transport lab. It is a separate
test from the top-level round trip: this suite measures copies and verifies
each byte, while the round trip performs an HLSL compute step on the other GPU.

## Run it

Build from the repository root on Windows with the MSVC x64 toolchain:

    cmake -S . -B build -A x64
    cmake --build build --config Release
    ctest --test-dir build -C Release --output-on-failure

The self-test checks parser, texture verification and fence-timeout behavior
without creating a D3D12 device. Find the three real NVIDIA adapter PCI addresses
in Device Manager or with nvidia-smi. Pass them explicitly; the benchmark
rejects ambiguous or software adapters and does not assume GPU ordinals agree
across APIs. Substitute your addresses for these examples:

    pwsh -File benchmarks/d3d12-transport/run-suite.ps1 -Executable build/Release/mgpu_transport_bench.exe -Adapters 00000000:01:00.0,00000000:03:00.0,00000000:15:00.0

Choose a new output directory with -OutputDirectory if rerunning. The suite
runs 1, 4 and 16 MiB with a warmup and three measured samples per pair and size.
JSON reports six ordered cross-adapter pairs and three same-adapter controls,
including per-queue GPU timestamps, host wait time, and full setup/copy/verify
time. Unsupported or corrupt copies fail; missing timestamp measurements are
counted separately. Exact measurements are not portable performance guarantees.

## What it demonstrates

The original run on two RTX 5060 Ti and one RTX 4060 Ti passed all 108 cases,
including 72 cross-adapter cases and 36 same-adapter controls, with zero byte
mismatches. This proves D3D12 shared-resource transfer on those adapters.
Queue timings do not identify the physical transfer mechanism. This does not
claim native peer-to-peer DMA, VRAM pooling, game frame generation or neural
evaluation. For game or inference use, place and measure the actual workload
on the selected adapter after validating its native integration.

The released source contains the original copy/verification/selection path,
not the workstation lab's unrelated experimental modes or private logs.

The extracted standalone tool was rebuilt and rerun on December 6, 2026 on
the same three physical GPU models. All 108 cases passed again, with no
mismatches and successful timestamp queries on every source and target queue.
