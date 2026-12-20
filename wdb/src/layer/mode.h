// Operating mode, chosen per instance at vkCreateInstance from WDB_MODE.
#pragma once

#include <cctype>
#include <optional>
#include <string>

namespace wdb {

// Off (WDB_MODE=off, meat3's OFF switch): the layer is loaded but passes everything through as if absent (entry.cpp
// init_once: one INFO line, no device B, no threads, no HUD). Appended last: the other values keep their numbers.
enum class Mode { Recon, Mirror, Afr, Off };

// "" and "recon" -> Recon (the default), "mirror", "afr", "off" (case-insensitive); anything else -> nullopt.
inline std::optional<Mode> parse_mode(const std::string& s) {
    std::string t;
    for (char c : s) t += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (t.empty() || t == "recon") return Mode::Recon;
    if (t == "mirror") return Mode::Mirror;
    if (t == "afr") return Mode::Afr;
    if (t == "off") return Mode::Off;
    return std::nullopt;
}

inline const char* to_string(Mode m) {
    switch (m) {
        case Mode::Recon: return "recon";
        case Mode::Mirror: return "mirror";
        case Mode::Afr: return "afr";
        case Mode::Off: return "off";
    }
    return "?";
}

}  // namespace wdb
