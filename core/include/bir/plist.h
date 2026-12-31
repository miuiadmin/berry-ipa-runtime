// 纯 C++20 Apple Binary Plist (bplist00) 与 XML Plist 解析器
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <map>
#include <string>
#include <vector>

namespace bir {

struct PlistValue {
    enum class Kind { Null, Bool, Int, Real, String, Data, Array, Dict };
    Kind kind = Kind::Null;
    bool bool_val = false;
    int64_t int_val = 0;
    double real_val = 0.0;
    std::string str_val;
    std::vector<uint8_t> data_val;
    std::vector<PlistValue> array_val;
    std::map<std::string, PlistValue> dict_val;

    const PlistValue* get(const std::string& key) const {
        if (kind != Kind::Dict) return nullptr;
        auto it = dict_val.find(key);
        return (it != dict_val.end()) ? &it->second : nullptr;
    }

    std::string get_string(const std::string& key, const std::string& def = "") const {
        const auto* v = get(key);
        return (v && v->kind == Kind::String) ? v->str_val : def;
    }
};

bool parse_plist(const uint8_t* data, size_t size, PlistValue& out, std::string& err);

} // namespace bir
