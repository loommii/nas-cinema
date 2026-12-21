---
title: Privacy Policy
---

**Effective date: December 21, 2026**

"NAS Cinema" (the "App") is a big-screen video app for Xbox that works with your own fnOS media server. The App contains no video content and does not operate any server: your library, account and playback data all come from the fnOS server you enter and sign in to.

We take your privacy seriously. This policy explains what information the App processes, why, how it is stored and protected, and how you can manage it.

## Information we do not collect

- The App contains **no analytics, statistics, advertising or crash-reporting SDKs** and sends no usage data, device identifiers, crash reports or location information to the developer or any third party.
- The App **does not send your videos, watch history or account passwords to the developer or any third party**. This data only flows between the fnOS server you enter and sign in to and this device.
- The App contains no video content; your library, account and watch history come from your own fnOS server.

## Information the App processes

To connect to and play from your own media server, the App processes the following information only as needed.

### Data stored on this device

- Server address, username and sign-in credential (token)
- Connected account and server lists (host, username, token)
- Search history (up to 10 recent entries)
- Local caches of list sorting and layout, card style and playback preferences
- Language name cache (`lang.json`), external subtitle cache (`sub-<guid>.<ext>`) and runtime logs (`playback.log`, rotated at about 20 MB)

All of the above is stored in the App's private local storage on this device, **never leaves your device**, and is not uploaded to the developer. **Passwords are not saved**; after sign-in only the token returned by the server is kept.

### Information sent to your server

To complete sign-in, playback and account sync, the App sends the following to the fnOS server you enter and sign in to:

- At sign-in: server address, username and password (sent as a SHA-256 digest to newer servers, or as the plain password to older servers)
- During playback: play requests and playback progress (position, selected audio and subtitle tracks, resolution, etc.)
- Account actions: watched and favorite marks, and deletion of playback records
- Account preferences: sorting and layout of library, folder, favorites and episode lists; card style switches; preferred subtitle and audio languages
- Search: the keyword you submit in the App

This information is **sent only to the fnOS server you enter and sign in to**, to provide the features you request; the developer cannot access it and does not receive it. Its storage, use and deletion are managed by your fnOS server.

### IP address

When communicating with your fnOS server, the network layer automatically carries the device/server IP address to establish connections, discover the media server on the local network (mDNS), and let the server record playback requests. This communication happens between your device and **your own server**; the App does not send your IP address to the developer or any third party.

The App connects to the server using the address and scheme you enter (defaulting to `http://` when no scheme is given); you can also enter an `https://` address to connect over HTTPS. HTTPS is recommended for remote access.

### Permissions

- **internetClient**: access the media server you entered (including remote access).
- **privateNetworkClientServer**: access the fnOS media server on your local network and mDNS discovery.
- **hevcPlayback**: enable 4K HEVC hardware decoding playback on Xbox.

The App does not access the camera, microphone, contacts, location, file system or other data unrelated to playback.

## Storage and security

- Local data is stored in the App's private local storage (Windows app local settings and local folder), which other apps cannot directly access.
- Sign-in credentials (token) are not written to runtime logs; the App does not save passwords.
- Communication with your server is governed by the address and scheme you enter (see "IP address"); `https://` is recommended for remote access.
- The App has no developer server or cloud database and stores no user data accessible to the developer.

## Third-party services and sharing

- The App contains no third-party SDKs, analytics or advertising components and does not sell, share or transfer your personal information to the developer or any third party.
- The App does not open external web pages or access network addresses unrelated to the fnOS server you enter.
- All sign-in, media and playback data is exchanged only between your device and your own fnOS server; data processing on the server side is governed by the fnOS terms of service you use.

## Your rights and controls

- **Access and correction**: you can view the account and server lists, settings and playback records in the App, and view or modify your account profile, library and playback records on your fnOS server.
- **Deletion**: you can sign out, remove accounts or servers or clear search history in the App at any time, or uninstall the App to delete all local data (see the next section).
- **Withdrawing consent**: you may choose not to sign in to any server, not to grant network permissions (the App will not work), or deactivate your account on the fnOS server.
- **Contact us**: if you have questions about this policy or how your information is handled, contact us using the details below.

## Retention and deletion

- Sign-in state, account/server lists, search history, caches and logs stored on this device can be removed by signing out or removing accounts/servers, clearing search history in the App, or by uninstalling the App (or clearing app data); logs rotate automatically and only the two most recent files are kept.
- Accounts, libraries, watch history and preferences on your server are managed by your own fnOS server; see your server settings for how to delete them.

## Children's privacy {#children-s-privacy}

The App does not collect any personal information from children.

## Changes to this policy

If this policy changes, we will update this page and revise the effective date above.

## Contact

If you have questions about this privacy policy, please contact us via [GitHub Issues](https://github.com/loommii/nas-cinema/issues).
