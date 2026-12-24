// SPDX-License-Identifier: AGPL-3.0-or-later
// JSON DOM、解析器、写出器实现。见 Json.h。

#include "ui/services/Json.h"

#include "ui/services/TextUtil.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace ui::services
{
namespace
{

constexpr int kMaxDepth = 256;

int HexValue(char c)
{
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  if (c >= 'A' && c <= 'F')
    return c - 'A' + 10;
  return -1;
}

class Parser
{
public:
  explicit Parser(std::string_view text) : m_p(text.data()), m_end(text.data() + text.size()) {}

  std::unique_ptr<JsonValue> ParseDocument()
  {
    // 容忍 UTF-8 BOM（部分服务端/代理会加上）
    if (m_end - m_p >= 3 && static_cast<unsigned char>(m_p[0]) == 0xEF &&
        static_cast<unsigned char>(m_p[1]) == 0xBB && static_cast<unsigned char>(m_p[2]) == 0xBF)
      m_p += 3;

    SkipWs();
    auto value = ParseValue(0);
    if (!value)
      return nullptr;
    SkipWs();
    if (m_p != m_end)
      return nullptr;
    return value;
  }

private:
  void SkipWs()
  {
    while (m_p != m_end)
    {
      const char c = *m_p;
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        ++m_p;
      else
        break;
    }
  }

  bool Consume(char c)
  {
    if (m_p == m_end || *m_p != c)
      return false;
    ++m_p;
    return true;
  }

  bool MatchLiteral(std::string_view literal)
  {
    if (static_cast<size_t>(m_end - m_p) < literal.size())
      return false;
    if (std::string_view(m_p, literal.size()) != literal)
      return false;
    m_p += literal.size();
    return true;
  }

  std::unique_ptr<JsonValue> ParseValue(int depth)
  {
    if (depth > kMaxDepth || m_p == m_end)
      return nullptr;
    switch (*m_p)
    {
    case '{':
      return ParseObject(depth + 1);
    case '[':
      return ParseArray(depth + 1);
    case '"':
    {
      std::string text;
      if (!ParseString(text))
        return nullptr;
      return JsonValue::MakeString(std::move(text));
    }
    case 't':
      if (!MatchLiteral("true"))
        return nullptr;
      return JsonValue::MakeBool(true);
    case 'f':
      if (!MatchLiteral("false"))
        return nullptr;
      return JsonValue::MakeBool(false);
    case 'n':
      if (!MatchLiteral("null"))
        return nullptr;
      return JsonValue::MakeNull();
    default:
    {
      double number = 0.0;
      if (!ParseNumber(number))
        return nullptr;
      return JsonValue::MakeNumber(number);
    }
    }
  }

  std::unique_ptr<JsonValue> ParseObject(int depth)
  {
    if (!Consume('{'))
      return nullptr;
    auto object = JsonValue::MakeObject();
    SkipWs();
    if (Consume('}'))
      return object;
    for (;;)
    {
      SkipWs();
      if (m_p == m_end || *m_p != '"')
        return nullptr;
      std::string key;
      if (!ParseString(key))
        return nullptr;
      SkipWs();
      if (!Consume(':'))
        return nullptr;
      SkipWs();
      auto value = ParseValue(depth);
      if (!value)
        return nullptr;
      object->Set(std::move(key), std::move(value));
      SkipWs();
      if (Consume(','))
        continue;
      if (Consume('}'))
        return object;
      return nullptr;
    }
  }

  std::unique_ptr<JsonValue> ParseArray(int depth)
  {
    if (!Consume('['))
      return nullptr;
    auto array = JsonValue::MakeArray();
    SkipWs();
    if (Consume(']'))
      return array;
    for (;;)
    {
      SkipWs();
      auto value = ParseValue(depth);
      if (!value)
        return nullptr;
      array->Push(std::move(value));
      SkipWs();
      if (Consume(','))
        continue;
      if (Consume(']'))
        return array;
      return nullptr;
    }
  }

  bool ParseString(std::string& out)
  {
    if (!Consume('"'))
      return false;
    out.clear();
    while (m_p != m_end)
    {
      const auto c = static_cast<unsigned char>(*m_p++);
      if (c == '"')
        return true;
      if (c == '\\')
      {
        if (m_p == m_end)
          return false;
        const char esc = *m_p++;
        switch (esc)
        {
        case '"':
          out += '"';
          break;
        case '\\':
          out += '\\';
          break;
        case '/':
          out += '/';
          break;
        case 'b':
          out += '\b';
          break;
        case 'f':
          out += '\f';
          break;
        case 'n':
          out += '\n';
          break;
        case 'r':
          out += '\r';
          break;
        case 't':
          out += '\t';
          break;
        case 'u':
        {
          uint32_t codePoint = 0;
          if (!ParseHex4(codePoint))
            return false;
          if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
          {
            // 高代理：必须紧跟 \uXXXX 低代理
            if (m_end - m_p < 6 || m_p[0] != '\\' || m_p[1] != 'u')
              return false;
            m_p += 2;
            uint32_t low = 0;
            if (!ParseHex4(low) || low < 0xDC00 || low > 0xDFFF)
              return false;
            codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
          }
          else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
          {
            return false; // 孤立低代理
          }
          AppendUtf8(codePoint, out);
          break;
        }
        default:
          return false;
        }
      }
      else if (c < 0x20)
      {
        return false; // 未转义控制字符
      }
      else
      {
        out += static_cast<char>(c);
      }
    }
    return false; // 未闭合
  }

  bool ParseHex4(uint32_t& value)
  {
    if (m_end - m_p < 4)
      return false;
    value = 0;
    for (int i = 0; i < 4; ++i)
    {
      const int nibble = HexValue(m_p[i]);
      if (nibble < 0)
        return false;
      value = (value << 4) | static_cast<uint32_t>(nibble);
    }
    m_p += 4;
    return true;
  }

  bool ParseNumber(double& out)
  {
    const char* start = m_p;
    if (m_p != m_end && *m_p == '-')
      ++m_p;
    if (m_p == m_end)
      return false;
    if (*m_p == '0')
    {
      ++m_p;
    }
    else if (*m_p >= '1' && *m_p <= '9')
    {
      while (m_p != m_end && *m_p >= '0' && *m_p <= '9')
        ++m_p;
    }
    else
    {
      return false;
    }
    if (m_p != m_end && *m_p == '.')
    {
      ++m_p;
      if (m_p == m_end || *m_p < '0' || *m_p > '9')
        return false;
      while (m_p != m_end && *m_p >= '0' && *m_p <= '9')
        ++m_p;
    }
    if (m_p != m_end && (*m_p == 'e' || *m_p == 'E'))
    {
      ++m_p;
      if (m_p != m_end && (*m_p == '+' || *m_p == '-'))
        ++m_p;
      if (m_p == m_end || *m_p < '0' || *m_p > '9')
        return false;
      while (m_p != m_end && *m_p >= '0' && *m_p <= '9')
        ++m_p;
    }

    double value = 0.0;
    const auto result = std::from_chars(start, m_p, value);
    if (result.ec != std::errc() || result.ptr != m_p)
      return false;
    out = value;
    return true;
  }

  const char* m_p;
  const char* m_end;
};

void AppendFormatted(double value, std::string& out)
{
  if (!std::isfinite(value))
  {
    out += "null"; // JSON 没有 NaN/Inf；请求体不该出现，兜底成 null
    return;
  }
  char buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  if (result.ec != std::errc())
  {
    out += "null";
    return;
  }
  out.append(buffer, result.ptr);
}

} // namespace

// ---------------- JsonValue ----------------

std::unique_ptr<JsonValue> JsonValue::MakeNull() { return std::make_unique<JsonValue>(Kind::Null); }

std::unique_ptr<JsonValue> JsonValue::MakeBool(bool value)
{
  auto v = std::make_unique<JsonValue>(Kind::Bool);
  v->m_bool = value;
  return v;
}

std::unique_ptr<JsonValue> JsonValue::MakeNumber(double value)
{
  auto v = std::make_unique<JsonValue>(Kind::Number);
  v->m_number = value;
  return v;
}

std::unique_ptr<JsonValue> JsonValue::MakeString(std::string value)
{
  auto v = std::make_unique<JsonValue>(Kind::String);
  v->m_string = std::move(value);
  return v;
}

std::unique_ptr<JsonValue> JsonValue::MakeArray() { return std::make_unique<JsonValue>(Kind::Array); }

std::unique_ptr<JsonValue> JsonValue::MakeObject()
{
  return std::make_unique<JsonValue>(Kind::Object);
}

size_t JsonValue::Size() const { return m_items.size(); }

ui::IJsonValue const& JsonValue::At(size_t i) const
{
  static const JsonValue kNull;
  if (i >= m_items.size())
    return kNull;
  return *m_items[i];
}

ui::IJsonValue const* JsonValue::Find(std::string_view key) const
{
  for (size_t i = 0; i < m_keys.size(); ++i)
  {
    if (m_keys[i] == key)
      return m_items[i].get();
  }
  return nullptr;
}

std::string const& JsonValue::KeyAt(size_t i) const
{
  static const std::string kEmpty;
  if (m_kind != Kind::Object || i >= m_keys.size())
    return kEmpty;
  return m_keys[i];
}

void JsonValue::Push(std::unique_ptr<JsonValue> value) { m_items.push_back(std::move(value)); }

void JsonValue::Set(std::string key, std::unique_ptr<JsonValue> value)
{
  for (size_t i = 0; i < m_keys.size(); ++i)
  {
    if (m_keys[i] == key)
    {
      m_items[i] = std::move(value);
      return;
    }
  }
  m_keys.push_back(std::move(key));
  m_items.push_back(std::move(value));
}

// ---------------- JsonReader ----------------

std::shared_ptr<ui::IJsonValue> JsonReader::Parse(std::string_view text)
{
  if (text.empty())
    return nullptr;
  Parser parser(text);
  auto root = parser.ParseDocument();
  if (!root)
    return nullptr;
  return std::shared_ptr<ui::IJsonValue>(std::move(root));
}

std::shared_ptr<ui::IJsonValue> ParseJson(std::string_view text)
{
  JsonReader reader;
  return reader.Parse(text);
}

// ---------------- JsonWriter ----------------

void JsonWriter::PreValue()
{
  if (m_stack.empty())
    return;
  if (m_stack.back() == '{')
  {
    // 对象里的值必须紧跟在 Key 之后；这里不自动补 key。
    m_afterKey = false;
    return;
  }
  if (m_hadValue.back())
    m_out += ',';
  m_hadValue.back() = true;
}

void JsonWriter::PreKey()
{
  if (m_stack.empty() || m_stack.back() != '{')
    return;
  if (m_afterKey)
    return; // 上一个 key 还没给值，调用方用法错误；保持输出合法优先
  if (m_hadValue.back())
    m_out += ',';
  m_hadValue.back() = true;
}

JsonWriter& JsonWriter::BeginObject()
{
  PreValue();
  m_out += '{';
  m_stack.push_back('{');
  m_hadValue.push_back(false);
  return *this;
}

JsonWriter& JsonWriter::EndObject()
{
  if (!m_stack.empty() && m_stack.back() == '{')
  {
    m_stack.pop_back();
    m_hadValue.pop_back();
    m_afterKey = false;
  }
  m_out += '}';
  return *this;
}

JsonWriter& JsonWriter::BeginArray()
{
  PreValue();
  m_out += '[';
  m_stack.push_back('[');
  m_hadValue.push_back(false);
  return *this;
}

JsonWriter& JsonWriter::EndArray()
{
  if (!m_stack.empty() && m_stack.back() == '[')
  {
    m_stack.pop_back();
    m_hadValue.pop_back();
  }
  m_out += ']';
  return *this;
}

JsonWriter& JsonWriter::Key(std::string_view key)
{
  PreKey();
  m_out += '"';
  m_out += JsonEscape(key);
  m_out += "\":";
  m_afterKey = true;
  return *this;
}

JsonWriter& JsonWriter::String(std::string_view value)
{
  PreValue();
  m_out += '"';
  m_out += JsonEscape(value);
  m_out += '"';
  return *this;
}

JsonWriter& JsonWriter::Number(double value)
{
  PreValue();
  AppendFormatted(value, m_out);
  return *this;
}

JsonWriter& JsonWriter::Int(int64_t value)
{
  PreValue();
  m_out += std::to_string(value);
  return *this;
}

JsonWriter& JsonWriter::Bool(bool value)
{
  PreValue();
  m_out += value ? "true" : "false";
  return *this;
}

JsonWriter& JsonWriter::Null()
{
  PreValue();
  m_out += "null";
  return *this;
}

JsonWriter& JsonWriter::Raw(std::string_view json)
{
  PreValue();
  m_out += json;
  return *this;
}

} // namespace ui::services
