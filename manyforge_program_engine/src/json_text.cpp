#include "manyforge_program_engine/json_text.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

namespace manyforge::program_engine::json_text {
namespace {

using content_identity::CanonicalValueError;

class Reader {
 public:
  explicit Reader(const std::string_view text) : text_(text) {}

  [[nodiscard]] std::variant<CanonicalValue, std::string> Document() {
    try {
      Skip();
      CanonicalValue value = Value(0U);
      Skip();
      if (at_ != text_.size())
        return Error("trailing data after the JSON value");
      return value;
    } catch (const Failure &failure) {
      return failure.message;
    } catch (const CanonicalValueError &error) {
      return std::string(error.what());
    }
  }

 private:
  struct Failure {
    std::string message;
  };

  [[noreturn]] void Fail(const std::string &message) const {
    throw Failure{message + " at byte " + std::to_string(at_)};
  }
  [[nodiscard]] std::string Error(const std::string &message) const {
    return message + " at byte " + std::to_string(at_);
  }

  void Skip() {
    while (at_ < text_.size() &&
           (text_[at_] == ' ' || text_[at_] == '\n' || text_[at_] == '\r' ||
            text_[at_] == '\t'))
      ++at_;
  }

  [[nodiscard]] char Peek() const {
    if (at_ >= text_.size())
      Fail("unexpected end of the JSON text");
    return text_[at_];
  }

  void Expect(const std::string_view word) {
    if (text_.substr(at_, word.size()) != word)
      Fail("invalid JSON literal");
    at_ += word.size();
  }

  CanonicalValue Value(const std::size_t depth) {
    if (depth >= kMaximumDepth)
      Fail("JSON nesting is too deep");
    const char c = Peek();
    switch (c) {
      case '{':
        return Object(depth);
      case '[':
        return Array(depth);
      case '"':
        return CanonicalValue(String());
      case 't':
        Expect("true");
        return CanonicalValue(true);
      case 'f':
        Expect("false");
        return CanonicalValue(false);
      case 'n':
        Expect("null");
        return CanonicalValue(nullptr);
      default:
        return Number();
    }
  }

  CanonicalValue Object(const std::size_t depth) {
    ++at_;
    CanonicalValue::Object members;
    std::set<std::string> names;
    Skip();
    if (Peek() == '}') {
      ++at_;
      return CanonicalValue(std::move(members));
    }
    for (;;) {
      Skip();
      if (Peek() != '"')
        Fail("a JSON member name must be a string");
      std::string name = String();
      if (!names.insert(name).second)
        Fail("duplicate JSON member name");
      Skip();
      if (Peek() != ':')
        Fail("expected ':' in a JSON object");
      ++at_;
      Skip();
      CanonicalValue value = Value(depth + 1U);
      members.emplace_back(std::move(name), std::move(value));
      Skip();
      const char next = Peek();
      ++at_;
      if (next == '}')
        break;
      if (next != ',')
        Fail("expected ',' or '}' in a JSON object");
    }
    return CanonicalValue(std::move(members));
  }

  CanonicalValue Array(const std::size_t depth) {
    ++at_;
    CanonicalValue::Array items;
    Skip();
    if (Peek() == ']') {
      ++at_;
      return CanonicalValue(std::move(items));
    }
    for (;;) {
      Skip();
      items.push_back(Value(depth + 1U));
      Skip();
      const char next = Peek();
      ++at_;
      if (next == ']')
        break;
      if (next != ',')
        Fail("expected ',' or ']' in a JSON array");
    }
    return CanonicalValue(std::move(items));
  }

  [[nodiscard]] unsigned Hex4() {
    if (at_ + 4U > text_.size())
      Fail("truncated \\u escape");
    unsigned value = 0U;
    for (int i = 0; i < 4; ++i) {
      const char c = text_[at_++];
      value <<= 4U;
      if (c >= '0' && c <= '9')
        value |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f')
        value |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F')
        value |= static_cast<unsigned>(c - 'A' + 10);
      else
        Fail("invalid \\u escape");
    }
    return value;
  }

