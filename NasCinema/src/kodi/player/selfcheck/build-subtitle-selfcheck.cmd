@echo off
REM SPDX-License-Identifier: AGPL-3.0-or-later
call "C:\sdk\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
REM This script lives at <repo>\NasCinema\src\kodi\player\selfcheck; repo root is five levels up.
cd /d "%~dp0..\..\..\..\.."
if not exist obj\tmp-subtitle-selfcheck mkdir obj\tmp-subtitle-selfcheck
set "P=%CD%\tmp\libass-uwp"
set "F=%CD%\tmp\ffmpeg-uwp-9.0.2"
cl /nologo /std:c++17 /permissive- /utf-8 /EHsc /MD /DFNT_SUBTITLE_SELFCHECK_MAIN /I NasCinema\src /I %F%\include /I %P%\include ^
   /Fo:obj\tmp-subtitle-selfcheck\ ^
   NasCinema\src\kodi\platform\CriticalSection.cpp ^
   NasCinema\src\kodi\platform\DVDMessage.cpp ^
   NasCinema\src\kodi\platform\DVDMessageQueue.cpp ^
   NasCinema\src\kodi\platform\DemuxPacketUtils.cpp ^
   NasCinema\src\kodi\platform\Event.cpp ^
   NasCinema\src\kodi\platform\KodiLog.cpp ^
   NasCinema\src\kodi\platform\StringUtils.cpp ^
   NasCinema\src\kodi\platform\Thread.cpp ^
   NasCinema\src\kodi\demux\DVDStreamInfo.cpp ^
   NasCinema\src\kodi\player\ProcessInfo.cpp ^
   NasCinema\src\kodi\player\overlay\DVDOverlayContainer.cpp ^
   NasCinema\src\kodi\player\overlay\DVDOverlayCodec.cpp ^
   NasCinema\src\kodi\player\overlay\DVDOverlayCodecText.cpp ^
   NasCinema\src\kodi\player\overlay\DVDOverlayCodecSSA.cpp ^
   NasCinema\src\kodi\player\overlay\DVDOverlayCodecFFmpeg.cpp ^
   NasCinema\src\kodi\player\overlay\OverlayCodecWebVTT.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitlesLibass.cpp ^
   NasCinema\src\kodi\player\subtitles\SubtitlesAdapter.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleTagSami.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleLineCollection.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleStream.cpp ^
   NasCinema\src\kodi\player\subtitles\CharArrayParser.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserSubrip.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserSSA.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserMicroDVD.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserMPL2.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserVplayer.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserSami.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleParserWebVTT.cpp ^
   NasCinema\src\kodi\player\subtitles\webvtt\WebVTTHandler.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDSubtitleTagMicroDVD.cpp ^
   NasCinema\src\kodi\player\subtitles\DVDFactorySubtitle.cpp ^
   NasCinema\src\kodi\input\FileInputStream.cpp ^
   NasCinema\src\kodi\input\Url.cpp ^
   NasCinema\src\kodi\demux\HlsPlaylistStrip.cpp ^
   NasCinema\src\kodi\player\subtitles\hls\HlsSubtitleSource.cpp ^
   NasCinema\src\kodi\player\VideoPlayerSubtitle.cpp ^
   NasCinema\src\kodi\player\selfcheck\SubtitleSelfCheck.cpp ^
   /Fe:obj\tmp-subtitle-selfcheck\SubtitleSelfCheck.exe ^
   /link /SUBSYSTEM:CONSOLE %P%\lib\libass.a %P%\lib\libharfbuzz.a %P%\lib\freetype.lib %P%\lib\libfribidi.a dwrite.lib ole32.lib bcrypt.lib secur32.lib crypt32.lib ws2_32.lib mfplat.lib mfuuid.lib mf.lib strmiids.lib d3d11.lib dxgi.lib %F%\lib\avcodec.lib %F%\lib\avformat.lib %F%\lib\avutil.lib %F%\lib\swresample.lib %F%\lib\avcodec.lib %F%\lib\avformat.lib d3d12.lib
if errorlevel 1 ( echo [FAIL] build & exit /b 1 )
echo [OK] built obj\tmp-subtitle-selfcheck\SubtitleSelfCheck.exe
