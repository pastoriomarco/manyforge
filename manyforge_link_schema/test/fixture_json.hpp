#pragma once

// Reads a fixture file (canonical JSON or pretty-printed JSON) into a
// CanonicalValue. Test-only: the fixtures' manifests and the L3 answers are
// pretty-printed; parse_canonical_json reads only canonical bytes.

#include <manyforge_content_identity/canonical_value.hpp>

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace manyforge::link::test {

using content_identity::CanonicalValue;

class FixtureJson {
 public:
  explicit FixtureJson(std::string_view text) : s_(text) {}

  CanonicalValue Parse() {
    auto v = Value();
    Space();
    if (i_ != s_.size()) throw std::runtime_error("fixture JSON: trailing bytes");
    return v;
  }

 private:
  void Space() {
    while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
  }
  char Peek() {
    Space();
    if (i_ >= s_.size()) throw std::runtime_error("fixture JSON: unexpected end");
    return s_[i_];
  }
  void Expect(char c) {
    if (Peek() != c) throw std::runtime_error(std::string("fixture JSON: expected ") + c);
    ++i_;
  }
  bool Word(std::string_view w) {
    Space();
    if (s_.substr(i_, w.size()) != w) return false;
    i_ += w.size();
    return true;
  }
  static void Utf8(std::string &out, unsigned cp) {
    if (cp < 0x80U) {
      out += static_cast<char>(cp);
    } else if (cp < 0x800U) {
      out += static_cast<char>(0xC0U | (cp >> 6U));
      out += static_cast<char>(0x80U | (cp & 0x3FU));
    } else if (cp < 0x10000U) {
      out += static_cast<char>(0xE0U | (cp >> 12U));
      out += static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
      out += static_cast<char>(0x80U | (cp & 0x3FU));
    } else {
      out += static_cast<char>(0xF0U | (cp >> 18U));
      out += static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU));
      out += static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU));
      out += static_cast<char>(0x80U | (cp & 0x3FU));
    }
  }
  unsigned Hex4() {
    const auto h = std::string(s_.substr(i_, 4U));
    i_ += 4U;
    return static_cast<unsigned>(std::stoul(h, nullptr, 16));
  }
  std::string String() {
    Expect('"');
    std::string out;
    while (true) {
      if (i_ >= s_.size()) throw std::runtime_error("fixture JSON: open string");
      const char c = s_[i_++];
      if (c == '"') return out;
      if (c != '\\') {
        out += c;
        continue;
      }
      const char e = s_[i_++];
      switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
          unsigned cp = Hex4();
          if (cp >= 0xD800U && cp < 0xDC00U && s_.substr(i_, 2U) == "\\u") {
            i_ += 2U;
            cp = 0x10000U + ((cp - 0xD800U) << 10U) + (Hex4() - 0xDC00U);
          }
          Utf8(out, cp);
          break;
        }
        default: out += e;
      }
    }
  }
  CanonicalValue Value() {
    const char c = Peek();
    if (c == '{') {
      ++i_;
      CanonicalValue::Object members;
      if (Peek() == '}') {
        ++i_;
        return CanonicalValue(std::move(members));
      }
      while (true) {
        auto key = String();
        Expect(':');
        members.emplace_back(std::move(key), Value());
        if (Peek() == ',') {
          ++i_;
          continue;
        }
        Expect('}');
        return CanonicalValue(std::move(members));
      }
    }
    if (c == '[') {
      ++i_;
      CanonicalValue::Array items;
      if (Peek() == ']') {
        ++i_;
        return CanonicalValue(std::move(items));
      }
      while (true) {
        items.push_back(Value());
        if (Peek() == ',') {
          ++i_;
          continue;
        }
        Expect(']');
        return CanonicalValue(std::move(items));
      }
    }
    if (c == '"') return CanonicalValue(String());
    if (Word("true")) return CanonicalValue(true);
    if (Word("false")) return CanonicalValue(false);
    if (Word("null")) return CanonicalValue(nullptr);
    const char *begin = s_.data() + i_;
    char *end = nullptr;
    const double d = std::strtod(begin, &end);
    if (end == begin) throw std::runtime_error("fixture JSON: bad value");
    i_ += static_cast<std::size_t>(end - begin);
    return CanonicalValue(d == 0.0 ? 0.0 : d);
  }

  std::string_view s_;
  std::size_t i_{0U};
};

inline CanonicalValue ReadFixture(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot read " + path.string());
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  return FixtureJson(text).Parse();
}

}  // namespace manyforge::link::test
