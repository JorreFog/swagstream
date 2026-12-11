#pragma once
// Tiny reader for `kscreen-doctor -j` (no JSON library in the host): the "sdr-brightness" of one output.
#include <cctype>
#include <cstdlib>
#include <string>

namespace swag::host {

// Returns the output's SDR reference luminance in nits, or 0 when the output or the key is missing.
inline float parse_kwin_sdr_brightness(const std::string& j, const std::string& connector) {
    std::string t;  // whitespace-free copy (output names and keys contain no spaces)
    t.reserve(j.size());
    for (char ch : j)
        if (!std::isspace(static_cast<unsigned char>(ch))) t += ch;
    const std::string key = "\"outputs\":[";
    size_t o = t.find(key);
    if (o == std::string::npos) return 0;
    // Walk the outputs array element by element (bracket depth), pick the element named `connector`.
    int depth = 0;
    size_t start = 0;
    for (size_t i = o + key.size(); i < t.size(); ++i) {
        char ch = t[i];
        if (ch == '"') {  // skip strings
            for (++i; i < t.size() && t[i] != '"'; ++i)
                if (t[i] == '\\') ++i;
            continue;
        }
        if (ch == '{' || ch == '[') {
            if (depth++ == 0) start = i;
        } else if (ch == '}' || ch == ']') {
            if (depth == 0) break;  // end of the outputs array
            if (--depth == 0) {
                // Keep only the element's own top-level text: nested objects/arrays (modes, pos, ...) may hold
                // other "name" keys.
                std::string el;
                int d = 0;
                for (size_t q = start; q <= i; ++q) {
                    char c = t[q];
                    if (c == '"') {
                        size_t e = q + 1;
                        while (e < t.size() && t[e] != '"') e += t[e] == '\\' ? 2 : 1;
                        if (d == 1) el.append(t, q, e - q + 1);
                        q = e;
                        continue;
                    }
                    if (c == '{' || c == '[') d++;
                    if (d == 1) el += c;
                    if (c == '}' || c == ']') d--;
                }
                if (el.find("\"name\":\"" + connector + "\"") == std::string::npos) continue;
                const std::string k = "\"sdr-brightness\":";
                size_t p = el.find(k);
                return p == std::string::npos ? 0.0f : std::strtof(el.c_str() + p + k.size(), nullptr);
            }
        }
    }
    return 0;
}

// From `kscreen-doctor -o` text: 1 = the output's "HDR: enabled", 0 = disabled, -1 = output/line not found.
// Header lines are "Output: <id> <name> <uuid>" (ANSI colour codes stripped here), details are tab-indented.
inline int parse_kwin_hdr_enabled(const std::string& text, const std::string& connector) {
    std::string t;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\x1b') {  // CSI ... m
            while (i < text.size() && text[i] != 'm') ++i;
            continue;
        }
        t += text[i];
    }
    bool in = false;
    size_t pos = 0;
    while (pos < t.size()) {
        size_t e = t.find('\n', pos);
        if (e == std::string::npos) e = t.size();
        std::string line = t.substr(pos, e - pos);
        pos = e + 1;
        if (line.rfind("Output:", 0) == 0) {
            in = (line + " ").find(" " + connector + " ") != std::string::npos;
            continue;
        }
        if (!in) continue;
        size_t h = line.find("HDR:");
        if (h != std::string::npos && line.find_first_not_of(" \t") == h)
            return line.find("enabled", h) != std::string::npos ? 1 : 0;
    }
    return -1;
}

}  // namespace swag::host
