# Field notes: render/display split and DLAA feed

These are Windows observations, not features enabled by Forgekeeper MGPU Transport.
The standalone transport test has its own validation in the README.

## World of Warcraft: render and display on different adapters

On November 8, 2026, the retail DX12 client reported an RTX 4060 Ti as
its renderer while an RTX 5060 Ti drove the monitor. Samples matched to the game
process showed up to 99% 3D and 13-14% copy activity on the RTX 4060 Ti, with 3D
activity also on the display adapter. The recorded modules did not show MGPU
Bridge, RenoDX, or NGX. A second run with two RTX 5060 Ti cards showed
28% 3D and 3% copy on the render adapter and 4% 3D on the display adapter;
the RTX 4060 Ti was idle for the sampled game process.

To repeat the observation, identify the Windows adapter driving the monitor,
check the game log for the selected renderer, then sample per-process GPU engine
counters on both adapters. Record the topology and engine types alongside the
sampling window. Check a same-adapter run as a control. Do not infer frame
generation or its placement from 3D/copy activity.

## VRoid Studio: observed DLAA guide feed

On November 11, 2026, the local guide feed prepared color, depth and motion,
and logged delivery of 600 frames at 1278 x 1360 and 41.0 fps.
The D3D12-to-D3D11 output import failed in that run; the reverse sharing
route worked. This is feed evidence, not proof of cross-GPU neural evaluation,
frame generation, or native support by VRoid Studio. Do not treat feed
throughput as presented game FPS.

When repeating, count packets with valid color/depth/motion independently from
successful neural evaluations and presented frames. Report texture import status
and direction separately. This report does not distribute game files, captured
frames, injected add-ons, vendor binaries or local logs.
