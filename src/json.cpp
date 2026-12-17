#include "json.hpp"

namespace bminor {

namespace {

std::size_t utf8Length(std::string_view text) {
    const auto lead = static_cast<unsigned char>(text.front());
    const std::size_t length = lead < 0xc2 || lead > 0xf4 ? 0
                               : lead < 0xe0              ? 2
                               : lead < 0xf0              ? 3
                                                          : 4;
    if (length == 0 || text.size() < length) {
        return 0;
    }
    const auto second = static_cast<unsigned char>(text[1]);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second > 0x9f) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second > 0x8f)) {
        return 0;
    }
    for (std::size_t i = 1; i < length; ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xc0) != 0x80) {
            return 0;
        }
    }
    return length;
}

} // namespace

void writeJsonString(std::ostream& out, std::string_view value) {
    constexpr std::string_view hex = "0123456789abcdef";

    out << '"';
    while (!value.empty()) {
        const auto c = static_cast<unsigned char>(value.front());
        if (c >= 0x80) {
            if (const auto length = utf8Length(value)) {
                out << value.substr(0, length);
                value.remove_prefix(length);
                continue;
            }
            out << "\\ufffd";
        } else if (c == '"' || c == '\\') {
            out << '\\' << static_cast<char>(c);
        } else if (c < 0x20) {
            out << "\\u00" << hex[c >> 4] << hex[c & 0x0f];
        } else {
            out << static_cast<char>(c);
        }
        value.remove_prefix(1);
    }
    out << '"';
}

} // namespace bminor
