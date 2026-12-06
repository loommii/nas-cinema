// SPDX-License-Identifier: AGPL-3.0-or-later
// 文本/哈希/编码工具实现。算法来源：RFC 1321（MD5）、FIPS 180-4（SHA-256）、
// RFC 4648（Base64）、RFC 3986（百分号编码）。写在这里而不引第三方，是为了让
// 服务层自测用 cl 直编、不依赖 winrt。

#include "ui/services/TextUtil.h"

#include <array>
#include <cstring>
#include <vector>

namespace ui::services
{
namespace
{

constexpr char kHex[] = "0123456789abcdef";

uint32_t Rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
uint32_t Rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

int HexNibble(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

// ---------------- MD5（RFC 1321） ----------------

struct Md5Context
{
  uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
  uint64_t length = 0; // 已处理的字节数
  uint8_t buffer[64]{};
  size_t buffered = 0;
};

void Md5Block(Md5Context& ctx, const uint8_t* block)
{
  static constexpr uint32_t k[64] = {
      0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au,
      0xa8304613u, 0xfd469501u, 0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
      0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u, 0xf61e2562u, 0xc040b340u,
      0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
      0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u,
      0x676f02d9u, 0x8d2a4c8au, 0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
      0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u, 0x289b7ec6u, 0xeaa127fau,
      0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
      0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u,
      0xffeff47du, 0x85845dd1u, 0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
      0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u};
  static constexpr int s[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};

  uint32_t m[16];
  for (int i = 0; i < 16; ++i)
  {
    m[i] = static_cast<uint32_t>(block[i * 4]) | (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
           (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
           (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
  }

  uint32_t a = ctx.state[0], b = ctx.state[1], c = ctx.state[2], d = ctx.state[3];
  for (int i = 0; i < 64; ++i)
  {
    uint32_t f = 0;
    int g = 0;
    if (i < 16)
    {
      f = (b & c) | (~b & d);
      g = i;
    }
    else if (i < 32)
    {
      f = (d & b) | (~d & c);
      g = (5 * i + 1) % 16;
    }
    else if (i < 48)
    {
      f = b ^ c ^ d;
      g = (3 * i + 5) % 16;
    }
    else
    {
      f = c ^ (b | ~d);
      g = (7 * i) % 16;
    }
    const uint32_t tmp = d;
    d = c;
    c = b;
    b = b + Rotl32(a + f + k[i] + m[g], s[i]);
    a = tmp;
  }
  ctx.state[0] += a;
  ctx.state[1] += b;
  ctx.state[2] += c;
  ctx.state[3] += d;
}

void Md5Update(Md5Context& ctx, const uint8_t* data, size_t size)
{
  ctx.length += size;
  while (size > 0)
  {
    const size_t take = std::min(size, sizeof(ctx.buffer) - ctx.buffered);
    std::memcpy(ctx.buffer + ctx.buffered, data, take);
    ctx.buffered += take;
    data += take;
    size -= take;
    if (ctx.buffered == sizeof(ctx.buffer))
    {
      Md5Block(ctx, ctx.buffer);
      ctx.buffered = 0;
    }
  }
}

std::string Md5Finish(Md5Context& ctx)
{
  const uint64_t bitLength = ctx.length * 8;
  const uint8_t pad = 0x80;
  Md5Update(ctx, &pad, 1);
  const uint8_t zero = 0;
  while (ctx.buffered != 56)
    Md5Update(ctx, &zero, 1);

  uint8_t lengthBytes[8];
  for (int i = 0; i < 8; ++i)
    lengthBytes[i] = static_cast<uint8_t>(bitLength >> (8 * i));
  Md5Update(ctx, lengthBytes, sizeof(lengthBytes));

  uint8_t digest[16];
  for (int i = 0; i < 4; ++i)
  {
    digest[i * 4] = static_cast<uint8_t>(ctx.state[i]);
    digest[i * 4 + 1] = static_cast<uint8_t>(ctx.state[i] >> 8);
    digest[i * 4 + 2] = static_cast<uint8_t>(ctx.state[i] >> 16);
    digest[i * 4 + 3] = static_cast<uint8_t>(ctx.state[i] >> 24);
  }
  return HexLower(digest, sizeof(digest));
}

// ---------------- SHA-256（FIPS 180-4） ----------------

struct Sha256Context
{
  uint32_t state[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                       0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  uint64_t length = 0;
  uint8_t buffer[64]{};
  size_t buffered = 0;
};

void Sha256Block(Sha256Context& ctx, const uint8_t* block)
{
  static constexpr uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
      0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
      0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
      0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
      0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
      0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

  uint32_t w[64];
  for (int i = 0; i < 16; ++i)
  {
    w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
           (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
           (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
           static_cast<uint32_t>(block[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i)
  {
    const uint32_t s0 = Rotr32(w[i - 15], 7) ^ Rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = Rotr32(w[i - 2], 17) ^ Rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }

  uint32_t a = ctx.state[0], b = ctx.state[1], c = ctx.state[2], d = ctx.state[3];
  uint32_t e = ctx.state[4], f = ctx.state[5], g = ctx.state[6], h = ctx.state[7];
  for (int i = 0; i < 64; ++i)
  {
    const uint32_t s1 = Rotr32(e, 6) ^ Rotr32(e, 11) ^ Rotr32(e, 25);
    const uint32_t ch = (e & f) ^ (~e & g);
    const uint32_t temp1 = h + s1 + ch + k[i] + w[i];
    const uint32_t s0 = Rotr32(a, 2) ^ Rotr32(a, 13) ^ Rotr32(a, 22);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t temp2 = s0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }
  ctx.state[0] += a;
  ctx.state[1] += b;
  ctx.state[2] += c;
  ctx.state[3] += d;
  ctx.state[4] += e;
  ctx.state[5] += f;
  ctx.state[6] += g;
  ctx.state[7] += h;
}

void Sha256Update(Sha256Context& ctx, const uint8_t* data, size_t size)
{
  ctx.length += size;
  while (size > 0)
  {
    const size_t take = std::min(size, sizeof(ctx.buffer) - ctx.buffered);
    std::memcpy(ctx.buffer + ctx.buffered, data, take);
    ctx.buffered += take;
    data += take;
    size -= take;
    if (ctx.buffered == sizeof(ctx.buffer))
    {
      Sha256Block(ctx, ctx.buffer);
      ctx.buffered = 0;
    }
  }
}

std::string Sha256Finish(Sha256Context& ctx)
{
  const uint64_t bitLength = ctx.length * 8;
  const uint8_t pad = 0x80;
  Sha256Update(ctx, &pad, 1);
  const uint8_t zero = 0;
  while (ctx.buffered != 56)
    Sha256Update(ctx, &zero, 1);

  uint8_t lengthBytes[8];
  for (int i = 0; i < 8; ++i)
    lengthBytes[i] = static_cast<uint8_t>(bitLength >> (56 - 8 * i));
  Sha256Update(ctx, lengthBytes, sizeof(lengthBytes));

  uint8_t digest[32];
  for (int i = 0; i < 8; ++i)
  {
    digest[i * 4] = static_cast<uint8_t>(ctx.state[i] >> 24);
    digest[i * 4 + 1] = static_cast<uint8_t>(ctx.state[i] >> 16);
    digest[i * 4 + 2] = static_cast<uint8_t>(ctx.state[i] >> 8);
    digest[i * 4 + 3] = static_cast<uint8_t>(ctx.state[i]);
  }
  return HexLower(digest, sizeof(digest));
}

} // namespace

std::string HexLower(const uint8_t* data, size_t size)
{
  std::string out;
  out.resize(size * 2);
  for (size_t i = 0; i < size; ++i)
  {
    out[i * 2] = kHex[data[i] >> 4];
    out[i * 2 + 1] = kHex[data[i] & 0x0F];
  }
  return out;
}

std::string HexLower(std::string_view bytes)
{
  return HexLower(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
}

std::string Md5Hex(std::string_view bytes)
{
  Md5Context ctx;
  Md5Update(ctx, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  return Md5Finish(ctx);
}

std::string Sha256Hex(std::string_view bytes)
{
  Sha256Context ctx;
  Sha256Update(ctx, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  return Sha256Finish(ctx);
}

std::string Base64Encode(std::string_view bytes)
{
  static constexpr char alphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  size_t i = 0;
  while (i + 3 <= bytes.size())
  {
    const uint32_t v = (static_cast<uint8_t>(bytes[i]) << 16) |
                       (static_cast<uint8_t>(bytes[i + 1]) << 8) |
                       static_cast<uint8_t>(bytes[i + 2]);
    out += alphabet[(v >> 18) & 0x3F];
    out += alphabet[(v >> 12) & 0x3F];
    out += alphabet[(v >> 6) & 0x3F];
    out += alphabet[v & 0x3F];
    i += 3;
  }
  const size_t remain = bytes.size() - i;
  if (remain == 1)
  {
    const uint32_t v = static_cast<uint8_t>(bytes[i]) << 16;
    out += alphabet[(v >> 18) & 0x3F];
    out += alphabet[(v >> 12) & 0x3F];
    out += "==";
  }
  else if (remain == 2)
  {
    const uint32_t v = (static_cast<uint8_t>(bytes[i]) << 16) |
                       (static_cast<uint8_t>(bytes[i + 1]) << 8);
    out += alphabet[(v >> 18) & 0x3F];
    out += alphabet[(v >> 12) & 0x3F];
    out += alphabet[(v >> 6) & 0x3F];
    out += '=';
  }
  return out;
}

bool Base64Decode(std::string_view text, std::string& out)
{
  out.clear();
  out.reserve(text.size() / 4 * 3);
  int accum = 0;
  int bits = 0;
  size_t padding = 0;
  for (char c : text)
  {
    if (c == '\r' || c == '\n' || c == ' ' || c == '\t')
      continue;
    if (c == '=')
    {
      ++padding;
      continue;
    }
    if (padding > 0)
      return false; // '=' 之后不允许还有数据
    int value = -1;
    if (c >= 'A' && c <= 'Z')
      value = c - 'A';
    else if (c >= 'a' && c <= 'z')
      value = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
      value = c - '0' + 52;
    else if (c == '+')
      value = 62;
    else if (c == '/')
      value = 63;
    else
      return false;
    accum = (accum << 6) | value;
    bits += 6;
    if (bits >= 8)
    {
      bits -= 8;
      out += static_cast<char>((accum >> bits) & 0xFF);
    }
  }
  return padding <= 2;
}

std::string PercentDecode(std::string_view text)
{
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i)
  {
    if (text[i] == '%' && i + 2 < text.size())
    {
      const int hi = HexNibble(text[i + 1]);
      const int lo = HexNibble(text[i + 2]);
      if (hi >= 0 && lo >= 0)
      {
        out += static_cast<char>((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out += text[i];
  }
  return out;
}

std::string UrlEncode(std::string_view text)
{
  static constexpr char hexUpper[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size());
  for (unsigned char c : text)
  {
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                            c == '~';
    if (unreserved)
    {
      out += static_cast<char>(c);
    }
    else
    {
      out += '%';
      out += hexUpper[c >> 4];
      out += hexUpper[c & 0x0F];
    }
  }
  return out;
}

std::string JsonEscape(std::string_view text)
{
  std::string out;
  out.reserve(text.size() + 8);
  static constexpr char hexUpper[] = "0123456789ABCDEF";
  for (unsigned char c : text)
  {
    switch (c)
    {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20)
      {
        out += "\\u00";
        out += hexUpper[c >> 4];
        out += hexUpper[c & 0x0F];
      }
      else
      {
        out += static_cast<char>(c);
      }
      break;
    }
  }
  return out;
}

bool IsValidUtf8(std::string_view text)
{
  size_t i = 0;
  while (i < text.size())
  {
    const auto c = static_cast<uint8_t>(text[i]);
    if (c < 0x80)
    {
      ++i;
      continue;
    }
    int follow = 0;
    uint32_t codePoint = 0;
    if ((c & 0xE0) == 0xC0)
    {
      follow = 1;
      codePoint = c & 0x1F;
    }
    else if ((c & 0xF0) == 0xE0)
    {
      follow = 2;
      codePoint = c & 0x0F;
    }
    else if ((c & 0xF8) == 0xF0)
    {
      follow = 3;
      codePoint = c & 0x07;
    }
    else
    {
      return false;
    }
    if (i + follow >= text.size())
      return false;
    for (int k = 1; k <= follow; ++k)
    {
      const auto cc = static_cast<uint8_t>(text[i + k]);
      if ((cc & 0xC0) != 0x80)
        return false;
      codePoint = (codePoint << 6) | (cc & 0x3F);
    }
    // 过编码 / 代理区 / 越界
    if ((follow == 1 && codePoint < 0x80) || (follow == 2 && codePoint < 0x800) ||
        (follow == 3 && codePoint < 0x10000) || codePoint > 0x10FFFF ||
        (codePoint >= 0xD800 && codePoint <= 0xDFFF))
      return false;
    i += static_cast<size_t>(follow) + 1;
  }
  return true;
}

void AppendUtf8(uint32_t codePoint, std::string& out)
{
  if (codePoint > 0x10FFFF || (codePoint >= 0xD800 && codePoint <= 0xDFFF))
    codePoint = 0xFFFD;
  if (codePoint < 0x80)
  {
    out += static_cast<char>(codePoint);
  }
  else if (codePoint < 0x800)
  {
    out += static_cast<char>(0xC0 | (codePoint >> 6));
    out += static_cast<char>(0x80 | (codePoint & 0x3F));
  }
  else if (codePoint < 0x10000)
  {
    out += static_cast<char>(0xE0 | (codePoint >> 12));
    out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (codePoint & 0x3F));
  }
  else
  {
    out += static_cast<char>(0xF0 | (codePoint >> 18));
    out += static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (codePoint & 0x3F));
  }
}

} // namespace ui::services
