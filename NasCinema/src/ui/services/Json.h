// SPDX-License-Identifier: AGPL-3.0-or-later
// 服务层的只读 JSON DOM 与解析器（实现 ui::IJsonValue / ui::IJsonReader）。
//
// 自写（≈ 400 行）而不引 nlohmann/json：契约要求只读 DOM，且 UI 层不该把
// 第三方 JSON 类型拉进接口。解析失败一律返回 nullptr，不抛异常（调用方按
// 「协议错误」处理，与网络错误分开）。
//
// 覆盖：中文/UTF-8 原样字节、JSON 转义（含 \uXXXX 代理对）、数字指数形式、
// 任意嵌套（深度上限 256）、大数组。数字按 double 保存（服务端最大是毫秒时间戳，
// 2^53 内精确）。
#pragma once

#include "ui/contracts/IUiServices.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ui::services
{

class JsonValue final : public ui::IJsonValue
{
public:
  enum class Kind
  {
    Null,
    Bool,
    Number,
    String,
    Array,
    Object,
  };

  JsonValue() = default;
  explicit JsonValue(Kind kind) : m_kind(kind) {}

  static std::unique_ptr<JsonValue> MakeNull();
  static std::unique_ptr<JsonValue> MakeBool(bool value);
  static std::unique_ptr<JsonValue> MakeNumber(double value);
  static std::unique_ptr<JsonValue> MakeString(std::string value);
  static std::unique_ptr<JsonValue> MakeArray();
  static std::unique_ptr<JsonValue> MakeObject();

  Kind GetKind() const { return m_kind; }

  bool IsNull() const override { return m_kind == Kind::Null; }
  bool IsArray() const override { return m_kind == Kind::Array; }
  bool IsObject() const override { return m_kind == Kind::Object; }
  bool IsBool() const override { return m_kind == Kind::Bool; }
  bool IsNumber() const { return m_kind == Kind::Number; }
  bool IsString() const { return m_kind == Kind::String; }

  size_t Size() const override;
  ui::IJsonValue const& At(size_t i) const override;
  ui::IJsonValue const* Find(std::string_view key) const override;
  // 对象第 i 个键（与 At(i) 平行、按插入顺序）；非对象或越界返回空串。
  std::string const& KeyAt(size_t i) const;

  std::string const& AsString() const override { return m_string; }
  double AsNumber() const override { return m_kind == Kind::Number ? m_number : 0.0; }
  bool AsBool() const override { return m_kind == Kind::Bool && m_bool; }

  // 构造用：数组 push / 对象 set（保持插入顺序，重复 key 覆盖第一个）。
  void Push(std::unique_ptr<JsonValue> value);
  void Set(std::string key, std::unique_ptr<JsonValue> value);

private:
  Kind m_kind = Kind::Null;
  bool m_bool = false;
  double m_number = 0.0;
  std::string m_string;
  std::vector<std::unique_ptr<JsonValue>> m_items; // array 或 object 的值
  std::vector<std::string> m_keys;                 // 仅 object，与 m_items 平行
};

class JsonReader final : public ui::IJsonReader
{
public:
  std::shared_ptr<ui::IJsonValue> Parse(std::string_view text) override;
};

// 便捷入口（内部同样走 JsonReader；失败返回 nullptr）。
std::shared_ptr<ui::IJsonValue> ParseJson(std::string_view text);

// 紧凑 JSON 写出器：请求体要按实际发送的字节参与 Authx 签名，所以不能用
// 平台 JSON 序列化器（不同版本的空格/转义规则会让签名对不上）。
class JsonWriter
{
public:
  JsonWriter& BeginObject();
  JsonWriter& EndObject();
  JsonWriter& BeginArray();
  JsonWriter& EndArray();
  JsonWriter& Key(std::string_view key);
  JsonWriter& String(std::string_view value);
  JsonWriter& Number(double value);
  JsonWriter& Int(int64_t value);
  JsonWriter& Bool(bool value);
  JsonWriter& Null();
  JsonWriter& Raw(std::string_view json); // 调用方保证合法（仅自测用）

  std::string const& Build() const { return m_out; }

private:
  void PreValue();
  void PreKey();

  std::string m_out;
  std::vector<char> m_stack;      // '{' 或 '['
  std::vector<bool> m_hadValue;   // 与 m_stack 平行：当前容器是否已有成员
  bool m_afterKey = false;
};

} // namespace ui::services
