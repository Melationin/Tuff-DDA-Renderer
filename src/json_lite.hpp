#pragma once

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tuff::vkc::json {

enum class Kind : uint8_t {
  Null = 0,
  Bool,
  Number,
  String,
  Array,
  Object
};

struct Value {
  using Array = std::vector<Value>;
  using Object = std::vector<std::pair<std::string, Value>>;

  Kind kind = Kind::Null;
  bool boolVal = false;
  double numVal = 0.0;
  std::string strVal;
  Array arrVal;
  Object objVal;

  bool isNull() const { return kind == Kind::Null; }
  bool isBool() const { return kind == Kind::Bool; }
  bool isNumber() const { return kind == Kind::Number; }
  bool isString() const { return kind == Kind::String; }
  bool isArray() const { return kind == Kind::Array; }
  bool isObject() const { return kind == Kind::Object; }

  bool asBool(bool def = false) const { return kind == Kind::Bool ? boolVal : def; }
  double asDouble(double def = 0.0) const { return kind == Kind::Number ? numVal : def; }
  float asFloat(float def = 0.0f) const {
    return kind == Kind::Number ? static_cast<float>(numVal) : def;
  }
  int asInt(int def = 0) const {
    return kind == Kind::Number ? static_cast<int>(numVal) : def;
  }

  const std::string& asString() const {
    static const std::string kEmpty;
    return kind == Kind::String ? strVal : kEmpty;
  }

  const Array& asArray() const {
    static const Array kEmpty;
    return kind == Kind::Array ? arrVal : kEmpty;
  }

  const Object& asObject() const {
    static const Object kEmpty;
    return kind == Kind::Object ? objVal : kEmpty;
  }

  const Value* find(std::string_view key) const {
    if (kind != Kind::Object) {
      return nullptr;
    }
    for (const auto& kv : objVal) {
      if (kv.first == key) {
        return &kv.second;
      }
    }
    return nullptr;
  }

  std::string_view getString(std::string_view key, std::string_view def = {}) const {
    const Value* v = find(key);
    return (v && v->kind == Kind::String) ? std::string_view(v->strVal) : def;
  }

  double getDouble(std::string_view key, double def = 0.0) const {
    const Value* v = find(key);
    return (v && v->kind == Kind::Number) ? v->numVal : def;
  }

  float getFloat(std::string_view key, float def = 0.0f) const {
    const Value* v = find(key);
    return (v && v->kind == Kind::Number) ? static_cast<float>(v->numVal) : def;
  }

  int getInt(std::string_view key, int def = 0) const {
    const Value* v = find(key);
    return (v && v->kind == Kind::Number) ? static_cast<int>(v->numVal) : def;
  }

  bool getBool(std::string_view key, bool def = false) const {
    const Value* v = find(key);
    return (v && v->kind == Kind::Bool) ? v->boolVal : def;
  }
};

namespace detail {

class Parser {
public:
  explicit Parser(std::string_view src) : src_(src) {}

  bool parseRoot(Value& out, std::string* err) {
    skipWs();
    if (!parseValue(out, 0)) {
      if (err) {
        *err = err_;
      }
      return false;
    }
    skipWs();
    return true;
  }

private:
  std::string_view src_;
  size_t pos_ = 0;
  std::string err_;

  void skipWs() {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool fail(std::string msg) {
    err_ = std::move(msg);
    return false;
  }

  static void appendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  }

  bool parseHex4(uint32_t& out) {
    if (pos_ + 4 > src_.size()) {
      return false;
    }
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = src_[pos_++];
      v <<= 4;
      if (c >= '0' && c <= '9') {
        v |= static_cast<uint32_t>(c - '0');
      } else if (c >= 'a' && c <= 'f') {
        v |= static_cast<uint32_t>(10 + (c - 'a'));
      } else if (c >= 'A' && c <= 'F') {
        v |= static_cast<uint32_t>(10 + (c - 'A'));
      } else {
        return false;
      }
    }
    out = v;
    return true;
  }

  bool parseString(std::string& out) {
    if (pos_ >= src_.size() || src_[pos_] != '"') {
      return fail("expected '\"'");
    }
    ++pos_;
    out.clear();
    const size_t fastStart = pos_;
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == '"') {
        out.append(src_.substr(fastStart, pos_ - fastStart));
        ++pos_;
        return true;
      }
      if (c == '\\') {
        out.append(src_.substr(fastStart, pos_ - fastStart));
        break;
      }
      ++pos_;
    }

    while (pos_ < src_.size()) {
      const char c = src_[pos_++];
      if (c == '"') {
        return true;
      }
      if (c == '\\') {
        if (pos_ >= src_.size()) {
          return fail("unterminated escape");
        }
        const char esc = src_[pos_++];
        switch (esc) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          uint32_t cp = 0;
          if (!parseHex4(cp)) {
            return fail("invalid \\uXXXX escape");
          }
          if (cp >= 0xD800u && cp <= 0xDBFFu && pos_ + 2 <= src_.size() &&
              src_[pos_] == '\\' && src_[pos_ + 1] == 'u') {
            pos_ += 2;
            uint32_t lo = 0;
            if (!parseHex4(lo)) {
              return fail("invalid surrogate pair");
            }
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
          }
          appendUtf8(out, cp);
          break;
        }
        default:
          return fail("invalid escape char");
        }
      } else {
        out.push_back(c);
      }
    }
    return fail("unterminated string");
  }

  bool parseNumber(double& out) {
    const char* begin = src_.data() + pos_;
    const char* end = src_.data() + src_.size();
    auto res = std::from_chars(begin, end, out);
    if (res.ec != std::errc{} || res.ptr == begin) {
      return fail("invalid number");
    }
    pos_ = static_cast<size_t>(res.ptr - src_.data());
    return true;
  }

  bool parseValue(Value& out, int depth) {
    if (depth > 16384) {
      return fail("JSON nesting depth exceeded");
    }
    skipWs();
    if (pos_ >= src_.size()) {
      return fail("unexpected EOF");
    }

    const char c = src_[pos_];
    if (c == '"') {
      out.kind = Kind::String;
      return parseString(out.strVal);
    }
    if (c == '{') {
      out.kind = Kind::Object;
      ++pos_;
      skipWs();
      if (pos_ < src_.size() && src_[pos_] == '}') {
        ++pos_;
        return true;
      }
      while (true) {
        skipWs();
        std::string key;
        if (!parseString(key)) {
          return false;
        }
        skipWs();
        if (pos_ >= src_.size() || src_[pos_] != ':') {
          return fail("expected ':'");
        }
        ++pos_;
        Value val;
        if (!parseValue(val, depth + 1)) {
          return false;
        }
        out.objVal.emplace_back(std::move(key), std::move(val));
        skipWs();
        if (pos_ >= src_.size()) {
          return fail("unterminated object");
        }
        if (src_[pos_] == '}') {
          ++pos_;
          return true;
        }
        if (src_[pos_] != ',') {
          return fail("expected ',' or '}'");
        }
        ++pos_;
      }
    }
    if (c == '[') {
      out.kind = Kind::Array;
      ++pos_;
      skipWs();
      if (pos_ < src_.size() && src_[pos_] == ']') {
        ++pos_;
        return true;
      }
      while (true) {
        Value elem;
        if (!parseValue(elem, depth + 1)) {
          return false;
        }
        out.arrVal.push_back(std::move(elem));
        skipWs();
        if (pos_ >= src_.size()) {
          return fail("unterminated array");
        }
        if (src_[pos_] == ']') {
          ++pos_;
          return true;
        }
        if (src_[pos_] != ',') {
          return fail("expected ',' or ']'");
        }
        ++pos_;
      }
    }
    if (c == 't' && src_.substr(pos_).starts_with("true")) {
      out.kind = Kind::Bool;
      out.boolVal = true;
      pos_ += 4;
      return true;
    }
    if (c == 'f' && src_.substr(pos_).starts_with("false")) {
      out.kind = Kind::Bool;
      out.boolVal = false;
      pos_ += 5;
      return true;
    }
    if (c == 'n' && src_.substr(pos_).starts_with("null")) {
      out.kind = Kind::Null;
      pos_ += 4;
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
      out.kind = Kind::Number;
      return parseNumber(out.numVal);
    }
    return fail("unexpected token");
  }
};

} // namespace detail

inline bool parse(std::string_view text, Value& out, std::string* error = nullptr) {
  out = Value{};
  detail::Parser p(text);
  return p.parseRoot(out, error);
}

} // namespace tuff::vkc::json
