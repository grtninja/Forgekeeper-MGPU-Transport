# Working on the transport

Build from a clean checkout on Windows before submitting changes. A compiler
pass is not a GPU pass: verify the existing roundtrip on two real physical
adapters and report the actual adapter models and mismatch count. Treat
rendering, frame generation, a vendor SDK feature and a queue submission as
distinct claims. Do not commit build products, credentials, local logs or
machine paths.
