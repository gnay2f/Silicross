# Changelog

## Initial public research snapshot

Based on the Stela v0.5.0 source revision and the December 7, 2026 development checkpoint.

- Added Phoenix2 firmware catalog entries and verification for thirteen vendor inputs.
- Added an experimental Phoenix2 AMDGPU and RADV build path with native archive admission and deterministic build identity.
- Added isolated Scout and Observer UEFI discovery tools and pre-exit DMA ownership refusal for both AMD-Vi and Intel VT-d.
- Extended hosted AIR translation checks for workgroup ordering, multidimensional IDs and GFX1103 wave32 and wave64 generation.
- Integrated hosted Phoenix2 xHCI, AX88179 and guest ECM/NCM compatibility work. Physical USB and live guest networking remain unqualified.
- Deferred the proposed Phoenix2 display integration. Physical startup, native GPU submission and accelerated macOS remain unsupported.
