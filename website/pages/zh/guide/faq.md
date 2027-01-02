---
title: 常见问题
---

**Q：应用里没有我想看的片？**

应用本身不含任何影视内容，片库、账号全部来自你自己的 fnOS 服务器。

**Q：必须开开发者模式吗？**

商店版不需要，直接从 [Microsoft Store](https://apps.microsoft.com/detail/9p0lknb77kf3) 安装即可。只有侧载版需要在 Xbox 上开启开发者模式（Dev Home，免费）。

**Q：解码能力？**

播放层是自移植的 Kodi 22.0 播放内核（2.0.0 起基线 22.0rc2-Piers，原 21.1-Omega；ffmpeg 解封装 + D3D11VA/DXVA 硬解），解码能力取决于主机的
硬件解码器：

| 编码格式 | 最大分辨率和帧速率 | 支持的最高配置文件 | 控制台支持 |
|---|---|---|---|
| H.264 | 1920×1080 @ 60fps | 高 | 所有控制台 |
| HEVC（H.265） | 3840×2160 @ 60fps | Main、Main10 | 所有主机（Xbox One 除外） |
| VP9 | 3840×2160 @ 60fps | 配置文件 2（8 和 10 位） | Xbox One X、Xbox Series X、Xbox Series S |
| VC-1 / MPEG-2 / MPEG-4 | 1920×1080 @ 60fps | — | 所有控制台 |

[微软文档：Xbox 上支持的技术（UWP）](https://learn.microsoft.com/zh-cn/windows/uwp/apps-for-xbox/supported-technologies)  
[微软文档：Xbox 上的 4K 视频播放](https://learn.microsoft.com/zh-cn/windows/uwp/audio-video-camera/hevc-xbox)

上表是微软的平台支持矩阵；表中“Xbox One”指初代 Xbox One，Xbox One S/X 支持 4K HEVC/HDR10
（见第二份文档）。本项目在声明 `hevcPlayback` 能力后内存配额约 3.25 GB，4K 直连已在
Xbox Series 实机验证；One 系列与 4K60 未实机验证。

**Q：出问题怎么反馈？**

附上症状描述与复现步骤，在 [Issues](https://github.com/loommii/nas-cinema/issues) 里提。
