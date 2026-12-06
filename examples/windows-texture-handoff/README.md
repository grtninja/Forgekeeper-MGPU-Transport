# Forgekeeper Windows texture handoff

A standalone Windows test harness for exporting a D3D12 texture after a
fence, importing it as a D3D11 shader resource, and retaining its GPU
resource through a Node-API ownership boundary. See [provenance](NOTICE.md).

Build from an MSVC x64 shell with the Windows SDK. CMake builds the native
test by default. Provide a matching local Node SDK (headers and x64 import
library) to also build the Node-API ownership test.

    cmake -S . -B build "-DNODE_SDK=<local node-gyp SDK directory>"
    cmake --build build --config Release
    ctest --test-dir build -C Release --output-on-failure

## Verified scope

On Dec. 6, 2026, the hardware run at tested source commit
`d84545ad78db563106a77a265d36aafe8646211e` used one physical RTX 5060 Ti
on Windows x64. CTest passed both targets: 27 native checks across
RGBA8/BGRA8/RGBA16F and 29 Node-API lifetime checks. The provenance and
documentation update changes no compiled or test source.

This proves same-adapter texture transport and ownership, not cross-GPU
presentation. The sharedTexture boundary contract is included as source;
no Electron runtime or presentation, neural rendering, or frame
generation is tested or bundled.
