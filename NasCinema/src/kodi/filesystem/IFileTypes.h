// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega filesystem/IFileTypes.h（GPL-2.0-or-later）。
//
// 剪裁：只保留缓存层（FileCache/CircularCache/CacheStrategy）用到的标志、结构体与枚举。
// 删除 CURLOPTIONTYPE 与它的协议选项注释（属于 CURL/CurlFile，本工程不用）。
// 枚举数值与 Kodi 逐一相同。
#pragma once

#include <cstdint>

namespace XFILE
{

/* indicate that caller can handle truncated reads, where function returns before entire buffer has been filled */
static const unsigned int READ_TRUNCATED = 0x01;

/* indicate that that caller support read in the minimum defined chunk size, this disables internal cache then */
static const unsigned int READ_CHUNKED = 0x02;

/* use cache to access this file */
static const unsigned int READ_CACHED = 0x04;

/* open without caching. regardless to file type. */
static const unsigned int READ_NO_CACHE = 0x08;

/* calculate bitrate for file while reading */
static const unsigned int READ_BITRATE = 0x10;

/* indicate to the caller we will seek between multiple streams in the file frequently */
static const unsigned int READ_MULTI_STREAM = 0x20;

/* indicate to caller file is audio and/or video (and e.g. may grow) */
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

enum CACHE_BUFFER_MODES
{
  CACHE_BUFFER_MODE_INTERNET = 0,
  CACHE_BUFFER_MODE_ALL = 1,
  CACHE_BUFFER_MODE_TRUE_INTERNET = 2,
  CACHE_BUFFER_MODE_NONE = 3,
  CACHE_BUFFER_MODE_NETWORK = 4,
};

typedef enum
{
  IOCTRL_NATIVE = 1,        /**< SNativeIoControl structure, containing what should be passed to native ioctrl */
  IOCTRL_SEEK_POSSIBLE = 2, /**< return 0 if known not to work, 1 if it should work */
  IOCTRL_CACHE_STATUS = 3,  /**< SCacheStatus structure */
  IOCTRL_CACHE_SETRATE = 4, /**< unsigned int with speed limit for caching in bytes per second */
  IOCTRL_SET_CACHE = 8,     /**< CFileCache */
  IOCTRL_SET_RETRY = 16,    /**< Enable/disable retry within the protocol handler (if supported) */
} EIoControl;

enum FileProperty
{
  FILE_PROPERTY_RESPONSE_PROTOCOL, /**< Get response protocol line  */
  FILE_PROPERTY_RESPONSE_HEADER,   /**< Get response Header value  */
  FILE_PROPERTY_CONTENT_TYPE,      /**< Get file content-type  */
  FILE_PROPERTY_CONTENT_CHARSET,   /**< Get file content charset  */
  FILE_PROPERTY_MIME_TYPE,         /**< Get file mime type  */
  FILE_PROPERTY_EFFECTIVE_URL      /**< Get effective URL for redirected streams  */
};

class IFileCallback
{
public:
  virtual bool OnFileCallback(void* pContext, int ipercent, float avgSpeed) = 0;
  virtual ~IFileCallback() = default;
};

} // namespace XFILE
