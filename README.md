<p align="center">
    <img src="images/logo.png" alt="logo" height="128" width="128"/>
</p>
<p align="center">
  <b>NAS 影院</b> —— Xbox 连上家里的 NAS，好片开场。兼容 <a href="https://www.fnnas.com/">飞牛影视（fnOS）</a> 媒体服务器
</p>
<p align="center">
  <b>官网</b>：<a href="https://loommii.github.io/nas-cinema/zh/">中文</a> | <a href="https://loommii.github.io/nas-cinema/">English</a>
</p>
<p align="center">
<b><a href="#产品介绍">产品介绍</a></b>
|
<b><a href="#安装">安装</a></b>
|
<b><a href="#应用截图">截图</a></b>
|
<b><a href="#常见问题">常见问题</a></b>
</p>

- - -

<p align="center">
  <img src="https://img.shields.io/badge/Xbox-%E5%8E%9F%E7%94%9F%E5%BA%94%E7%94%A8-107C10?style=for-the-badge" alt="Xbox 原生应用">
  <a href="https://apps.microsoft.com/detail/9p0lknb77kf3"><img src="https://img.shields.io/badge/Microsoft%20Store-%E5%85%8D%E8%B4%B9%E4%B8%8B%E8%BD%BD-0067B8?style=for-the-badge" alt="Microsoft Store 免费下载"></a>
  <a href="https://github.com/loommii/nas-cinema"><img src="https://img.shields.io/badge/GitHub-nas--cinema-181717?style=for-the-badge&amp;logo=github&amp;logoColor=white" alt="GitHub 仓库"></a>
  <a href="https://loommii.github.io/nas-cinema/zh/"><img src="https://img.shields.io/badge/%E5%AE%98%E7%BD%91-nas--cinema-orange?style=for-the-badge" alt="官网"></a>
</p>

<br>

# 产品介绍

**NAS 影院** 是原生的 Xbox 大屏影视应用，兼容你自己的飞牛影视（fnOS）媒体服务器，
把家中 NAS 里的电影和剧集搬到电视上。

| 亮点 | 说明 |
|---|---|
| 🎮 **原生 Xbox 应用** | 从界面到播放层全部用 C++ 原生开发，直接运行在 Xbox 上，不是网页套壳 |
| 🎬 **原生 4K** | 4K 片源在主机上直接解码播放，画质原样送到大屏 |
| 📺 **零额外设备** | 不需要另配播放器、机顶盒或投屏，打开 Xbox 一个应用走完整个流程 |
| 🔒 **数据留在自己家** | 片库、账号与播放记录都在 NAS 上，应用只负责呈现，不收集、不上传任何内容 |

只需要一台 Xbox、一台电视和一台自己的服务器，就能在家中搭建属于自己的影院。


<br>

# 安装

<a href="https://apps.microsoft.com/detail/9p0lknb77kf3">
  <img
    src="images/en-us%20dark.svg"
    alt="Get it from Microsoft Store"
    width="200"
  />
</a>

两个发行版，**功能完全一致，只差安装方式**：

