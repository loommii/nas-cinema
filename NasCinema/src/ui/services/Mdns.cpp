// SPDX-License-Identifier: AGPL-3.0-or-later
// mDNS 报文构造/解析实现。

#include "ui/services/Mdns.h"

#include "ui/services/TextUtil.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace ui::services
{
namespace
{

void WriteU16(std::vector<uint8_t>& out, int value)
{
  out.push_back(static_cast<uint8_t>(value >> 8));
  out.push_back(static_cast<uint8_t>(value & 0xFF));
}

void WriteName(std::vector<uint8_t>& out, std::string_view name)
{
  size_t start = 0;
  while (start <= name.size())
  {
    const size_t dot = name.find('.', start);
    const std::string_view label = name.substr(
        start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
    if (label.size() <= 63)
    {
      out.push_back(static_cast<uint8_t>(label.size()));
      out.insert(out.end(), label.begin(), label.end());
    }
    if (dot == std::string_view::npos)
      break;
    start = dot + 1;
  }
  out.push_back(0);
}

// 读一个 DNS 名称（处理 0xC0 压缩指针），offset 前移到消费位置。
std::string ReadName(std::string_view data, size_t& offset, int depth = 0)
{
  std::string name;
  size_t pos = offset;
  int guard = 0;
  while (pos < data.size() && guard++ < 128)
  {
    const auto length = static_cast<uint8_t>(data[pos]);
    if (length == 0)
    {
      ++pos;
      break;
    }
    if ((length & 0xC0) == 0xC0)
    {
      if (pos + 1 >= data.size())
        return name;
      const size_t pointer = ((static_cast<size_t>(length & 0x3F)) << 8) |
                             static_cast<uint8_t>(data[pos + 1]);
      offset = pos + 2;
      if (depth < 8)
      {
        size_t target = pointer;
        const std::string suffix = ReadName(data, target, depth + 1);
        if (!suffix.empty())
        {
          if (!name.empty())
            name += '.';
          name += suffix;
        }
      }
      return name;
    }
    if (pos + 1 + length > data.size())
      return name;
    if (!name.empty())
      name += '.';
    name.append(data.substr(pos + 1, length));
    pos += 1 + length;
  }
  offset = pos;
  return name;
}

std::string TrimTrailingDot(std::string name)
{
  while (!name.empty() && name.back() == '.')
    name.pop_back();
  return name;
}

bool ContainsControlChar(std::string const& text)
{
  for (unsigned char c : text)
  {
    if (c < 0x20 || c == 0x7F)
      return true;
  }
  return false;
}

} // namespace

std::vector<uint8_t> BuildMdnsPtrQuery(std::string_view serviceType)
{
  std::vector<uint8_t> packet(12, 0); // ID=0, flags=0, QDCOUNT/ANCOUNT/NSCOUNT/ARCOUNT=0
  packet[4] = 0;
  packet[5] = 1; // QDCOUNT = 1
  WriteName(packet, serviceType);
  WriteU16(packet, 12);     // TYPE = PTR
  WriteU16(packet, 0x8001); // CLASS = IN + QU（要求单播应答回源端口）
  return packet;
}

std::vector<ui::DiscoveredServer> ParseMdnsResponse(std::string_view packet)
{
  std::vector<ui::DiscoveredServer> servers;
  if (packet.size() < 12)
    return servers;

  const auto readU16 = [&](size_t at) -> int {
    return (static_cast<uint8_t>(packet[at]) << 8) | static_cast<uint8_t>(packet[at + 1]);
  };

  const int questionCount = readU16(4);
  const int answerCount = readU16(6);
  const int authorityCount = readU16(8);
  const int additionalCount = readU16(10);

  size_t offset = 12;
  for (int i = 0; i < questionCount && offset + 4 <= packet.size(); ++i)
  {
    ReadName(packet, offset);
    offset += 4; // TYPE + CLASS
  }

  std::vector<std::string> ptrTargets;
  struct SrvRecord
  {
    std::string instance;
    int port = 0;
    std::string target;
  };
  std::vector<SrvRecord> srvRecords;
  std::map<std::string, std::string, std::less<>> addresses; // 主机名（无尾点）→ IPv4

  const int recordCount = answerCount + authorityCount + additionalCount;
  for (int i = 0; i < recordCount && offset + 10 <= packet.size(); ++i)
  {
    std::string owner = TrimTrailingDot(ReadName(packet, offset));
    if (offset + 10 > packet.size())
      break;
    const int type = readU16(offset);
    const int recordLength = readU16(offset + 8);
    offset += 10;
    const size_t dataStart = offset;
    if (dataStart + static_cast<size_t>(recordLength) > packet.size())
      break;

    if (type == 12) // PTR
    {
      size_t cursor = dataStart;
      std::string target = TrimTrailingDot(ReadName(packet, cursor));
      if (!target.empty())
        ptrTargets.push_back(std::move(target));
    }
    else if (type == 33 && recordLength >= 6) // SRV
    {
      SrvRecord record;
      record.instance = owner;
      record.port = readU16(dataStart + 4);
      size_t cursor = dataStart + 6;
      record.target = TrimTrailingDot(ReadName(packet, cursor));
      srvRecords.push_back(std::move(record));
    }
    else if (type == 1 && recordLength == 4) // A
    {
      std::string ip = std::to_string(static_cast<uint8_t>(packet[dataStart]));
      ip += '.';
      ip += std::to_string(static_cast<uint8_t>(packet[dataStart + 1]));
      ip += '.';
      ip += std::to_string(static_cast<uint8_t>(packet[dataStart + 2]));
      ip += '.';
      ip += std::to_string(static_cast<uint8_t>(packet[dataStart + 3]));
      addresses[owner] = std::move(ip);
    }
    offset = dataStart + static_cast<size_t>(recordLength);
  }

  std::set<std::pair<std::string, int>> seen;
  for (auto const& instance : ptrTargets)
  {
    for (auto const& record : srvRecords)
    {
      if (record.instance != instance)
        continue;
      auto address = addresses.find(record.target);
      if (address == addresses.end())
        continue;
      if (!seen.emplace(address->second, record.port).second)
        continue;
      ui::DiscoveredServer server;
      server.name = DecodeMdnsServerName(instance);
      server.host = address->second;
      server.port = static_cast<uint16_t>(record.port);
      servers.push_back(std::move(server));
    }
  }
  return servers;
}

std::string DecodeMdnsServerName(std::string_view serviceName)
{
  if (serviceName.empty())
    return std::string();
  // 实例名形如 "<base64>._trim_media._tcp.local"：只解第一段。
  const size_t dot = serviceName.find('.');
  const std::string raw(serviceName.substr(0, dot));
  std::string decoded;
  if (!Base64Decode(raw, decoded) || decoded.empty())
    return std::string();
  if (!IsValidUtf8(decoded) || ContainsControlChar(decoded))
    return std::string();
  return decoded;
}

} // namespace ui::services
