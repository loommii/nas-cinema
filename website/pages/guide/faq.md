---
title: FAQ
---

**Q: I can't find the movies I want in the app?**

The app contains no video content of its own. Your library and account come entirely from your own fnOS server.

**Q: Do I have to enable developer mode?**

Not for the Store edition — install it straight from the [Microsoft Store](https://apps.microsoft.com/detail/9p0lknb77kf3). Only the sideload edition requires developer mode on Xbox (Dev Home, free).

**Q: Decoding capability?**

The playback layer is a port of the Kodi 22.0 player core (2.0.0 baseline: 22.0rc2-Piers, upgraded from 21.1-Omega; ffmpeg demuxing + D3D11VA/DXVA hardware decoding). Decoding capability depends on the console's hardware decoder:

| Codec | Max resolution and frame rate | Highest profile | Console support |
|---|---|---|---|
| H.264 | 1920×1080 @ 60fps | High | All consoles |
| HEVC (H.265) | 3840×2160 @ 60fps | Main, Main10 | All consoles (except Xbox One) |
| VP9 | 3840×2160 @ 60fps | Profile 2 (8 and 10 bit) | Xbox One X, Xbox Series X, Xbox Series S |
| VC-1 / MPEG-2 / MPEG-4 | 1920×1080 @ 60fps | — | All consoles |

[Microsoft docs: Supported technologies on Xbox (UWP)](https://learn.microsoft.com/en-us/windows/uwp/apps-for-xbox/supported-technologies)  
[Microsoft docs: 4K video playback on Xbox](https://learn.microsoft.com/en-us/windows/uwp/audio-video-camera/hevc-xbox)

The table above is Microsoft's platform support matrix; "Xbox One" refers to the original Xbox One. Xbox One S/X support 4K HEVC/HDR10 (see the second document). After declaring the `hevcPlayback` capability, the memory quota is about 3.25 GB; 4K direct play has been verified on a real Xbox Series console. Xbox One family and 4K60 have not been verified on hardware.

**Q: How do I report a problem?**

Describe the symptom and steps to reproduce in [Issues](https://github.com/loommii/nas-cinema/issues).
