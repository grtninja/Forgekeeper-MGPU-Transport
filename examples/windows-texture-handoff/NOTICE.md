# Provenance

The Windows texture-handoff implementation and physical validation harness
were developed in Forgekeeper's November 2026 multi-GPU work. This standalone
candidate is not a copy of MGPU_Link and does not extract VRM Sandbox code.

The original integration was based on [FoveatedDLSS5](https://github.com/maximedgoulet/FoveatedDLSS5/tree/4fcb312d1054291cd992bc849cb0e9244d0e21ee),
which traces to [RenoDX](https://github.com/clshortfuse/renodx).
The upstream MIT copyright and license remain in LICENSE. The
Electron sharedTexture boundary is documented as C++ contract source only;
no Electron runtime, vendor binary, game hook, game assets, private
configuration or raw hardware logs are redistributed.
