---
title: Installation Guide
---

Two editions, **identical features, different installation only**:

| Edition | For | How to get | Notes |
|---|---|---|---|
| **Store edition** (free) | Everyone | Install from [Microsoft Store](https://apps.microsoft.com/detail/9p0lknb77kf3), or search "NAS 影院" in the console store | No developer mode, automatic updates |
| **Sideload edition** | Developers / DIY | Download the zip from [GitHub Releases](https://github.com/loommii/nas-cinema/releases) | Requires developer mode on the console |

> You need your own fnOS server and account. The app contains no video content.

## Store edition

- Xbox: search **NAS 影院** in the console store, or open the [Microsoft Store page](https://apps.microsoft.com/detail/9p0lknb77kf3) → Install → Open, then enter your own fnOS server address to sign in

## Sideload edition (retail console + developer mode)

Download the latest `NasCinema-<version>-x64.zip` from [Releases](https://github.com/loommii/nas-cinema/releases). After extracting:

```
NasCinema_<version>_x64.msix    Main package (shown as "NAS 影院" after install)
Dependencies\x64\               Framework dependencies (VCLibs, needed for first install)
```

Pick **either** method — the result is the same.

### Method 1: Drag into the Device Portal (no command line)

1. On the console: Dev Home → **Remote Access**, enable it, note the **IP / username / password**
2. Open `https://<console-IP>:11443` in a browser on your PC and sign in with those credentials
3. Go to **My games & apps** → **Add** in the top right → "Deploy or Install Application"
4. Drag the `.msix` into the dashed box (or click "Choose file") and click **Next**
5. If it reports missing dependencies (`0x80073CF3`), drag each `.appx` from `Dependencies\x64` in first, then install the `.msix` again

<AppImage src="/screenshots/device-portal.png" alt="Device Portal deployment page" />

### Method 2: Command line (run inside the extracted folder)

First install (with framework dependencies):

```
deploy-xbox.cmd -ConsoleIp <console-IP> -User <username>
```

You will be prompted for the password (input is hidden). For upgrades, add `-SkipDeps`:

```
deploy-xbox.cmd -ConsoleIp <console-IP> -User <username> -SkipDeps
```

- Framework dependencies are required only for the first install; after that you can just drag the `.msix`.
- The same version cannot be installed over itself; uninstall the old version first. Uninstalling clears the sign-in state.
- Method 2 uninstalls the old version before installing, so the sign-in state is lost as well.
- Sideloading on Xbox does **not** require uploading a certificate.
