#include "stratum-local/json_utils.h"

#include <cctype>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace stratum_local {

std::string_view trim_whitespace(std::string_view str) {
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.front()))) {
        str.remove_prefix(1);
    }
    while (!str.empty() && std::isspace(static_cast<unsigned char>(str.back()))) {
        str.remove_suffix(1);
    }
    return str;
}

std::string escape_json(std::string_view str) {
    std::string out;
    out.reserve(str.size());
    for (char c : str) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\b') out += "\\b";
        else if (c == '\f') out += "\\f";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
            out += buf;
        } else {
            out += c;
        }
    }
    return out;
}

std::string unescape_json(std::string_view str) {
    if (str.find('\\') == std::string_view::npos) {
        return std::string(str);
    }
    std::string out;
    out.reserve(str.size());
    for (size_t i = 0; i < str.size(); ++i) {
        if (str[i] == '\\' && i + 1 < str.size()) {
            i++;
            switch (str[i]) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                default: out += str[i]; break;
            }
        } else {
            out += str[i];
        }
    }
    return out;
}

size_t find_json_value(std::string_view json, std::string_view key, std::string_view& out_val) {
    std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string_view::npos) return std::string_view::npos;

    pos += needle.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == ':')) {
        pos++;
    }
    if (pos >= json.size()) return std::string_view::npos;

    size_t start = pos;
    if (json[pos] == '"') {
        start = ++pos;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) pos++;
            pos++;
        }
        out_val = json.substr(start, pos - start);
        if (pos < json.size()) pos++; // skip closing quote
    } else if (json[pos] == '[' || json[pos] == '{') {
        char open_char = json[pos];
        char close_char = (open_char == '[') ? ']' : '}';
        int depth = 1;
        pos++;
        while (pos < json.size() && depth > 0) {
            if (json[pos] == open_char) depth++;
            else if (json[pos] == close_char) depth--;
            pos++;
        }
        out_val = json.substr(start, pos - start);
    } else {
        while (pos < json.size() && json[pos] != ',' && json[pos] != '}' && !std::isspace(static_cast<unsigned char>(json[pos]))) {
            pos++;
        }
        out_val = json.substr(start, pos - start);
    }
    return pos;
}

std::vector<std::string_view> split_json_array(std::string_view arr) {
    std::vector<std::string_view> elems;
    arr = trim_whitespace(arr);
    if (arr.size() < 2 || arr.front() != '[' || arr.back() != ']') return elems;
    std::string_view inner = arr.substr(1, arr.size() - 2);

    size_t p = 0;
    while (p < inner.size()) {
        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ',')) {
            p++;
        }
        if (p >= inner.size()) break;

        size_t start = p;
        if (inner[p] == '"') {
            start = ++p;
            while (p < inner.size() && inner[p] != '"') {
                if (inner[p] == '\\' && p + 1 < inner.size()) p++;
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
            if (p < inner.size()) p++;
        } else if (inner[p] == '[' || inner[p] == '{') {
            char op = inner[p];
            char cl = (op == '[') ? ']' : '}';
            int depth = 1;
            p++;
            while (p < inner.size() && depth > 0) {
                if (inner[p] == op) depth++;
                else if (inner[p] == cl) depth--;
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
        } else {
            while (p < inner.size() && inner[p] != ',' && !std::isspace(static_cast<unsigned char>(inner[p]))) {
                p++;
            }
            elems.push_back(inner.substr(start, p - start));
        }
    }
    return elems;
}

std::vector<std::pair<std::string_view, std::string_view>> split_json_object(std::string_view obj) {
    std::vector<std::pair<std::string_view, std::string_view>> entries;
    obj = trim_whitespace(obj);
    if (obj.size() < 2 || obj.front() != '{' || obj.back() != '}') return entries;
    std::string_view inner = obj.substr(1, obj.size() - 2);

    size_t p = 0;
    while (p < inner.size()) {
        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ',')) {
            p++;
        }
        if (p >= inner.size()) break;
        if (inner[p] != '"') break;

        // Parse key
        size_t k_start = ++p;
        while (p < inner.size() && inner[p] != '"') {
            if (inner[p] == '\\' && p + 1 < inner.size()) p++;
            p++;
        }
        if (p >= inner.size()) break;
        std::string_view key = inner.substr(k_start, p - k_start);
        p++; // skip closing quote

        while (p < inner.size() && (std::isspace(static_cast<unsigned char>(inner[p])) || inner[p] == ':')) {
            p++;
        }
        if (p >= inner.size()) break;

        size_t v_start = p;
        if (inner[p] == '"') {
            v_start = ++p;
            while (p < inner.size() && inner[p] != '"') {
                if (inner[p] == '\\' && p + 1 < inner.size()) p++;
                p++;
            }
            std::string_view val = inner.substr(v_start, p - v_start);
            if (p < inner.size()) p++;
            entries.emplace_back(key, val);
        } else if (inner[p] == '[' || inner[p] == '{') {
            char op = inner[p];
            char cl = (op == '[') ? ']' : '}';
            int depth = 1;
            p++;
            while (p < inner.size() && depth > 0) {
                if (inner[p] == op) depth++;
                else if (inner[p] == cl) depth--;
                p++;
            }
            entries.emplace_back(key, inner.substr(v_start, p - v_start));
        } else {
            while (p < inner.size() && inner[p] != ',' && inner[p] != '}' && !std::isspace(static_cast<unsigned char>(inner[p]))) {
                p++;
            }
            entries.emplace_back(key, inner.substr(v_start, p - v_start));
        }
    }
    return entries;
}

} // namespace stratum_local
