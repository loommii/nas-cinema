// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers filesystem/IFileTypes.h（GPL-2.0-or-later）。
//
// 剪裁：只保留缓存层（FileCache/CircularCache/CacheStrategy）用到的标志、结构体与枚举。
// 删除 CURLOPTIONTYPE 与它的协议选项注释（属于 CURL/CurlFile，本工程不用；
// 22.0 把它改成了 enum class CURLOptionType，我们仍不引入）。
// 枚举数值与 Kodi 逐一相同。
//
// 22.0 对齐（#138 S4c）：
//   · 删除 READ_CHUNKED（22.0 去掉 0x02 标志；最小 chunk 读取的语义并入 READ_AUDIO_VIDEO 注释）；
//   · CACHE_BUFFER_MODES → `enum class CacheBufferMode`（成员去掉 CACHE_BUFFER_MODE_ 前缀）；
//   · EIoControl（IOCTRL_*）→ `enum class IOControl`（成员 NATIVE / SEEK_POSSIBLE / ...）；
//   · FileProperty（FILE_PROPERTY_*）→ `enum class FileProperty`（成员 RESPONSE_PROTOCOL / ... / EFFECTIVE_URL）。
#pragma once

#include <cstdint>

namespace XFILE
{

/* indicate that caller can handle truncated reads, where function returns before entire buffer has been filled */
static const unsigned int READ_TRUNCATED = 0x01;

/* use cache to access this file */
static const unsigned int READ_CACHED = 0x04;

/* open without caching. regardless to file type. */
static const unsigned int READ_NO_CACHE = 0x08;

/* calculate bitrate for file while reading */
static const unsigned int READ_BITRATE = 0x10;

/* indicate to the caller we will seek between multiple streams in the file frequently */
static const unsigned int READ_MULTI_STREAM = 0x20;

// Indicate to the caller file is audio and/or video and is suitable for caching with FileCache or StreamBuffer.
// The final method used will depend on the user's settings and file location, e.g. user can disable FileCache.
// This flag ensures that at least the buffer size necessary to read with the appropriate chunk size will be used.
static const unsigned int READ_AUDIO_VIDEO = 0x40;

/* indicate that caller will do write operations before reading  */
static const unsigned int READ_AFTER_WRITE = 0x80;

/* indicate that caller want to reopen a file if its already open  */
static const unsigned int READ_REOPEN = 0x100;

/* indicate that caller want open a file without intermediate buffer regardless to file type */
static const unsigned int READ_NO_BUFFER = 0x200;

struct SNativeIoControl
{
  unsigned long int request;
  void* param;
};

struct SCacheStatus
{
  uint64_t maxforward; /**< forward cache max capacity in bytes */
  uint64_t forward;    /**< number of bytes cached forward of current position */
  uint32_t maxrate;    /**< maximum allowed read(fill) rate (bytes/second) */
  uint32_t currate;    /**< average read rate (bytes/second) since last position change */
  uint32_t lowrate;    /**< low speed read rate (bytes/second) (if any, else 0) */
};

enum class CacheBufferMode
{
  INTERNET = 0,
  ALL = 1,
  TRUE_INTERNET = 2,
  NONE = 3,
  NETWORK = 4,
};

enum class IOControl
{
  NATIVE = 1, /**< SNativeIoControl structure, containing what should be passed to native ioctrl */
  SEEK_POSSIBLE = 2, /**< return 0 if known not to work, 1 if it should work */
  CACHE_STATUS = 3, /**< SCacheStatus structure */
  CACHE_SETRATE = 4, /**< unsigned int with speed limit for caching in bytes per second */
  SET_CACHE = 8, /**< CFileCache */
  SET_RETRY = 16, /**< Enable/disable retry within the protocol handler (if supported) */
};

enum class FileProperty
{
  RESPONSE_PROTOCOL, /**< Get response protocol line  */
  RESPONSE_HEADER, /**< Get response Header value  */
  CONTENT_TYPE, /**< Get file content-type  */
  CONTENT_CHARSET, /**< Get file content charset  */
  MIME_TYPE, /**< Get file mime type  */
  EFFECTIVE_URL /**< Get effective URL for redirected streams  */
};

class IFileCallback
{
public:
  virtual bool OnFileCallback(void* pContext, int ipercent, float avgSpeed) = 0;
  virtual ~IFileCallback() = default;
};

} // namespace XFILE
