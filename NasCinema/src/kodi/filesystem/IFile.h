// SPDX-License-Identifier: GPL-2.0-or-later
// 移植自 Kodi 21.1-Omega → 22.0rc2-Piers filesystem/IFile.h（GPL-2.0-or-later），归类 b。
// 22.0 对齐（#138 S4c）：IoControl 参数 EIoControl→IOControl、GetProperty 比较 FileProperty::CONTENT_TYPE；
// 上游 22.0 的 ReadString→ReadLine(ReadLineResult) 属本轮未移植的通用 IFile 能力（我们只保留缓存层切片）。
//
// 剪裁：只保留缓存层（FileCache/CircularCache/CacheStrategy）及其适配器用到的接口。
//   · 删除 CURL 参数相关的 Delete/Rename/SetHidden/OpenForWrite/ReOpen 的 CURL 形态：
//     本工程没有 CURL 类，URL 是 std::string（见 IOpenUrl 的说明）。
//   · 删除 CFileItem 相关与 __stat64 的 Stat（缓存层不调用；适配器不需要）。
//   · 新增 `IFile` 的 Open/Exists 仍保留（Open 的入参形态见下）。
//
// 与 Kodi 的接口差异（唯一一处）：Kodi 的 `Open(const CURL&)` / `Exists(const CURL&)` 在本工程
// 改为 `Open(const std::string& url)` / `Exists(const std::string& url)` —— 本工程没有 CURL，
// 也不引入它（见 #99 方案：只做最小切片）。
#pragma once

#include "kodi/filesystem/IFileTypes.h"

#include <climits>
#include <cstdint>
#include <string>
#include <vector>

// Kodi 在 platform/win32/PlatformDefs.h:23-28 定义 ssize_t / SSIZE_MAX；
// MSVC 的标准头不提供它们，这里照抄同一份 typedef（类型等价：intptr_t）。
#ifndef _SSIZE_T_DEFINED
typedef intptr_t ssize_t;
#define _SSIZE_T_DEFINED
#endif
#ifndef SSIZE_MAX
#define SSIZE_MAX INTPTR_MAX
#endif

namespace XFILE
{

class IFile
{
public:
  IFile() = default;
  virtual ~IFile() = default;

  // 打开（入参是 URL 字符串；本地文件是路径）—— Kodi 是 Open(const CURL&)
  virtual bool Open(const std::string& url) = 0;
  virtual bool Exists(const std::string& url) = 0;

  // 读：返回实际字节数；0 = EOF；<0 = 错误
  virtual ssize_t Read(void* bufPtr, size_t bufSize) = 0;

  // seek：whence 为 SEEK_SET/SEEK_CUR/SEEK_END（DVDSTREAM_SEEK_POSSIBLE 走 IoControl）
  virtual int64_t Seek(int64_t iFilePosition, int iWhence = 0) = 0;
  virtual int64_t GetPosition() = 0;
  virtual int64_t GetLength() = 0;
  virtual void Close() = 0;

  virtual void Flush() {}

  // 最小读粒度；0 = 无要求
  virtual int GetChunkSize() { return 0; }

  virtual int IoControl(IOControl request, void* param) { return -1; }

  virtual const std::string GetProperty(FileProperty type, const std::string& name = "") const
  {
    return type == FileProperty::CONTENT_TYPE ? "application/octet-stream" : "";
  }

  virtual const std::vector<std::string> GetPropertyValues(FileProperty type,
                                                           const std::string& name = "") const
  {
    std::vector<std::string> values;
    std::string value = GetProperty(type, name);
    if (!value.empty())
      values.emplace_back(value);
    return values;
  }
};

} // namespace XFILE
