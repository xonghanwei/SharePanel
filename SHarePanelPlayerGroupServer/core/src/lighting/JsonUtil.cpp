#include "JsonUtil.h"

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace syncplayer::lighting::json {

const Value* Value::get(const std::string& key) const
{
    if (type != Type::Object) {
        return nullptr;
    }
    for (const auto& entry : object) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

namespace {

void appendUtf8(std::string& out, std::uint32_t codePoint)
{
    if (codePoint <= 0x7Fu) {
        out.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (codePoint >> 6)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else if (codePoint <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (codePoint >> 12)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (codePoint >> 18)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((codePoint >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (codePoint & 0x3Fu)));
    }
}

class Parser {
public:
    explicit Parser(const std::string& text)
        : text_(text)
    {
    }

    bool parse(Value& out, std::string& error)
    {
        skipWhitespace();
        if (!parseValue(out)) {
            error = error_;
            return false;
        }
        skipWhitespace();
        if (position_ != text_.size()) {
            error = "unexpected trailing characters";
            return false;
        }
        return true;
    }

private:
    bool fail(const char* message)
    {
        if (error_.empty()) {
            error_ = message;
            error_ += " at offset " + std::to_string(position_);
        }
        return false;
    }

    void skipWhitespace()
    {
        while (position_ < text_.size()) {
            const char character = text_[position_];
            if (character != ' ' && character != '\t' && character != '\n' &&
                character != '\r') {
                break;
            }
            ++position_;
        }
    }

    bool consume(char expected)
    {
        skipWhitespace();
        if (position_ >= text_.size() || text_[position_] != expected) {
            return false;
        }
        ++position_;
        return true;
    }

    bool parseValue(Value& out)
    {
        skipWhitespace();
        if (position_ >= text_.size()) {
            return fail("unexpected end of input");
        }
        const char character = text_[position_];
        if (character == '{') {
            return parseObject(out);
        }
        if (character == '[') {
            return parseArray(out);
        }
        if (character == '"') {
            out.type = Value::Type::String;
            return parseString(out.text);
        }
        if (character == 't' || character == 'f') {
            out.type = Value::Type::Bool;
            return parseBool(out.boolean);
        }
        if (character == 'n') {
            if (text_.compare(position_, 4, "null") != 0) {
                return fail("invalid literal");
            }
            position_ += 4;
            out.type = Value::Type::Null;
            return true;
        }
        out.type = Value::Type::Number;
        return parseNumber(out.number);
    }

    bool parseObject(Value& out)
    {
        out.type = Value::Type::Object;
        if (!consume('{')) {
            return fail("expected '{'");
        }
        skipWhitespace();
        if (position_ < text_.size() && text_[position_] == '}') {
            ++position_;
            return true;
        }
        while (true) {
            std::string key;
            if (!parseString(key)) {
                return false;
            }
            if (!consume(':')) {
                return fail("expected ':'");
            }
            Value value;
            if (!parseValue(value)) {
                return false;
            }
            out.object.emplace_back(std::move(key), std::move(value));
            skipWhitespace();
            if (position_ < text_.size() && text_[position_] == ',') {
                ++position_;
                continue;
            }
            if (consume('}')) {
                return true;
            }
            return fail("expected ',' or '}'");
        }
    }

    bool parseArray(Value& out)
    {
        out.type = Value::Type::Array;
        if (!consume('[')) {
            return fail("expected '['");
        }
        skipWhitespace();
        if (position_ < text_.size() && text_[position_] == ']') {
            ++position_;
            return true;
        }
        while (true) {
            Value value;
            if (!parseValue(value)) {
                return false;
            }
            out.array.push_back(std::move(value));
            skipWhitespace();
            if (position_ < text_.size() && text_[position_] == ',') {
                ++position_;
                continue;
            }
            if (consume(']')) {
                return true;
            }
            return fail("expected ',' or ']'");
        }
    }

    bool parseString(std::string& out)
    {
        skipWhitespace();
        if (position_ >= text_.size() || text_[position_] != '"') {
            return fail("expected string");
        }
        ++position_;
        out.clear();
        while (position_ < text_.size()) {
            const char character = text_[position_++];
            if (character == '"') {
                return true;
            }
            if (static_cast<unsigned char>(character) < 0x20u) {
                return fail("control character in string");
            }
            if (character != '\\') {
                out.push_back(character);
                continue;
            }
            if (position_ >= text_.size()) {
                return fail("unterminated escape");
            }
            const char escaped = text_[position_++];
            switch (escaped) {
            case '"':
            case '\\':
            case '/':
                out.push_back(escaped);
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
                std::uint32_t codePoint = 0;
                if (!parseHex4(codePoint)) {
                    return false;
                }
                if (codePoint >= 0xD800u && codePoint <= 0xDBFFu &&
                    position_ + 1 < text_.size() && text_[position_] == '\\' &&
                    text_[position_ + 1] == 'u') {
                    position_ += 2;
                    std::uint32_t low = 0;
                    if (!parseHex4(low)) {
                        return false;
                    }
                    if (low < 0xDC00u || low > 0xDFFFu) {
                        return fail("invalid low surrogate");
                    }
                    codePoint = 0x10000u + ((codePoint - 0xD800u) << 10) + (low - 0xDC00u);
                }
                appendUtf8(out, codePoint);
                break;
            }
            default:
                return fail("invalid escape");
            }
        }
        return fail("unterminated string");
    }

    bool parseHex4(std::uint32_t& value)
    {
        if (position_ + 4 > text_.size()) {
            return fail("truncated \\u escape");
        }
        value = 0;
        for (int index = 0; index < 4; ++index) {
            const char character = text_[position_++];
            value <<= 4;
            if (character >= '0' && character <= '9') {
                value |= static_cast<std::uint32_t>(character - '0');
            } else if (character >= 'a' && character <= 'f') {
                value |= static_cast<std::uint32_t>(character - 'a' + 10);
            } else if (character >= 'A' && character <= 'F') {
                value |= static_cast<std::uint32_t>(character - 'A' + 10);
            } else {
                return fail("invalid hex digit");
            }
        }
        return true;
    }

    bool parseBool(bool& out)
    {
        if (text_.compare(position_, 4, "true") == 0) {
            position_ += 4;
            out = true;
            return true;
        }
        if (text_.compare(position_, 5, "false") == 0) {
            position_ += 5;
            out = false;
            return true;
        }
        return fail("invalid boolean");
    }

    bool parseNumber(double& out)
    {
        const std::size_t start = position_;
        if (position_ < text_.size() && text_[position_] == '-') {
            ++position_;
        }
        while (position_ < text_.size() &&
               std::isdigit(static_cast<unsigned char>(text_[position_])) != 0) {
            ++position_;
        }
        if (position_ < text_.size() && text_[position_] == '.') {
            ++position_;
            while (position_ < text_.size() &&
                   std::isdigit(static_cast<unsigned char>(text_[position_])) != 0) {
                ++position_;
            }
        }
        if (position_ < text_.size() &&
            (text_[position_] == 'e' || text_[position_] == 'E')) {
            ++position_;
            if (position_ < text_.size() &&
                (text_[position_] == '+' || text_[position_] == '-')) {
                ++position_;
            }
            while (position_ < text_.size() &&
                   std::isdigit(static_cast<unsigned char>(text_[position_])) != 0) {
                ++position_;
            }
        }
        if (position_ == start) {
            return fail("invalid number");
        }
        const std::string token = text_.substr(start, position_ - start);
        char* end = nullptr;
        errno = 0;
        out = std::strtod(token.c_str(), &end);
        if (end == nullptr || *end != '\0' || errno == ERANGE) {
            return fail("invalid number");
        }
        return true;
    }

    const std::string& text_;
    std::size_t position_ = 0;
    std::string error_;
};

} // namespace

bool parse(const std::string& text, Value& out, std::string& error)
{
    return Parser(text).parse(out, error);
}

std::string escape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        switch (character) {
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
            if (byte < 0x20u) {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x", byte);
                out += buffer;
            } else {
                out.push_back(character);
            }
            break;
        }
    }
    return out;
}

} // namespace syncplayer::lighting::json
