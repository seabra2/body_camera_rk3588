#ifndef RECORD_DEVICE_APP_NODES_JSON_HPP
#define RECORD_DEVICE_APP_NODES_JSON_HPP

#include <cstdio>
#include <string>
#include <type_traits>

namespace nodes {

inline std::string jsonString(const std::string &text)
{
    std::string out = "\"";
    for (const char ch : text) {
        switch (ch) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20U) {
                char escaped[8];
                std::snprintf(escaped, sizeof(escaped), "\\u%04x", static_cast<unsigned>(ch));
                out += escaped;
            } else {
                out += ch;
            }
        }
    }
    return out + '"';
}

// 按添加顺序拼出一个 JSON 对象
class JsonObject {
public:
    JsonObject &add(const char *key, const std::string &value) { return raw(key, jsonString(value)); }
    JsonObject &add(const char *key, const char *value) { return raw(key, jsonString(value)); }
    JsonObject &add(const char *key, bool value) { return raw(key, value ? "true" : "false"); }

    JsonObject &add(const char *key, double value)
    {
        char text[64];
        std::snprintf(text, sizeof(text), "%.3f", value);
        return raw(key, text);
    }

    template <typename T, std::enable_if_t<std::is_integral<T>::value, int> = 0>
    JsonObject &add(const char *key, T value)
    {
        return raw(key, std::to_string(value));
    }

    // 空字符串写成 null
    JsonObject &addOptional(const char *key, const std::string &value)
    {
        return raw(key, value.empty() ? "null" : jsonString(value));
    }

    // value 已经是合法的 JSON
    JsonObject &raw(const char *key, const std::string &value)
    {
        body_ += (body_.empty() ? "" : ",") + jsonString(key) + ":" + value;
        return *this;
    }

    std::string str() const { return "{" + body_ + "}"; }

private:
    std::string body_;
};

}  // namespace nodes

#endif
