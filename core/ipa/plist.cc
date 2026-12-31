// 纯 C++20 Apple Binary Plist (bplist00) 与轻量 XML Plist 解析器
#include "bir/plist.h"

#include <string.h>

namespace bir {
namespace {

uint64_t read_be(const uint8_t* p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

bool parse_bplist(const uint8_t* data, size_t size, PlistValue& out, std::string& err) {
    if (size < 40) { err = "bplist00 too short"; return false; }
    const uint8_t* tr = data + size - 32;
    size_t off_sz = tr[6];
    size_t ref_sz = tr[7];
    uint64_t num_obj = read_be(tr + 8, 8);
    uint64_t top_obj = read_be(tr + 16, 8);
    uint64_t off_tbl = read_be(tr + 24, 8);

    if (off_sz == 0 || off_sz > 8 || ref_sz == 0 || ref_sz > 8 ||
        num_obj == 0 || num_obj > 200000 ||
        off_tbl < 8 || off_tbl + num_obj * off_sz > size - 32) {
        err = "invalid bplist00 trailer";
        return false;
    }

    std::vector<uint64_t> offsets((size_t)num_obj);
    for (size_t i = 0; i < (size_t)num_obj; i++) {
        offsets[i] = read_be(data + off_tbl + i * off_sz, off_sz);
    }

    auto read_len = [&](uint8_t marker, size_t& pos, size_t& len) -> bool {
        uint8_t lo = marker & 0x0fu;
        if (lo != 0x0fu) { len = lo; return true; }
        if (pos >= off_tbl) return false;
        uint8_t im = data[pos++];
        if ((im >> 4) != 0x1u) return false;
        size_t ib = 1u << (im & 0x0fu);
        if (ib > 8 || pos + ib > off_tbl) return false;
        len = (size_t)read_be(data + pos, ib);
        pos += ib;
        return true;
    };

    auto parse_obj = [&](auto&& self, uint64_t idx, int depth, PlistValue& v) -> bool {
        if (depth > 64 || idx >= num_obj) { err = "bplist00 ref out of range"; return false; }
        uint64_t off = offsets[(size_t)idx];
        if (off < 8 || off >= off_tbl) { err = "bplist00 offset out of range"; return false; }
        uint8_t marker = data[off];
        uint8_t hi = marker >> 4;
        uint8_t lo = marker & 0x0fu;
        size_t pos = (size_t)off + 1;

        if (hi == 0x0u) {
            if (lo == 0x8u) { v.kind = PlistValue::Kind::Bool; v.bool_val = false; }
            else if (lo == 0x9u) { v.kind = PlistValue::Kind::Bool; v.bool_val = true; }
            else { v.kind = PlistValue::Kind::Null; }
            return true;
        }
        if (hi == 0x1u) {
            size_t nb = 1u << lo;
            if (nb > 8 || pos + nb > off_tbl) return false;
            v.kind = PlistValue::Kind::Int;
            v.int_val = (int64_t)read_be(data + pos, nb);
            return true;
        }
        if (hi == 0x2u) {
            size_t nb = 1u << lo;
            if ((nb != 4 && nb != 8) || pos + nb > off_tbl) return false;
            v.kind = PlistValue::Kind::Real;
            uint64_t bits = read_be(data + pos, nb);
            if (nb == 4) { uint32_t b32 = (uint32_t)bits; float f = 0; memcpy(&f, &b32, 4); v.real_val = f; }
            else { double d = 0; memcpy(&d, &bits, 8); v.real_val = d; }
            return true;
        }
        if (hi == 0x4u) {
            size_t len = 0;
            if (!read_len(marker, pos, len) || pos + len > off_tbl) return false;
            v.kind = PlistValue::Kind::Data;
            v.data_val.assign(data + pos, data + pos + len);
            return true;
        }
        if (hi == 0x5u) {
            size_t len = 0;
            if (!read_len(marker, pos, len) || pos + len > off_tbl) return false;
            v.kind = PlistValue::Kind::String;
            v.str_val.assign(reinterpret_cast<const char*>(data + pos), len);
            return true;
        }
        if (hi == 0x6u) {
            size_t chars = 0;
            if (!read_len(marker, pos, chars) || pos + chars * 2 > off_tbl) return false;
            v.kind = PlistValue::Kind::String;
            v.str_val.clear();
            for (size_t i = 0; i < chars; i++) {
                uint16_t cp = (uint16_t)read_be(data + pos + i * 2, 2);
                if (cp < 0x80) v.str_val.push_back((char)cp);
                else if (cp < 0x800) {
                    v.str_val.push_back((char)(0xC0 | (cp >> 6)));
                    v.str_val.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    v.str_val.push_back((char)(0xE0 | (cp >> 12)));
                    v.str_val.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    v.str_val.push_back((char)(0x80 | (cp & 0x3F)));
                }
            }
            return true;
        }
        if (hi == 0xAu) {
            size_t cnt = 0;
            if (!read_len(marker, pos, cnt) || pos + cnt * ref_sz > off_tbl) return false;
            v.kind = PlistValue::Kind::Array;
            v.array_val.resize(cnt);
            for (size_t i = 0; i < cnt; i++) {
                uint64_t r = read_be(data + pos + i * ref_sz, ref_sz);
                if (!self(self, r, depth + 1, v.array_val[i])) return false;
            }
            return true;
        }
        if (hi == 0xDu) {
            size_t cnt = 0;
            if (!read_len(marker, pos, cnt) || pos + cnt * 2 * ref_sz > off_tbl) return false;
            v.kind = PlistValue::Kind::Dict;
            size_t val_pos = pos + cnt * ref_sz;
            for (size_t i = 0; i < cnt; i++) {
                PlistValue kv, vv;
                uint64_t kr = read_be(data + pos + i * ref_sz, ref_sz);
                uint64_t vr = read_be(data + val_pos + i * ref_sz, ref_sz);
                if (!self(self, kr, depth + 1, kv) || !self(self, vr, depth + 1, vv)) return false;
                if (kv.kind == PlistValue::Kind::String) v.dict_val[kv.str_val] = std::move(vv);
            }
            return true;
        }
        v.kind = PlistValue::Kind::Null;
        return true;
    };

    return parse_obj(parse_obj, top_obj, 0, out);
}

bool parse_xml_plist(const uint8_t* data, size_t size, PlistValue& out, std::string& err) {
    std::string xml(reinterpret_cast<const char*>(data), size);
    size_t pos = xml.find("<dict>");
    if (pos == std::string::npos) { err = "xml plist missing <dict>"; return false; }
    pos += 6;
    out.kind = PlistValue::Kind::Dict;

    while (pos < xml.size()) {
        size_t k0 = xml.find("<key>", pos);
        if (k0 == std::string::npos) break;
        size_t k1 = xml.find("</key>", k0 + 5);
        if (k1 == std::string::npos) break;
        std::string key = xml.substr(k0 + 5, k1 - (k0 + 5));
        pos = k1 + 6;
        while (pos < xml.size() && (xml[pos] == ' ' || xml[pos] == '\n' || xml[pos] == '\r' || xml[pos] == '\t')) pos++;
        if (xml.compare(pos, 8, "<string>") == 0) {
            size_t s1 = xml.find("</string>", pos + 8);
            if (s1 == std::string::npos) break;
            PlistValue v; v.kind = PlistValue::Kind::String; v.str_val = xml.substr(pos + 8, s1 - (pos + 8));
            out.dict_val[key] = std::move(v);
            pos = s1 + 9;
        } else if (xml.compare(pos, 9, "<integer>") == 0) {
            size_t i1 = xml.find("</integer>", pos + 9);
            if (i1 == std::string::npos) break;
            PlistValue v; v.kind = PlistValue::Kind::Int; v.int_val = atoll(xml.substr(pos + 9, i1 - (pos + 9)).c_str());
            out.dict_val[key] = std::move(v);
            pos = i1 + 10;
        } else if (xml.compare(pos, 7, "<true/>") == 0) {
            PlistValue v; v.kind = PlistValue::Kind::Bool; v.bool_val = true;
            out.dict_val[key] = std::move(v);
            pos += 7;
        } else if (xml.compare(pos, 8, "<false/>") == 0) {
            PlistValue v; v.kind = PlistValue::Kind::Bool; v.bool_val = false;
            out.dict_val[key] = std::move(v);
            pos += 8;
        }
    }
    return true;
}

} // namespace

bool parse_plist(const uint8_t* data, size_t size, PlistValue& out, std::string& err) {
    if (!data || size < 8) { err = "empty plist"; return false; }
    if (memcmp(data, "bplist00", 8) == 0) return parse_bplist(data, size, out, err);
    return parse_xml_plist(data, size, out, err);
}

} // namespace bir