| 版本 | 面向 | 获取方式 | 说明 |
|---|---|---|---|
| **商店版**（免费） | 所有人 | [Microsoft Store](https://apps.microsoft.com/detail/9p0lknb77kf3) 下载，或主机商店搜「NAS 影院」 | 免开发者模式，自动更新 |
| **侧载版** | 开发者 / 想自己装 | 本仓库 Releases 下载 zip | 需要主机开启开发者模式 |

> Xbox开发者模式是免费，BiliBili搜索相关教程

### 商店版

- Xbox：主机商店搜 **NAS 影院**，或直接打开 [微软商城页面](https://apps.microsoft.com/detail/9p0lknb77kf3) → 安装 → 打开，填自己的飞牛服务器地址登录
- 需要你自己的 fnOS 服务器 + 账号；应用不含任何影视内容

### 侧载版（零售机 + 开发者模式）

从本仓库 **Releases** 下载最新的 `NasCinema-<版本>-x64.zip`，解压后：

```
NasCinema_<版本>_x64.msix    主程序（安装后应用名显示为「NAS 影院」）
Dependencies\x64\             框架依赖（VCLibs，首次安装需要）
安装说明.md                    同样的步骤，离线版
```

**安装**

两种方式**任选一种**，效果一样。

**方式一：拖入开发者页面（不用命令行）**

1. 主机：Dev Home → **Remote Access**，勾选启用，记下 **IP / 用户名 / 密码**
2. 电脑浏览器打开 `https://<主机IP>:11443`，用上面这组凭据登录
3. 进 **My games & apps** → 右上角 **Add**，弹出「Deploy or Install Application」
4. 把 `.msix` 拖进虚线框（或点「选择文件」）；点 **Next** 安装
5. 若提示缺少依赖（`0x80073CF3`），把 `Dependencies\x64` 里的 `.appx`
   依次拖进去装好，再装一次 `.msix`

![Device Portal 部署界面](images/xbox-device-portal.png)

**方式二：命令行（在解压后的目录里执行）**

首次安装（连同框架依赖）：

```
deploy-xbox.cmd -ConsoleIp <主机IP> -User <主机用户名>
```

会提示输入密码（输入时不回显）。以后升级加 `-SkipDeps` 跳过框架依赖：

```
deploy-xbox.cmd -ConsoleIp <主机IP> -User <主机用户名> -SkipDeps
```

- 首次安装必须带框架依赖；装过一次之后，**以后升级只拖 `.msix` 一个文件**。
- 同版本不能覆盖安装，升级前先在主机上卸载旧版；卸载会清掉登录态。
- 方式二的脚本会**先卸载旧版本再装**，所以登录态同样会丢。
- Xbox 侧载**不需要**上传证书。

<br>

# 应用截图

> 以下均为 **Xbox Series 实机**画面（1920×1080）。

<p align="center">
<img src="images/添加影视服务器.png" alt="添加影视服务器" width="49%">
<img src="images/扫码登录.png" alt="扫码登录" width="49%">
</p>
<p align="center">
<img src="images/首页.png" alt="首页" width="49%">
<img src="images/动漫详情页.png" alt="详情页" width="49%">
</p>
<p align="center">
<img src="images/4K支持.png" alt="4K 播放" width="49%">
</p>

<br>

# 常见问题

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
附上症状描述与复现步骤，在 Issues 里提。

<br>

# 免责声明

- 应用本身不提供任何影视资源，片库、账号与内容全部来自你自己的 fnOS 服务端。
- 请遵守你所在地区的法律法规与飞牛的服务条款；因使用本软件产生的一切后果由使用者自负。

# Acknowledgement

- [飞牛影视（fnOS）](https://www.fnnas.com/) —— 接口语义与视觉基准的参考来源
- [Kodi](https://kodi.tv/) —— 播放层（`NasCinema/src/kodi/`）移植自 Kodi 22.0rc2-Piers（原 21.1-Omega）
- Microsoft —— UWP / MSBuild / Device Portal 文档；Xbox 系统虚拟键盘与 D2D 渲染平台事实；
  手柄提示图标来自 [Fluent UI System Icons](https://github.com/microsoft/fluentui-system-icons)（MIT，© Microsoft Corporation，
  许可证见 `NasCinema/Assets/fn/FluentUI-Icons-LICENSE.txt`）

# License

本项目以 **GNU Affero General Public License v3.0（AGPL-3.0）** 发布，全文见 [LICENSE](LICENSE)。


> 注意：`NasCinema/Assets/fn/` 下的界面素材版权归各自权利人所有，不在本许可证的授权范围内；
> `NasCinema/src/kodi/` 下按 Kodi 移植的文件遵循其原有 `GPL-2.0-or-later`（逐文件见 SPDX 头）；
> 第三方依赖（ffmpeg / libass / freetype / harfbuzz / fribidi）各自遵循其原有许可证。

---

<p align="center">
  如果觉得 <b>NAS 影院</b> 好用，或有启发和参考，都欢迎到 GitHub 点个 Star 支持一下
</p>
<p align="center">
  <a href="https://github.com/loommii/nas-cinema"><img src="https://img.shields.io/badge/Star-%E6%94%AF%E6%8C%81%E4%B8%80%E4%B8%8B-181717?style=for-the-badge&amp;logo=github&amp;logoColor=white" alt="Star 支持一下"></a>
</p>