  static void AppendUtf8(std::string &out, const std::uint32_t code) {
    if (code < 0x80U) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800U) {
      out.push_back(static_cast<char>(0xC0U | (code >> 6U)));
      out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    } else if (code < 0x10000U) {
      out.push_back(static_cast<char>(0xE0U | (code >> 12U)));
      out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    } else {
      out.push_back(static_cast<char>(0xF0U | (code >> 18U)));
      out.push_back(static_cast<char>(0x80U | ((code >> 12U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | ((code >> 6U) & 0x3FU)));
      out.push_back(static_cast<char>(0x80U | (code & 0x3FU)));
    }
  }

  std::string String() {
    ++at_;
    std::string out;
    for (;;) {
      if (at_ >= text_.size())
        Fail("unterminated JSON string");
      const char c = text_[at_++];
      if (c == '"')
        break;
      if (static_cast<unsigned char>(c) < 0x20U)
        Fail("control character in a JSON string");
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (at_ >= text_.size())
        Fail("truncated JSON escape");
      const char e = text_[at_++];
      switch (e) {
        case '"':
          out.push_back('"');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '/':
          out.push_back('/');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'u': {
          std::uint32_t code = Hex4();
          if (code >= 0xD800U && code <= 0xDBFFU) {
            if (text_.substr(at_, 2U) != "\\u")
              Fail("lone surrogate in a JSON string");
            at_ += 2U;
            const std::uint32_t low = Hex4();
            if (low < 0xDC00U || low > 0xDFFFU)
              Fail("lone surrogate in a JSON string");
            code = 0x10000U + ((code - 0xD800U) << 10U) + (low - 0xDC00U);
          } else if (code >= 0xDC00U && code <= 0xDFFFU) {
            Fail("lone surrogate in a JSON string");
          }
          AppendUtf8(out, code);
          break;
        }
        default:
          Fail("invalid JSON escape");
      }
    }
    // The CanonicalValue constructor refuses invalid or non-NFC UTF-8.
    return out;
  }

  CanonicalValue Number() {
    const std::size_t start = at_;
    if (at_ < text_.size() && text_[at_] == '-')
      ++at_;
    const auto digits = [this] {
      const std::size_t first = at_;
      while (at_ < text_.size() && text_[at_] >= '0' && text_[at_] <= '9')
        ++at_;
      return at_ - first;
    };
    const std::size_t integral_at = at_;
    const std::size_t integral = digits();
    if (integral == 0U)
      Fail("invalid JSON value");
    if (integral > 1U && text_[integral_at] == '0')
      Fail("a JSON number has a leading zero");
    if (at_ < text_.size() && text_[at_] == '.') {
      ++at_;
      if (digits() == 0U)
        Fail("a JSON fraction needs digits");
    }
    if (at_ < text_.size() && (text_[at_] == 'e' || text_[at_] == 'E')) {
      ++at_;
      if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-'))
        ++at_;
      if (digits() == 0U)
        Fail("a JSON exponent needs digits");
    }
    double value = 0.0;
    const char *first = text_.data() + start;
    const char *last = text_.data() + at_;
    const auto parsed = std::from_chars(first, last, value);
    if (parsed.ec != std::errc() || parsed.ptr != last || !std::isfinite(value))
      Fail("a JSON number is out of range");
    if (value == 0.0)
      value = 0.0;  // -0 reads as 0.
    return CanonicalValue(value);
  }

  std::string_view text_;
  std::size_t at_{0U};
};

void AppendPythonAscii(std::string &out, const std::string &text) {
  out.push_back('"');
  std::size_t i = 0U;
  const auto byte = [&text](const std::size_t at) {
    return static_cast<unsigned char>(text[at]);
  };
  const auto escape = [&out](const std::uint32_t unit) {
    static constexpr char kHex[] = "0123456789abcdef";
    out += "\\u";
    out.push_back(kHex[(unit >> 12U) & 0xFU]);
    out.push_back(kHex[(unit >> 8U) & 0xFU]);
    out.push_back(kHex[(unit >> 4U) & 0xFU]);
    out.push_back(kHex[unit & 0xFU]);
  };
  while (i < text.size()) {
    const unsigned char c = byte(i);
    if (c < 0x80U) {
      ++i;
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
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
        case '\b':
          out += "\\b";
          break;
        case '\f':
          out += "\\f";
          break;
        default:
          if (c < 0x20U)
            escape(c);
          else
            out.push_back(static_cast<char>(c));
      }
      continue;
    }
    // CanonicalValue strings are valid UTF-8.
    std::uint32_t code = 0U;
    std::size_t length = 0U;
    if ((c & 0xE0U) == 0xC0U) {
      code = c & 0x1FU;
      length = 2U;
    } else if ((c & 0xF0U) == 0xE0U) {
      code = c & 0x0FU;
      length = 3U;
    } else {
      code = c & 0x07U;
      length = 4U;
    }
    for (std::size_t k = 1U; k < length && i + k < text.size(); ++k)
      code = (code << 6U) | (byte(i + k) & 0x3FU);
    i += length;
    if (code >= 0x10000U) {
      const std::uint32_t v = code - 0x10000U;
      escape(0xD800U + (v >> 10U));
      escape(0xDC00U + (v & 0x3FFU));
    } else {
      escape(code);
    }
  }
  out.push_back('"');
}

void AppendPython(std::string &out, const CanonicalValue &value) {
  std::visit(
      [&out](const auto &item) {
        using Item = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<Item, std::nullptr_t>) {
          out += "null";
        } else if constexpr (std::is_same_v<Item, bool>) {
          out += item ? "true" : "false";
        } else if constexpr (std::is_same_v<Item, double>) {
          constexpr double kSafe = 9007199254740991.0;
          if (std::trunc(item) == item && std::fabs(item) <= kSafe)
            out += std::to_string(static_cast<std::int64_t>(item));
          else
            out += content_identity::canonical_json(CanonicalValue(item));
        } else if constexpr (std::is_same_v<Item, std::string>) {
          AppendPythonAscii(out, item);
        } else if constexpr (std::is_same_v<Item, CanonicalValue::Array>) {
          out.push_back('[');
          bool first = true;
          for (const auto &element : item) {
            if (!first)
              out.push_back(',');
            first = false;
            AppendPython(out, element);
          }
          out.push_back(']');
        } else {
          std::vector<const std::pair<std::string, CanonicalValue> *> members;
          members.reserve(item.size());
          for (const auto &member : item)
            members.push_back(&member);
          // UTF-8 byte order is code point order (Python's str order).
          std::sort(members.begin(), members.end(),
                    [](const auto *a, const auto *b) { return a->first < b->first; });
          out.push_back('{');
          bool first = true;
          for (const auto *member : members) {
            if (!first)
              out.push_back(',');
            first = false;
            AppendPythonAscii(out, member->first);
            out.push_back(':');
            AppendPython(out, member->second);
          }
          out.push_back('}');
        }
      },
      value.storage());
}

}  // namespace

std::variant<CanonicalValue, std::string> Parse(const std::string_view text,
                                                const std::size_t maximum_bytes) {
  if (text.size() > maximum_bytes)
    return std::string("the JSON text exceeds ") + std::to_string(maximum_bytes) +
           " bytes";
  return Reader(text).Document();
}

std::string PythonCompactAscii(const CanonicalValue &value) {
  std::string out;
  AppendPython(out, value);
  return out;
}

}  // namespace manyforge::program_engine::json_text
