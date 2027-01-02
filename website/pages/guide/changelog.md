---
title: Changelog
---

Release notes for every version of NAS Cinema. Sideload packages can be downloaded from each entry below; all versions are also published on [GitHub Releases](https://github.com/loommii/nas-cinema/releases). For first-time installation, see the [Installation Guide](/guide/install).

## Current versions {#current-versions}

- **Microsoft Store**: v1.8.0.0 (available)
- **Open source / sideload**: v2.1.0.0 ([GitHub Releases](https://github.com/loommii/nas-cinema/releases) available)

## v2.1.0.0 {#v2-1-0-0}

*2027-01-03* · [Download NasCinema-2.1.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v2.1.0.0/NasCinema-2.1.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v2.1.0.0)

Audio passthrough is here: movies with multichannel tracks such as Dolby Digital or DTS can now send the original audio straight to an AVR or soundbar for decoding, instead of the console mixing everything down to two channels first. Under Advanced there is a new Audio passthrough setting with Auto, Force on and Off. Auto turns it on only when the device supports it; Force on helps when an AVR or soundbar is already connected but auto-detection misses it. If passthrough cannot start or fails mid-playback, output falls back to regular PCM so you never lose sound; it pauses at non-1x speeds and resumes when you return to 1.0x.

Dolby Vision output arrives on Xbox: Image display under Advanced gains a fourth option, Dolby Vision, to output in Dolby Vision on supported TVs; Auto, SDR and HDR stay as before. When the device or source does not support it, playback falls back to a standard picture instead of going black.

Note: lighting up an AVR over audio passthrough and real Dolby Vision output were limited by the test setup (no HDMI AVR or Dolby Vision TV here), so they are not verified on real hardware and will be checked in a later release. If picture or sound looks wrong, switch back to Auto or send feedback.

Upgrade: install directly from 2.0.0.0 — no uninstall needed, servers and accounts are kept.

## v2.0.0.0 {#v2-0-0-0}

*2027-01-02* · [Download NasCinema-2.0.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v2.0.0.0/NasCinema-2.0.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v2.0.0.0)

A major upgrade of the playback engine: the core moves from Kodi 21.1 to Kodi 22 and switches to FFmpeg 9. Demuxing, decoding, subtitle rendering and audio sync all run on the new implementations, for steadier playback and broader source compatibility.

Subtitles in transcoded streams now handle segmented HLS timestamp mapping and wrap-around correctly, so timing stays accurate. Subtitle line spacing follows the subtitle style as a whole — boxed subtitles no longer get an extra gap — and subtitle files without a resolution tag now render correctly.

When audio starts slightly behind video, the playback clock now catches up instead of muting or dropping frames, so the opening words are not lost. Audio-video sync is steadier at non-1x speeds, and pausing, changing quality or changing frame rate switches more smoothly.

Note: this is a major playback-engine update, so a few sources may behave slightly differently from the previous version — please report anything that looks off. On-device validation of HDR10 / 4K output was limited by the test display and will follow in a later release; Audio passthrough and Dolby Vision output are still unsupported.

Upgrade: install directly from 1.9.1.0 — no uninstall needed, servers and accounts are kept.

## v1.9.1.0 {#v1-9-1-0}

*2027-01-01* · [Download NasCinema-1.9.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.9.1.0/NasCinema-1.9.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.9.1.0)

When a server fails to connect, a connection-failed dialog now appears: choose OK to stay on the server list, or choose Remove Server to delete a manually added server (you will be asked to confirm first).

Fixed a bug where removing a manually added server could leave it in the list. While a connection check is still in progress, the app now tells you to wait instead of letting you open the add-server page mid-check.

Upgrade: install directly from 1.9.0.0 — no uninstall needed, servers and accounts are kept.

## v1.9.0.0 {#v1-9-0-0}

*2026-12-31* · [Download NasCinema-1.9.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.9.0.0/NasCinema-1.9.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.9.0.0)

The server picker now finds your fnOS media servers on the same local network automatically, so your NAS shows up as soon as you open the page — just select it and sign in instead of typing the address by hand. A spinner appears next to the title while scanning, manually added servers carry a "手动添加" tag in the corner, and tapping a server checks the connection first: if it cannot connect, you stay on the page with a message.

Playback speed is now remembered per movie or series: once you pick a speed, reopening the video, moving to another episode in the same season, switching quality, or retrying after an error keeps your choice. Live channels always play at normal speed and do not remember a speed.

## v1.8.0.0 {#v1-8-0-0}

*2026-12-31* · [Download NasCinema-1.8.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.8.0.0/NasCinema-1.8.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.8.0.0)

The player settings now include an Advanced section for audio channel and video display options.

Audio channel offers Stereo and Surround: Stereo mixes multichannel sources down to two-channel output, handy when you only have two speakers or headphones; Surround follows your device's channel count and keeps the current output.

Video display offers Auto, SDR and HDR: SDR always outputs SDR and tone-maps HDR sources; Auto and HDR play HDR10 sources in HDR10 when your display supports it and fall back to SDR otherwise. Changing either option resumes from where you are — no need to find your spot again — and the choice is saved globally for all videos. The unsupported Audio passthrough and Dolby Vision entries are greyed out and cannot be selected.

NAS Cinema is also now available on the Microsoft Store, so Xbox users can search for "NAS 影院" in the console store and install it without enabling developer mode. The Store has now updated to v1.8.0.0 — you can also download the sideload package below.

Upgrade: install directly from 1.7.5.0 — no uninstall needed, servers and accounts are kept.

## v1.7.5.0 {#v1-7-5-0}

*2026-12-28* · [Download NasCinema-1.7.5.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.5.0/NasCinema-1.7.5.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.5.0)

Folder pages now show the current folder path along with quick "Favorite" and "Watched" buttons, so you can take action without opening an item first. Folders with playback history also show your viewing progress.

Favorite and watched states are reflected right on the buttons, and failed actions revert automatically.

Upgrade: install directly from 1.7.4.0 — no uninstall needed, servers and accounts are kept.

## v1.7.4.0 {#v1-7-4-0}

*2026-12-27* · [Download NasCinema-1.7.4.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.4.0/NasCinema-1.7.4.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.4.0)

The "All Episodes" page now groups episodes in blocks of 30 at the top (for example "1 - 30", "31 - 60"). Selecting a block jumps the list to those episodes, and the highlighted block follows the episode you're on.

This replaces the season switcher that previously appeared on that page, and the list opens at the episode you were watching.

Upgrade: install directly from 1.7.3.0 — no uninstall needed, servers and accounts are kept.

## v1.7.3.0 {#v1-7-3-0}

*2026-12-27* · [Download NasCinema-1.7.3.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.3.0/NasCinema-1.7.3.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.3.0)

When a video can't be played with the usual hardware path, the player now falls back to software rendering so you can still watch it.

If no renderer works at all, playback no longer stays on a black screen — you'll see a clear message and can choose "Switch Quality" on the error page to try a transcoded stream instead.

Upgrade: install directly from 1.7.2.0 — no uninstall needed, servers and accounts are kept.

## v1.7.2.0 {#v1-7-2-0}

*2026-12-27* · [Download NasCinema-1.7.2.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.2.0/NasCinema-1.7.2.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.2.0)

Software decoding now handles interlaced video properly — 1080i and other interlaced sources no longer show combing when using Software decoding.

Also fixed: software decoding some videos with an odd width could leave the rightmost column of colour off.

Upgrade: install directly from 1.7.1.0 — no uninstall needed, servers and accounts are kept.

## v1.7.1.0 {#v1-7-1-0}

*2026-12-26* · [Download NasCinema-1.7.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.1.0/NasCinema-1.7.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.1.0)

Season pages have been reworked and are easier to browse now.

Episodes are shown as large cards in a horizontal row, with the episode title, description, length and quality below each card. Watched episodes are marked, and partly watched ones show a progress bar. When a season has many episodes, range tabs appear in groups of 30, and an "All" entry appears when there are more than 7 groups. A cast row has been added at the bottom — press A on a person to open their page. The page title now shows the show name and season number, the background uses the show's blurred backdrop, and the favorite button is no longer shown on season pages.

Also fixed: the Play button on a season page now starts the episode it shows — previously it could show a resume episode but start from episode 1; the Play button on TV show pages now reflects the resume episode instead of always showing "Episode 1"; opening an MP4 could take about 30 seconds and then fail; and the playback info panel no longer briefly shows software decoding right after playback starts.

Upgrade: install directly from 1.7.0.0 — no uninstall needed, servers and accounts are kept.

## v1.7.0.0 {#v1-7-0-0}

*2026-12-26* · [Download NasCinema-1.7.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.7.0.0/NasCinema-1.7.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.7.0.0)

You can now choose the decoding mode in the player settings.

Open Settings → Decoding mode from the player menu to pick Hardware or Software. Hardware is the default — efficient and low-power; Software works with more video formats and is handy when hardware playback misbehaves. Switching restarts playback from where you were, so you don't lose your place. The choice is remembered per video, and the playback info panel shows whether hardware or software decoding is in use.

Also fixed: 10-bit videos decoded in software could turn green and nearly freeze.

Upgrade: install directly from 1.6.2.0 — no uninstall needed, servers and accounts are kept.

## v1.6.2.0 {#v1-6-2-0}

*2026-12-25* · [Download NasCinema-1.6.2.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.6.2.0/NasCinema-1.6.2.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.6.2.0)

You can now pick the video codec used for transcoding under Settings → Playback preferences.

There are three choices: Auto, H.265 (HEVC) and H.264. The default "Auto" lets the server decide and plays exactly as before; after choosing HEVC or H.264, newly started transcoded playback uses that codec, which helps when a TV or console decodes one codec in hardware better than the other. If the server rejects the chosen codec, the app automatically retries with "Auto" and shows a "current video codec unavailable, fell back to Auto" notice.

Also fixed: changing quality after jumping straight into a movie from Continue Watching on the home screen could fail with "failed to switch resolution".

Also fixed: after switching to a transcoded quality, if the video's segment links became invalid, playback used to end and show the "finished" screen. It now shows a "link invalid" message with a Retry button, and pressing Retry starts the video again.

Upgrade: install directly from 1.6.1.0 — no uninstall needed, servers and accounts are kept.

## v1.6.1.0 {#v1-6-1-0}

*2026-12-24* · [Download NasCinema-1.6.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.6.1.0/NasCinema-1.6.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.6.1.0)

Long text in the audio, subtitle and quality lists on the player no longer runs together.

When picking an audio track or subtitle, the language name on the left is no longer covered by a long description on the right: the description now takes at most about half the row, and when it doesn't fit it is shortened in the middle while keeping the start and the end. The two sides stay in their own place and no longer overlap.

Upgrade: install directly from 1.6.0.0 — no uninstall needed, servers and accounts are kept.

## v1.6.0.0 {#v1-6-0-0}

*2026-12-24* · [Download NasCinema-1.6.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.6.0.0/NasCinema-1.6.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.6.0.0)

Cloud storage and STRM files can now be played directly, and playback is steadier too.

Files on cloud drives (Baidu, Alibaba, 115, Quark, 123 and others) play over a direct cloud link by default — faster and lighter on traffic. If colors or audio look off, switch to "NAS proxy playback" from the cloud button at the bottom of the player; playback restarts from the current position. STRM files always use the direct link, and pressing the cloud button shows a notice that it is playing directly.

A cloud icon now appears at the bottom of the player, and the playback info panel shows whether you are on "Cloud direct playback" or "STRM direct playback". A spinning loader shows while starting and buffering. When the network fluctuates or the cloud link is slow, the player prefetches and caches upcoming content in the background (up to 1 GB of temporary space, cleared when playback ends).

Upgrade: install directly from 1.5.10.0 — no uninstall needed, servers and accounts are kept.

## v1.5.10.0 {#v1-5-10-0}

*2026-12-23* · [Download NasCinema-1.5.10.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.10.0/NasCinema-1.5.10.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.10.0)

The "View all" link on the "Playback info" card in the detail page now opens the full stream list.

Press A to open it: every video, audio and subtitle stream in the file is listed — codec, resolution, frame rate, bitrate and color details for video; language, channels, sample rate and bitrate for audio; language, codec and default/forced/external flags for subtitles. Use Up/Down to scroll and B to go back.

Upgrade: install directly from 1.5.9.0 — no uninstall needed, servers and accounts are kept.

## v1.5.9.0 {#v1-5-9-0}

*2026-12-23* · [Download NasCinema-1.5.9.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.9.0/NasCinema-1.5.9.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.9.0)

You can now set skip intro and skip outro times for TV episodes.

Open the settings page from the playback controls, and under the autoplay section you'll find "Intro length" and "Outro length" rows. You can set the intro to the current playback time or the outro to the time remaining, or pick a length yourself. Times over 10 minutes can't be set from the current position — pick them manually instead.

Once set, episodes in that season skip the intro automatically, jump to the next episode when the outro begins, and the progress bar marks where the intro and outro are.

Upgrade: install directly from 1.5.8.0 — no uninstall needed, servers and accounts are kept.

## v1.5.8.0 {#v1-5-8-0}

*2026-12-23* · [Download NasCinema-1.5.8.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.8.0/NasCinema-1.5.8.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.8.0)

Cards in the "Continue Watching" row on the home page now support a long-press menu.

A short press still resumes playback as before. Hold A for about 0.8 seconds (or just press X) and a menu opens for that card: remove it from Continue Watching, view the details, play from the start, mark it as watched or unwatched, add or remove it from favorites, or cancel. The favorite and watched entries change their label to match the current state.

On an episode card, "View Details" opens the season it belongs to; on a video file card it opens the folder the file is in; on a movie card it opens the movie's detail page. Live channel cards only show remove, favorite and cancel.

Upgrade: install directly from 1.5.7.0 — no uninstall needed, servers and accounts are kept.

## v1.5.7.0 {#v1-5-7-0}

*2026-12-23* · [Download NasCinema-1.5.7.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.7.0/NasCinema-1.5.7.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.7.0)

Movie pages now show how far you've watched.

For a movie you're partway through, a progress bar appears below the description with the time left ("剩余 xx") next to it, so you can tell at a glance where you are and how much is left. It doesn't show for movies you haven't started or have already finished.

Upgrade: install directly from 1.5.6.0 — no uninstall needed, servers and accounts are kept.

## v1.5.6.0 {#v1-5-6-0}

*2026-12-23* · [Download NasCinema-1.5.6.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.6.0/NasCinema-1.5.6.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.6.0)

This release reworks the movie, TV show, season and person detail pages: descriptions open in full, and the background behavior has been reworked too.

The description on movie, season and person pages can now be selected. Move the focus onto it and press A to open the full text across the screen, with the cover image, title and body laid out cleanly. Scroll with the direction keys, and press B to return with the focus still on the description.

The description dialog on TV show pages uses the same full-screen layout now — the old small panel and its close button are gone.

Detail page backgrounds are now differentiated: movie and TV show pages show the cover image clearly. It stays bright while the focus is on the description, Play, favorite or watched, and dims when the focus moves to season cards, cast, subtitles or audio options. Season and person pages sit on a blurred cover image.

Movie pages show the title logo when there is one, and fall back to the plain title otherwise. Favorite and unfavorite notices on movie pages now pop up the same way as on TV show pages; a failed favorite also shows a notice and puts the heart back.

Upgrade: install directly from 1.5.5.0 — no uninstall needed, servers and accounts are kept.

## v1.5.5.0 {#v1-5-5-0}

*2026-12-22* · [Download NasCinema-1.5.5.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.5.0/NasCinema-1.5.5.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.5.0)

This release brings the privacy policy into the app, so you don't have to leave the TV to read it.

The About page has a new layout: the title sits at the top left, the logo, version and description are centered, and a new "Privacy Policy" button sits below. It opens a full-text page you can scroll up and down, with clear headings, effective date, sections and lists, and a scroll indicator on the right showing how far you've read. The direction keys on your remote or controller scroll it, and B goes back.

The sign-in page also has a line at the bottom — "By signing in you agree that you have read the Privacy Policy" — where the Privacy Policy can be selected on its own and opened with A, so it is visible before you enter a server address for the first time. The full policy is shown inside the app: no internet connection needed and no browser jump.

Upgrade: install directly from 1.5.4.0 — no uninstall needed, servers and accounts are kept.

## v1.5.4.0 {#v1-5-4-0}

*2026-12-21* · [Download NasCinema-1.5.4.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.4.0/NasCinema-1.5.4.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.4.0)

This release makes list scrolling feel snappier and re-lays out the startup screen shown when the server cannot be reached.

Scroll animations are shorter: small scrolls used to take 300–400 ms and long jumps could drag on for up to two seconds. A single step now takes about 0.2 seconds and the longest jump is capped at 0.4 seconds, so browsing lists and picking titles responds faster while still gliding smoothly into place.

If the server is temporarily unreachable at launch, the verification screen has a new layout: the logo is centered, and the error icon, message, server address and buttons line up in one column, so switching between checking and "can't connect" no longer shifts existing content. "Retry" and "Back to sign-in / switch server" now share the same style and sit side by side, with the direction keys moving focus left and right. A temporary connection failure still never clears your sign-in — tap "Retry" once the network is back.

Upgrade: install directly from 1.5.3.0 — no uninstall needed, servers and accounts are kept.

## v1.5.3.0 {#v1-5-3-0}

*2026-12-21* · [Download NasCinema-1.5.3.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.3.0/NasCinema-1.5.3.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.3.0)

This release turns the accounts page into a horizontally scrolling row of cards, making it easier to find an account when you have many.

Accounts used to wrap into two rows beyond five; now they always stay in a single row. Moving focus to an edge card scrolls the row automatically, and the corner of the next card peeks out on the right to show there is more. At either end, pressing the direction key again wraps around — the last account goes right back to "Add user", and the first account goes left to the last one, with no back-and-forth searching.

"Add user" stays first as before; card styling, pressing Up to switch servers, and pressing X or holding A to remove an account are unchanged. Holding a direction key to flip through cards quickly keeps the cards in step with focus, so focus never leaves the screen.

Upgrade: install directly from 1.5.2.0 — no uninstall needed, servers and accounts are kept.

## v1.5.2.0 {#v1-5-2-0}

*2026-12-20* · [Download NasCinema-1.5.2.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.2.0/NasCinema-1.5.2.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.2.0)

This release smooths out several awkward spots on the accounts page and home page, and makes long-press handling more reliable.

On the home page, focus now lands directly on "Search" in the top bar when you open the app — no need to press a direction key to find it first.

The accounts page saw several changes: the "Add user" card now shows a white outline when focused; focus moves only left and right between account cards, each card behaving as one unit, with Up meaning "Switch server" and Down doing nothing when there is nothing below; the remove/sign-out confirmation box now sizes to its content and centers vertically for a more balanced look; a gamepad hint bar in the bottom-right now tells you what you can do based on the current focus, and you can remove other accounts with either X or a long press of A; the top hint text changed from "Long press 【OK】 to remove account" to "Long press 【A】 to remove account".

Long-press gestures are more reliable too: a missing button-release event is now re-sent automatically, so the app no longer gets stuck in the pressed state. Also, cancelling a confirmation returns focus to the button that opened it; account names that differ only in letter case are no longer treated as two accounts; holding Space outside editing no longer re-triggers a freshly popped confirmation box; and long-pressing a subtitle row to delete an external subtitle on the playback page now uses the same long-press logic.

Upgrade: install directly from 1.5.1.0 — no uninstall needed, servers and accounts are kept.

## v1.5.1.0 {#v1-5-1-0}

*2026-12-20* · [Download NasCinema-1.5.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.1.0/NasCinema-1.5.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.1.0)

This release mainly fixes a few interaction issues on the accounts page, and unifies the gestures and hints along the way.

Previously, selecting another account first opened a box saying "Remove account" even though the intent was to switch accounts. Now selecting another account switches to it directly, with no extra layer.

Long-press removal previously did nothing; now holding the controller's A button for about 0.8 seconds pops up the remove confirmation for other accounts. The entry for signing out the current account changed to a short press followed by confirmation, and long-pressing the current account does nothing. When focus is on another account, the top of the page shows the hint "Long press 【OK】 to remove account".

A problem was also fixed where long-pressing or pressing X on the current account could delete its local record while the account was still signed in. The current account can now only be signed out through the regular sign-out confirmation.

Upgrade: install directly from 1.5.0.0 — no uninstall needed, servers and accounts are kept.

## v1.5.0.0 {#v1-5-0-0}

*2026-12-19* · [Download NasCinema-1.5.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.5.0.0/NasCinema-1.5.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.5.0.0)

This release makes list sorting, layout, and several preferences follow your account.

Sorting and layout on library, folder, and favorites pages used to need re-adjusting on a new device; they are now saved to your account, so a different Xbox or a fresh install opens with the same settings as before. Each library remembers its own settings without being affected by other libraries.

On season details, all episodes, and the episode list on the playback page, a card / button toggle now appears in the top-right corner — click to switch, and your choice is remembered.

The card style switches in Settings (ratings, watched, quality badges) are now also saved per account; a new "Preferred audio language" joins "Preferred subtitle language" on your account, with options shown according to the languages the server supports.

Also fixed: after switching accounts, list pages could keep the previous account's sorting and layout settings.

Upgrade: install directly from 1.4.3.0 — no uninstall needed, servers and accounts are kept.

## v1.4.3.0 {#v1-4-3-0}

*2026-12-19* · [Download NasCinema-1.4.3.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.4.3.0/NasCinema-1.4.3.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.4.3.0)

This release mainly improves the sign-in status check.

The app used to go straight to the home page on launch, and an expired session was only noticed when content failed to load; now the app checks whether your sign-in is still valid first and guides you back to sign in if not.

Switching accounts, or choosing a previously signed-in server from the server list, also checks the saved sign-in first and asks you to sign in again if it has expired.

A temporarily unreachable server no longer clears your sign-in — you can tap Retry, or go back to the sign-in page and try another server.

A few small issues with inconsistent server address formatting (letter case, trailing slash) were fixed along the way.

Upgrade: install directly from 1.4.2.0 — no uninstall needed, servers and accounts are kept.

## v1.4.2.0 {#v1-4-2-0}

*2026-12-18* · [Download NasCinema-1.4.2.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.4.2.0/NasCinema-1.4.2.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.4.2.0)

This release fixes some edge cases in subtitle selection; there are no new features.

**Subtitles**

- When the subtitle list on the details page contains an entry whose name cannot be read, the dropdown display, the list check mark, and the subtitle actually used for playback now stay consistent
- After turning subtitles off, exiting the player back to the details page, the subtitle display shows "Subtitles off", and tapping play again does not restore the previous subtitle; the playback info on the details page shows only "Subtitles off" once subtitles are off
- A stale subtitle selection left over from a previous viewing is no longer used to request subtitles on replay
- Fixed an inaccurate log message when reading the transcoding manifest failed in some cases

Upgrade: install directly from 1.4.1.0 — no uninstall needed, servers and accounts are kept.

## v1.4.1.0 {#v1-4-1-0}

*2026-12-17* · [Download NasCinema-1.4.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.4.1.0/NasCinema-1.4.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.4.1.0)

This release mainly fixes subtitle-related issues.

**Subtitles**

- Turning subtitles off, exiting the player and coming back, subtitles no longer turn themselves back on
- A subtitle selected on the details page is no longer reset after visiting the cast page and returning
- When an external subtitle download is slow and you pick another subtitle, the late download result no longer switches you back to the original one
- Switching or cancelling subtitles in transcoding mode is more stable, and an anomalous main manifest is no longer treated as complete

Upgrade: install directly from 1.4.0.0 — no uninstall needed, servers and accounts are kept.

## v1.4.0.0 {#v1-4-0-0}

*2026-12-17* · [Download NasCinema-1.4.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.4.0.0/NasCinema-1.4.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.4.0.0)

This release completes the subtitle feature set.

**Subtitle formats**

- Both embedded and external subtitles now support WebVTT (`.vtt`)
- Transcoding tiers (480P / 720P / 1080P, etc.) can now show subtitles, and you can switch subtitle languages while transcoding
- PGS picture subtitles common on Blu-ray discs are fixed and display correctly

**Choosing subtitles**

- Selecting a subtitle track that cannot be played locally now shows "Selected subtitle failed to decode" instead of leaving the check mark on the bad track
- When a remembered subtitle track is no longer valid, playback falls back to the default subtitle automatically
- Turning subtitles off and replaying, switching quality, or changing audio track no longer brings back the previous default embedded subtitle
- After a transcoding session reopens, subtitles no longer get stuck reloading repeatedly

**Playback and details page**

- Fixed the picture freezing when resuming from a non-zero position
- The details page primary button now shows "Resume" after watching part of a title
- After finishing or marking as watched, the details page no longer shows "Resume"

Upgrade: install directly from 1.3.1.0 — no uninstall needed, servers and accounts are kept.

## v1.3.1.0 {#v1-3-1-0}

*2026-12-14* · [Download NasCinema-1.3.1.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.3.1.0/NasCinema-1.3.1.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.3.1.0)

Fixes a small subtitle list issue.

After deleting the last external subtitle of a title, the subtitle panel only showed "No subtitles to configure" — even the "Add subtitle" row disappeared, so adding a subtitle to that title meant exiting and coming back. "Add subtitle" now stays visible, with the same "No subtitles to configure" hint below when the list is empty.

Also, the language name sent to the server when deleting a subtitle could be empty; it now carries the correct name.

Upgrade: install directly from 1.3.0.0 — no uninstall needed, servers and accounts are kept.

## v1.3.0.0 {#v1-3-0-0}

*2026-12-14* · [Download NasCinema-1.3.0.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.3.0.0/NasCinema-1.3.0.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.3.0.0)

This release completes the subtitle feature set.

**Subtitle formats**

- Embedded subtitles now support ASS/SSA in addition to plain-text formats such as SRT
- External subtitle files now support ASS, SSA, MicroDVD, MPL2, VPlayer and SAMI
- PGS picture subtitles common on Blu-ray discs can now be displayed

**Subtitle list**

- The list order is now: "Add subtitle", "Off", embedded tracks, external tracks
- Long-pressing an external subtitle removes it
- On an administrator account, "Add subtitle" offers "Search subtitles" or "Add NAS subtitle file" to browse subtitle files directly on the server

**Other**

- ASS sources are rendered with the styles defined by the file itself (font, color and position follow the source)

Upgrade: install directly from 1.2.5.0 — no uninstall needed, servers and accounts are kept.

## v1.2.5.0 {#v1-2-5-0}

*2026-12-13* · [Download NasCinema-1.2.5.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.2.5.0/NasCinema-1.2.5.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.2.5.0)

This release lets you sign in to multiple accounts on a single Xbox.

**Sign-in**

- After QR or password sign-in, your real username on the server is shown (previously a placeholder)
- If the server is temporarily unreachable, you can still enter the app

**Accounts (top-right corner of the home page)**

- Add user: scan with the fnOS mobile app or enter a password to add a second account to this Xbox while keeping the original one
- Switch account: switch between signed-in accounts directly without scanning again
- Switch server: sign in to a different server (this entry previously did nothing)
- Sign out: remove that account from this Xbox without affecting other accounts

Also, after switching accounts or signing out, "watched" marks no longer bleed into other accounts.

Upgrade: install directly from 1.2.4.0 — no uninstall needed, servers and accounts are kept.

## v1.2.4.0 {#v1-2-4-0}

*2026-12-12* · [Download NasCinema-1.2.4.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.2.4.0/NasCinema-1.2.4.0-x64.zip) · [GitHub Release](https://github.com/loommii/nas-cinema/releases/tag/v1.2.4.0)

First public release.

NAS Cinema is a video app for Xbox. It connects to your own fnOS media server at home and plays movies and series from your NAS on the big screen — no extra player or set-top box needed, just an Xbox.

The entire interface is designed for the gamepad: pick titles with the direction keys, confirm with A. Sign in by scanning a QR code with the fnOS mobile app, and switch between multiple accounts at home whenever you like. 4K sources can play directly.

The app contains no video content itself; your library and accounts come from your own server.

Installation: download [NasCinema-1.2.4.0-x64.zip](https://github.com/loommii/nas-cinema/releases/download/v1.2.4.0/NasCinema-1.2.4.0-x64.zip) for the sideload edition and follow the instructions in the included install notes; Xbox requires developer mode first (free). See the [Installation Guide](/guide/install) for the full steps. The Store edition is now available on the Microsoft Store (currently v1.2.4.0); search for "NAS 影院" in the console store to install it.
