// parse_kwin_sdr_brightness on a trimmed `kscreen-doctor -j` shape: nested objects/arrays, a mode named like a
// connector-ish string, key order with sdr-brightness before name.
#include <cstdio>
#include "../session/kwin_json.h"
using swag::host::parse_kwin_sdr_brightness;
int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--live-text") {  // kscreen-doctor -o | test_kwin_json --live-text C
        std::string j;
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, stdin)) > 0) j.append(b, n);
        std::printf("%s hdr %d\n", argv[2], swag::host::parse_kwin_hdr_enabled(j, argv[2]));
        return 0;
    }
    if (argc > 2 && std::string(argv[1]) == "--live-output") {
        std::string j;
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, stdin)) > 0) j.append(b, n);
        auto o = swag::host::parse_kwin_output(j, argv[2]);
        std::printf("%s found %d enabled %d current %s modes %zu, 1920x1080@120 -> %s, pos %d,%d\n", argv[2], o.found,
                    o.enabled, o.current_mode.c_str(), o.modes.size(), swag::host::pick_kwin_mode(o, 1920, 1080, 120).c_str(),
                    o.x, o.y);
        return 0;
    }
    if (argc > 2) {  // live: test_kwin_json --live CONNECTOR (reads stdin)
        std::string j, l;
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, stdin)) > 0) j.append(b, n);
        std::printf("%s sdr-brightness %.0f\n", argv[2], parse_kwin_sdr_brightness(j, argv[2]));
        return 0;
    }
    const char* j = R"({"features": 1, "outputs": [
      {"brightness": 1, "id": 1, "modes": [{"id": "1", "name": "DP-2", "size": {"width": 1, "height": 1}}],
       "name": "DP-1", "pos": {"x": 0, "y": 0}, "sdr-brightness": 250, "hdr": false},
      {"sdr-brightness": 400, "clones": [], "modes": [{"id": "53", "name": "1920x1080@120"}], "hdr": true,
       "name": "HDMI-A-1", "size": {"height": 1080, "width": 1920}},
      {"id": 3, "name": "DP-2", "modes": []}],
     "screen": {"id": 0}})";
    int bad = 0;
    auto chk = [&](const char* c, float want) {
        float got = parse_kwin_sdr_brightness(j, c);
        std::printf("  %-9s %.0f (want %.0f) %s\n", c, got, want, got == want ? "ok" : "FAIL");
        bad += got != want;
    };
    chk("HDMI-A-1", 400);
    chk("DP-1", 250);
    chk("DP-2", 0);  // no key; a mode named "DP-2" nested inside DP-1 must not count as DP-1 being DP-2
    chk("HDMI-A-9", 0);
    {
        const char* j2 = R"({"outputs": [
          {"enabled": true, "name": "DP-1", "currentModeId": "1", "modes": [{"id": "1", "name": "HDMI-A-1", "refreshRate": 60, "size": {"height": 1440, "width": 2560}}]},
          {"currentModeId": "53", "enabled": false, "id": 3, "modes": [
             {"id": "53", "name": "1920x1080@120", "refreshRate": 120, "size": {"height": 1080, "width": 1920}},
             {"id": "59", "name": "1920x1080@120", "refreshRate": 119.88, "size": {"height": 1080, "width": 1920}},
             {"id": "57", "name": "1920x1080@240", "refreshRate": 240, "size": {"height": 1080, "width": 1920}},
             {"id": "54", "name": "3840x2160@60", "refreshRate": 59.94, "size": {"height": 2160, "width": 3840}}],
           "name": "HDMI-A-1", "pos": {"x": 6851, "y": 1372}}]})";
        auto o = swag::host::parse_kwin_output(j2, "HDMI-A-1");
        bool ok = o.found && !o.enabled && o.current_mode == "53" && o.modes.size() == 4 &&
                  swag::host::pick_kwin_mode(o, 1920, 1080, 120.0) == "53" &&
                  swag::host::pick_kwin_mode(o, 1920, 1080, 119.9) == "59" &&
                  swag::host::pick_kwin_mode(o, 1920, 1080, 239.0) == "57" &&
                  swag::host::pick_kwin_mode(o, 1280, 720, 60.0).empty();
        ok = ok && o.x == 6851 && o.y == 1372;
        auto d = swag::host::parse_kwin_output(j2, "DP-1");
        ok = ok && d.found && d.enabled && d.modes.size() == 1;
        std::printf("  output/mode parse %s (HDMI-A-1 enabled=%d cur=%s modes=%zu)\n", ok ? "ok" : "FAIL", o.enabled,
                    o.current_mode.c_str(), o.modes.size());
        bad += !ok;
    }
    const char* txt = "\x1b[01;32mOutput: \x1b[0;0m1 DP-2 uuid-a\n\tenabled\n\tHDR: \x1b[01;32menabled\x1b[0;0m\n"
                      "\x1b[01;32mOutput: \x1b[0;0m3 HDMI-A-1 uuid-b\n\tModes: 1:HDR: no\n\tHDR: disabled\n"
                      "\tWide Color Gamut: disabled\n";
    auto chk_hdr = [&](const char* c, int want) {
        int got = swag::host::parse_kwin_hdr_enabled(txt, c);
        std::printf("  HDR %-9s %d (want %d) %s\n", c, got, want, got == want ? "ok" : "FAIL");
        bad += got != want;
    };
    chk_hdr("DP-2", 1);
    chk_hdr("HDMI-A-1", 0);
    chk_hdr("DP-1", -1);
    return bad ? 1 : 0;
}
