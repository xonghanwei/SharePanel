#pragma once

#include <string>
#include <utility>
#include <vector>

namespace syncplayer::lighting::json {

// 最小 JSON 值/解析器，仅供本模块内部索引文件使用。
struct Value {
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<Value> array;
    std::vector<std::pair<std::string, Value>> object;

    const Value* get(const std::string& key) const;
};

bool parse(const std::string& text, Value& out, std::string& error);

std::string escape(const std::string& value);

} // namespace syncplayer::lighting::json
