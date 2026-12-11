#pragma once
// Tiny reader for `kscreen-doctor -j` (no JSON library in the host): the "sdr-brightness" of one output.
#include <cctype>
#include <cstdlib>
#include <string>
#include <vector>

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

struct KwinMode {
    std::string id;
    int w = 0, h = 0;
    double hz = 0;
};
struct KwinOutput {
    bool found = false, enabled = false;
    int x = 0, y = 0;  // position in the desktop
    std::string current_mode;
    std::vector<KwinMode> modes;
};

namespace kwin_detail {
inline std::string str_after(const std::string& t, const std::string& key) {  // "key":"value" -> value
    size_t p = t.find("\"" + key + "\":\"");
    if (p == std::string::npos) return {};
    p += key.size() + 4;
    size_t e = t.find('"', p);
    return e == std::string::npos ? std::string() : t.substr(p, e - p);
}
inline double num_after(const std::string& t, const std::string& key, double def = 0) {
    size_t p = t.find("\"" + key + "\":");
    if (p == std::string::npos) return def;
    return std::strtod(t.c_str() + p + key.size() + 3, nullptr);
}
}  // namespace kwin_detail

// One output of `kscreen-doctor -j`: enabled, current mode id, and its modes (id, size, refresh).
inline KwinOutput parse_kwin_output(const std::string& j, const std::string& connector) {
    KwinOutput out;
    std::string t;
    for (char ch : j)
        if (!std::isspace(static_cast<unsigned char>(ch))) t += ch;
    const std::string key = "\"outputs\":[";
    size_t o = t.find(key);
    if (o == std::string::npos) return out;
    int depth = 0;
    size_t start = 0;
    for (size_t i = o + key.size(); i < t.size(); ++i) {
        char ch = t[i];
        if (ch == '"') {
            for (++i; i < t.size() && t[i] != '"'; ++i)
                if (t[i] == '\\') ++i;
            continue;
        }
        if (ch == '{' || ch == '[') {
            if (depth++ == 0) start = i;
        } else if (ch == '}' || ch == ']') {
            if (depth == 0) break;
            if (--depth != 0) continue;
            const std::string full = t.substr(start, i - start + 1);
            std::string top;  // the element's own keys only
            int d = 0;
            for (size_t q = 0; q < full.size(); ++q) {
                char c = full[q];
                if (c == '"') {
                    size_t e = q + 1;
                    while (e < full.size() && full[e] != '"') e += full[e] == '\\' ? 2 : 1;
                    if (d == 1) top.append(full, q, e - q + 1);
                    q = e;
                    continue;
                }
                if (c == '{' || c == '[') d++;
                if (d == 1) top += c;
                if (c == '}' || c == ']') d--;
            }
            if (top.find("\"name\":\"" + connector + "\"") == std::string::npos) continue;
            out.found = true;
            out.enabled = top.find("\"enabled\":true") != std::string::npos;
            out.current_mode = kwin_detail::str_after(top, "currentModeId");
            if (size_t pp = full.find("\"pos\":{"); pp != std::string::npos) {
                std::string po = full.substr(pp, full.find('}', pp) - pp + 1);
                out.x = int(kwin_detail::num_after(po, "x"));
                out.y = int(kwin_detail::num_after(po, "y"));
            }
            size_t m = full.find("\"modes\":[");
            if (m != std::string::npos) {
                size_t q = m + 9, end = full.size();
                int dd = 0;
                size_t ms = 0;
                for (; q < end; ++q) {
                    char c = full[q];
                    if (c == '"') {
                        for (++q; q < end && full[q] != '"'; ++q)
                            if (full[q] == '\\') ++q;
                        continue;
                    }
                    if (c == '{') {
                        if (dd++ == 0) ms = q;
                    } else if (c == '}') {
                        if (--dd == 0) {
                            std::string me = full.substr(ms, q - ms + 1);
                            KwinMode km;
                            km.id = kwin_detail::str_after(me, "id");
                            km.hz = kwin_detail::num_after(me, "refreshRate");
                            km.w = int(kwin_detail::num_after(me, "width"));
                            km.h = int(kwin_detail::num_after(me, "height"));
                            if (!km.id.empty()) out.modes.push_back(km);
                        }
                    } else if (c == ']' && dd == 0) {
                        break;
                    }
                }
            }
            return out;
        }
    }
    return out;
}

// Mode id for w x h closest to hz (exact size only); empty if none.
inline std::string pick_kwin_mode(const KwinOutput& o, int w, int h, double hz) {
    std::string best;
    double bd = 1e9;
    for (auto& m : o.modes) {
        if (m.w != w || m.h != h) continue;
        double dd = m.hz > hz ? m.hz - hz : hz - m.hz;
        if (dd < bd) bd = dd, best = m.id;
    }
    return best;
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
