---
title: 安装指南
---

两个发行版，**功能完全一致，只差安装方式**：

| 版本 | 面向 | 获取方式 | 说明 |
|---|---|---|---|
| **商店版**（免费） | 所有人 | [Microsoft Store](https://apps.microsoft.com/detail/9p0lknb77kf3) 下载，或主机商店搜「NAS 影院」 | 免开发者模式，自动更新 |
| **侧载版** | 开发者 / 想自己装 | [GitHub Releases](https://github.com/loommii/nas-cinema/releases) 下载 zip | 需要主机开启开发者模式 |

> 需要你自己的 fnOS 服务器 + 账号；应用不含任何影视内容。

## 商店版 {#store-edition}

- Xbox：主机商店搜 **NAS 影院**，或直接打开 [微软商城页面](https://apps.microsoft.com/detail/9p0lknb77kf3) → 安装 → 打开，填自己的飞牛服务器地址登录

## 侧载版（零售机 + 开发者模式） {#sideload-edition-retail-console-developer-mode}

从 [Releases](https://github.com/loommii/nas-cinema/releases) 下载最新的 `NasCinema-<版本>-x64.zip`，解压后得到：

```
NasCinema_<版本>_x64.msix    主程序（安装后应用名显示为「NAS 影院」）
Dependencies\x64\             框架依赖（VCLibs，首次安装需要）
安装说明.md                    同样的步骤，离线版
```

两种方式**任选一种**，效果一样。

### 方式一：拖入开发者页面（不用命令行） {#method-1-drag-into-the-device-portal-no-command-line}

1. 主机：Dev Home → **Remote Access**，勾选启用，记下 **IP / 用户名 / 密码**
2. 电脑浏览器打开 `https://<主机IP>:11443`，用上面这组凭据登录
3. 进 **My games & apps** → 右上角 **Add**，弹出「Deploy or Install Application」
4. 把 `.msix` 拖进虚线框（或点「选择文件」）；点 **Next** 安装
5. 若提示缺少依赖（`0x80073CF3`），把 `Dependencies\x64` 里的 `.appx` 依次拖进去装好，再装一次 `.msix`

<AppImage src="/screenshots/device-portal.png" alt="Device Portal 部署界面" />

### 方式二：命令行（在解压后的目录里执行） {#method-2-command-line-run-inside-the-extracted-folder}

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
