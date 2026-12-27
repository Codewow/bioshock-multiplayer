// Server list core. See serverlist.h (game-agnostic: std only).
#include "serverlist.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace coop {
namespace serverlist {
namespace {
std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ParseInt(const std::string& s, long long lo, long long hi, long long& out) {
    if (s.empty() || s.size() > 20) return false;
    errno = 0;
    char* end = nullptr;
    const long long v = strtoll(s.c_str(), &end, 10);
    if (errno || !end || *end || v < lo || v > hi) return false;
    out = v;
    return true;
}

int IntOr(const KeyValues& kv, const char* key, int lo, int hi, int def) {
    const std::string* s = FindKey(kv, key);
    long long v = 0;
    if (!s || !ParseInt(*s, lo, hi, v)) return def;
    return static_cast<int>(v);
}

bool BoolOf(const KeyValues& kv, const char* key) {
    const std::string* s = FindKey(kv, key);
    return s && *s == "1";
}

bool ParseU64(const std::string& s, uint64_t& out) {
    if (s.empty() || s.size() > 20) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = strtoull(s.c_str(), &end, 10);
    if (errno || !end || *end) return false;
    out = v;
    return true;
}

// Individual account, public universe (same rule as steamnet::ParseSteamId).
bool IndividualSteamId(uint64_t v) { return (v >> 56) == 1 && ((v >> 52) & 0xF) == 1 && (v & 0xFFFFFFFFull) != 0; }

std::string CleanHex(const std::string& s, size_t max) {
    std::string r;
    for (char c : s)
        if (isxdigit(static_cast<unsigned char>(c)) && r.size() < max) r += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return r;
}

// SteamNetworkPingLocation string: "fra=21+2,ams=29+2/27+2,..." (letters, digits, = + , / . -).
std::string CleanPingLocation(const std::string& s) {
    std::string r;
    for (char c : s) {
        if (r.size() >= 1023) break;
        if (isalnum(static_cast<unsigned char>(c)) || strchr("=+,/.-_ ", c)) r += c;
    }
    return r;
}

std::string CleanAddress(const std::string& s) {
    if (s.empty() || s.size() > 64) return std::string();
    for (char c : s)
        if (!(isalnum(static_cast<unsigned char>(c)) || c == '.' || c == ':' || c == '-' || c == '[' || c == ']'))
            return std::string();
    return s;
}

int SourceRank(const std::string& s) {
    if (s == "lan") return 3;
    if (s == "steam") return 2;
    if (s == "master") return 1;
    return 0;
}

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

bool HasIpv4(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        if (!IsDigit(s[i]) || (i > 0 && (IsDigit(s[i - 1]) || s[i - 1] == '.'))) continue;
        size_t p = i;
        int groups = 0;
        while (groups < 4) {
            size_t d = 0;
            while (p < s.size() && IsDigit(s[p]) && d < 4) ++p, ++d;
            if (d == 0 || d > 3) break;
            ++groups;
            if (groups == 4) break;
            if (p >= s.size() || s[p] != '.') break;
            ++p;
        }
        if (groups == 4) return true;
    }
    return false;
}

bool HasIpv6(const std::string& s) {
    if (s.find("::") != std::string::npos) {
        // "::" between hex digits (or at an end next to one) - not the C++ scope operator in normal prose.
        for (size_t p = s.find("::"); p != std::string::npos; p = s.find("::", p + 1)) {
            const bool before = p > 0 && isxdigit(static_cast<unsigned char>(s[p - 1]));
            const bool after = p + 2 < s.size() && isxdigit(static_cast<unsigned char>(s[p + 2]));
            if (before || after) return true;
        }
    }
    // 4+ hex groups joined by single colons (fe80:1:2:3).
    int run = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t d = 0;
        while (i < s.size() && isxdigit(static_cast<unsigned char>(s[i])) && d < 5) ++i, ++d;
        if (d >= 1 && d <= 4 && i < s.size() && s[i] == ':') {
            ++run;
            ++i;
            if (run >= 3 && i < s.size() && isxdigit(static_cast<unsigned char>(s[i]))) return true;
        } else {
            run = 0;
            if (d == 0) ++i;
        }
    }
    return false;
}

// ---- JSON --------------------------------------------------------------------------------------------
struct Parser {
    const std::string& s;
    size_t p = 0;
    void Ws() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
    }
    static void Utf8(std::string& o, uint32_t cp) {
        if (cp < 0x80) o += static_cast<char>(cp);
        else if (cp < 0x800) o += static_cast<char>(0xC0 | (cp >> 6)), o += static_cast<char>(0x80 | (cp & 0x3F));
        else if (cp < 0x10000)
            o += static_cast<char>(0xE0 | (cp >> 12)), o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)),
                o += static_cast<char>(0x80 | (cp & 0x3F));
        else
            o += static_cast<char>(0xF0 | (cp >> 18)), o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)),
                o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)), o += static_cast<char>(0x80 | (cp & 0x3F));
    }
    bool Hex4(uint32_t& v) {
        if (p + 4 > s.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s[p++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool Str(std::string& o) {
        if (p >= s.size() || s[p] != '"') return false;
        ++p;
        while (p < s.size()) {
            const char c = s[p++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return false;
            if (c != '\\') {
                o += c;
                continue;
            }
            if (p >= s.size()) return false;
            const char e = s[p++];
            switch (e) {
                case '"': o += '"'; break;
                case '\\': o += '\\'; break;
                case '/': o += '/'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'n': o += '\n'; break;
                case 'r': o += '\r'; break;
                case 't': o += '\t'; break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!Hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00) {
                        uint32_t lo = 0;
                        if (p + 2 > s.size() || s[p] != '\\' || s[p + 1] != 'u') return false;
                        p += 2;
                        if (!Hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    Utf8(o, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool Value(Json& v, int depth) {
        if (depth > 16) return false;
        Ws();
        if (p >= s.size()) return false;
        const char c = s[p];
        if (c == '{') {
            ++p;
            v.type = Json::kObject;
            Ws();
            if (p < s.size() && s[p] == '}') return ++p, true;
            for (;;) {
                Ws();
                std::string k;
                if (!Str(k)) return false;
                Ws();
                if (p >= s.size() || s[p] != ':') return false;
                ++p;
                Json m;
                if (!Value(m, depth + 1)) return false;
                v.obj.emplace_back(std::move(k), std::move(m));
                Ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == '}') return ++p, true;
                return false;
            }
        }
        if (c == '[') {
            ++p;
            v.type = Json::kArray;
            Ws();
            if (p < s.size() && s[p] == ']') return ++p, true;
            for (;;) {
                Json m;
                if (!Value(m, depth + 1)) return false;
                v.arr.push_back(std::move(m));
                Ws();
                if (p < s.size() && s[p] == ',') { ++p; continue; }
                if (p < s.size() && s[p] == ']') return ++p, true;
                return false;
            }
        }
        if (c == '"') {
            v.type = Json::kString;
            return Str(v.str);
        }
        if (s.compare(p, 4, "true") == 0) return v.type = Json::kBool, v.b = true, p += 4, true;
        if (s.compare(p, 5, "false") == 0) return v.type = Json::kBool, v.b = false, p += 5, true;
        if (s.compare(p, 4, "null") == 0) return v.type = Json::kNull, p += 4, true;
        if (c == '-' || IsDigit(c)) {
            const size_t start = p;
            if (s[p] == '-') ++p;
            while (p < s.size() && (IsDigit(s[p]) || s[p] == '.' || s[p] == 'e' || s[p] == 'E' || s[p] == '+' || s[p] == '-')) ++p;
            const std::string num = s.substr(start, p - start);
            char* end = nullptr;
            v.type = Json::kNumber;
            v.num = strtod(num.c_str(), &end);
            return end && *end == 0;
        }
        return false;
    }
};

const char* JoinType(const Listing& l) { return l.transport == "steam" ? "steam" : "direct"; }

std::string Num(long long v) { return std::to_string(v); }

std::string ListingJsonFields(const Listing& l) {
    std::string o;
    o += "\"game\":" + JsonEscape(CleanText(l.game, 8));
    o += ",\"proto\":" + Num(l.proto);
    o += ",\"version\":" + JsonEscape(CleanText(l.version, kMaxVersionChars));
    o += ",\"name\":" + JsonEscape(CleanText(l.name, kMaxNameChars));
    o += ",\"mode\":" + JsonEscape(NormalizeMode(l.mode));
    o += ",\"map\":" + JsonEscape(CleanText(l.map, kMaxMapChars));
    o += ",\"players\":" + Num(std::clamp(l.players, 0, kMaxPlayersCap));
    o += ",\"max\":" + Num(std::clamp(l.maxPlayers, 0, kMaxPlayersCap));
    o += std::string(",\"pvp\":") + (l.pvp ? "true" : "false");
    o += std::string(",\"ff\":") + (l.friendlyFire ? "true" : "false");
    o += ",\"kills\":" + Num(std::clamp(l.killLimit, 0, 9999));
    o += ",\"time\":" + Num(std::clamp(l.timeLimitMin, 0, 9999));
    o += std::string(",\"password\":") + (l.password ? "true" : "false");
    o += ",\"instance\":" + JsonEscape(CleanHex(l.instance, 16));
    return o;
}

// Listing fields of a master list entry / register body (without join data).
void ListingFromJson(const Json& j, Listing& l) {
    l.game = CleanText(j.Str("game"), 8);
    l.proto = static_cast<int>(std::clamp(j.Num("proto"), 0.0, 65535.0));
    l.version = CleanText(j.Str("version"), kMaxVersionChars);
    l.name = CleanText(j.Str("name"), kMaxNameChars);
    l.mode = NormalizeMode(j.Str("mode"));
    l.map = CleanText(j.Str("map"), kMaxMapChars);
    l.players = static_cast<int>(std::clamp(j.Num("players"), 0.0, static_cast<double>(kMaxPlayersCap)));
    l.maxPlayers = static_cast<int>(std::clamp(j.Num("max"), 0.0, static_cast<double>(kMaxPlayersCap)));
    l.pvp = j.Bool("pvp");
    l.friendlyFire = j.Bool("ff");
    l.killLimit = static_cast<int>(std::clamp(j.Num("kills"), 0.0, 9999.0));
    l.timeLimitMin = static_cast<int>(std::clamp(j.Num("time"), 0.0, 9999.0));
    l.password = j.Bool("password");
    l.instance = CleanHex(j.Str("instance"), 16);
}
}  // namespace

const char* VisibilityName(Visibility v) {
    switch (v) {
        case Visibility::Friends: return "friends";
        case Visibility::Public: return "public";
        default: return "off";
    }
}

bool ParseVisibility(const std::string& s, Visibility& v) {
    const std::string l = Lower(CleanText(s, 16));
    if (l == "off" || l == "0" || l == "none") return v = Visibility::Off, true;
    if (l == "friends" || l == "friend" || l == "friendsonly") return v = Visibility::Friends, true;
    if (l == "public" || l == "1" || l == "on") return v = Visibility::Public, true;
    return false;
}

std::string CleanText(const std::string& s, size_t maxChars) {
    std::string r;
    bool space = false;
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F || c == ' ') {
            space = !r.empty();
            continue;
        }
        if (c == '"' || c == '\\') continue;
        if (space) r += ' ', space = false;
        r += static_cast<char>(c);
    }
    if (r.size() > maxChars) {
        size_t cut = maxChars;
        while (cut > 0 && (static_cast<unsigned char>(r[cut]) & 0xC0) == 0x80) --cut;  // UTF-8 boundary
        r.resize(cut);
        while (!r.empty() && r.back() == ' ') r.pop_back();
    }
    // A cut or bad input can leave a broken UTF-8 tail: drop an incomplete trailing sequence.
    size_t i = r.size();
    size_t back = 0;
    while (i > 0 && back < 4 && (static_cast<unsigned char>(r[i - 1]) & 0xC0) == 0x80) --i, ++back;
    if (i > 0) {
        const unsigned char lead = static_cast<unsigned char>(r[i - 1]);
        const size_t need = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
        if (lead >= 0x80 && need != back) r.resize(i - 1);
    } else if (back) {
        r.clear();
    }
    return r;
}

bool LooksPrivate(const std::string& s, const std::vector<std::string>& forbidden) {
    const std::string l = Lower(s);
    if (l.find('\\') != std::string::npos) return true;
    for (size_t i = 0; i + 2 < l.size(); ++i)
        if (isalpha(static_cast<unsigned char>(l[i])) && l[i + 1] == ':' && (l[i + 2] == '/' || l[i + 2] == '\\') &&
            (i == 0 || !isalnum(static_cast<unsigned char>(l[i - 1]))))
            return true;
    if (l.find("/users/") != std::string::npos || l.find("/home/") != std::string::npos ||
        l.find("onedrive") != std::string::npos || l.find("appdata") != std::string::npos)
        return true;
    const size_t at = l.find('@');
    if (at != std::string::npos && at > 0 && l.find('.', at) != std::string::npos) return true;
    if (HasIpv4(l) || HasIpv6(l)) return true;
    for (const auto& f : forbidden) {
        const std::string fl = Lower(f);
        if (fl.size() >= 3 && l.find(fl) != std::string::npos) return true;
    }
    return false;
}

std::string SafeServerName(const std::string& name, const std::vector<std::string>& forbidden,
                           const std::string& fallback) {
    const std::string c = CleanText(name, kMaxNameChars);
    if (c.empty() || LooksPrivate(name, forbidden) || LooksPrivate(c, forbidden)) return CleanText(fallback, kMaxNameChars);
    return c;
}

std::string NormalizeMode(const std::string& m) {
    const std::string l = Lower(m);
    if (l == "coop" || l == "co-op" || l == "story") return "coop";
    if (l == "ffa" || l == "dm" || l == "deathmatch") return "ffa";
    if (l == "tdm" || l == "team") return "tdm";
    if (l == "horde") return "horde";
    return std::string();
}

const char* ModeDisplay(const std::string& mode) {
    if (mode == "coop") return "Co-op";
    if (mode == "ffa") return "Free-for-all";
    if (mode == "tdm") return "Team DM";
    if (mode == "horde") return "Horde";
    return "?";
}

const std::vector<const char*>& ListingKeys() {
    static const std::vector<const char*> keys = {"bsmp", "pr", "v", "n", "mo", "mp", "pl", "mx", "pvp", "ff",
                                                  "kl", "tl", "pw", "tr", "sh", "po", "id", "ploc"};
    return keys;
}

KeyValues EncodeListing(const Listing& l) {
    KeyValues kv;
    kv.emplace_back("bsmp", CleanText(l.game, 8));
    kv.emplace_back("pr", Num(std::clamp(l.proto, 0, 65535)));
    kv.emplace_back("v", CleanText(l.version, kMaxVersionChars));
    kv.emplace_back("n", CleanText(l.name, kMaxNameChars));
    kv.emplace_back("mo", NormalizeMode(l.mode));
    kv.emplace_back("mp", CleanText(l.map, kMaxMapChars));
    kv.emplace_back("pl", Num(std::clamp(l.players, 0, kMaxPlayersCap)));
    kv.emplace_back("mx", Num(std::clamp(l.maxPlayers, 0, kMaxPlayersCap)));
    kv.emplace_back("pvp", l.pvp ? "1" : "0");
    kv.emplace_back("ff", l.friendlyFire ? "1" : "0");
    kv.emplace_back("kl", Num(std::clamp(l.killLimit, 0, 9999)));
    kv.emplace_back("tl", Num(std::clamp(l.timeLimitMin, 0, 9999)));
    kv.emplace_back("pw", l.password ? "1" : "0");
    const bool steam = l.transport == "steam";
    kv.emplace_back("tr", steam ? "steam" : "enet");
    if (steam) kv.emplace_back("sh", std::to_string(l.steamHost));
    else kv.emplace_back("po", Num(std::clamp(l.port, 0, 65535)));
    kv.emplace_back("id", CleanHex(l.instance, 16));
    const std::string ploc = CleanPingLocation(l.pingLocation);
    if (steam && !ploc.empty()) kv.emplace_back("ploc", ploc);
    return kv;
}

const std::string* FindKey(const KeyValues& kv, const char* key) {
    for (const auto& p : kv)
        if (p.first == key) return &p.second;
    return nullptr;
}

bool DecodeListing(const KeyValues& kv, const std::string& game, Listing& out) {
    Listing l;
    const std::string* g = FindKey(kv, "bsmp");
    if (!g || *g != game) return false;
    l.game = game;
    l.proto = IntOr(kv, "pr", 0, 65535, -1);
    if (l.proto < 0) return false;
    const std::string* s;
    if ((s = FindKey(kv, "v"))) l.version = CleanText(*s, kMaxVersionChars);
    if ((s = FindKey(kv, "n"))) l.name = CleanText(*s, kMaxNameChars);
    if ((s = FindKey(kv, "mo"))) l.mode = NormalizeMode(*s);
    if ((s = FindKey(kv, "mp"))) l.map = CleanText(*s, kMaxMapChars);
    l.players = IntOr(kv, "pl", 0, kMaxPlayersCap, 0);
    l.maxPlayers = IntOr(kv, "mx", 0, kMaxPlayersCap, 0);
    l.pvp = BoolOf(kv, "pvp");
    l.friendlyFire = BoolOf(kv, "ff");
    l.killLimit = IntOr(kv, "kl", 0, 9999, 0);
    l.timeLimitMin = IntOr(kv, "tl", 0, 9999, 0);
    l.password = BoolOf(kv, "pw");
    if ((s = FindKey(kv, "id"))) l.instance = CleanHex(*s, 16);
    const std::string* tr = FindKey(kv, "tr");
    if (!tr) return false;
    if (*tr == "steam") {
        l.transport = "steam";
        const std::string* sh = FindKey(kv, "sh");
        if (!sh || !ParseU64(*sh, l.steamHost) || !IndividualSteamId(l.steamHost)) return false;
        if ((s = FindKey(kv, "ploc"))) l.pingLocation = CleanPingLocation(*s);
    } else if (*tr == "enet") {
        l.transport = "enet";
        l.port = IntOr(kv, "po", 1, 65535, 0);
        if (!l.port) return false;
    } else {
        return false;
    }
    if (l.name.empty()) l.name = "BioShock game";
    out = l;
    return true;
}

std::string KvToText(const KeyValues& kv) {
    std::string o;
    for (const auto& p : kv) {
        if (p.first.empty() || p.first.find('=') != std::string::npos) continue;
        std::string v = p.second;
        v.erase(std::remove(v.begin(), v.end(), '\n'), v.end());
        v.erase(std::remove(v.begin(), v.end(), '\r'), v.end());
        o += p.first + "=" + v + "\n";
    }
    return o;
}

KeyValues KvFromText(const std::string& text) {
    KeyValues kv;
    size_t i = 0;
    while (i < text.size() && kv.size() < 64) {
        size_t e = text.find('\n', i);
        if (e == std::string::npos) e = text.size();
        const std::string line = text.substr(i, e - i);
        const size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0 && eq <= 16) kv.emplace_back(line.substr(0, eq), line.substr(eq + 1));
        i = e + 1;
    }
    return kv;
}

std::string LanQuery(const std::string& game, uint32_t nonce) {
    return "BSMP?1 " + CleanText(game, 8) + " " + std::to_string(nonce) + "\n";
}

bool ParseLanQuery(const char* data, size_t len, std::string& game, uint32_t& nonce) {
    if (!data || len < 8 || len > 64) return false;
    const std::string s(data, len);
    if (s.compare(0, 7, "BSMP?1 ") != 0) return false;
    const size_t sp = s.find(' ', 7);
    if (sp == std::string::npos) return false;
    game = CleanText(s.substr(7, sp - 7), 8);
    std::string n = s.substr(sp + 1);
    while (!n.empty() && (n.back() == '\n' || n.back() == '\r')) n.pop_back();
    long long v = 0;
    if (game.empty() || !ParseInt(n, 0, 0xFFFFFFFFll, v)) return false;
    nonce = static_cast<uint32_t>(v);
    return true;
}

std::string LanReply(uint32_t nonce, const Listing& l) {
    Listing c = l;
    c.pingLocation.clear();  // relay ping data is for Steam rows; LAN rows measure the reply time
    std::string o = "BSMP!1 " + std::to_string(nonce) + "\n" + KvToText(EncodeListing(c));
    if (o.size() > kLanMaxPacket) o.resize(kLanMaxPacket);
    return o;
}

bool ParseLanReply(const char* data, size_t len, const std::string& game, uint32_t& nonce, Listing& out) {
    if (!data || len < 8 || len > kLanMaxPacket) return false;
    const std::string s(data, len);
    if (s.compare(0, 7, "BSMP!1 ") != 0) return false;
    const size_t nl = s.find('\n');
    if (nl == std::string::npos) return false;
    long long v = 0;
    if (!ParseInt(s.substr(7, nl - 7), 0, 0xFFFFFFFFll, v)) return false;
    nonce = static_cast<uint32_t>(v);
    return DecodeListing(KvFromText(s.substr(nl + 1)), game, out);
}

bool PassesFilter(const ServerEntry& e, const Filter& f, int ourProto) {
    const Listing& l = e.info;
    if (!f.mode.empty() && l.mode != f.mode) return false;
    if (f.notFull && l.maxPlayers > 0 && l.players >= l.maxPlayers) return false;
    if (f.hasPlayers && l.players <= 0) return false;
    if (f.versionMatch && l.proto != ourProto) return false;
    if (f.hidePassword && l.password) return false;
    if (!f.search.empty()) {
        const std::string q = Lower(f.search);
        if (Lower(l.name).find(q) == std::string::npos && Lower(l.map).find(q) == std::string::npos) return false;
    }
    return true;
}

void SortEntries(std::vector<ServerEntry>& v, SortKey key, bool asc) {
    auto cmp = [key](const ServerEntry& a, const ServerEntry& b) -> int {
        auto s = [](const std::string& x, const std::string& y) { return x < y ? -1 : x > y ? 1 : 0; };
        switch (key) {
            case SortKey::Name: return s(Lower(a.info.name), Lower(b.info.name));
            case SortKey::Mode: return s(a.info.mode, b.info.mode);
            case SortKey::Map: return s(Lower(a.info.map), Lower(b.info.map));
            case SortKey::Players: return a.info.players - b.info.players;
            case SortKey::Version: return a.info.proto != b.info.proto ? a.info.proto - b.info.proto : s(a.info.version, b.info.version);
            case SortKey::Source: return s(a.source, b.source);
            case SortKey::Ping: return 0;  // handled below
        }
        return 0;
    };
    std::stable_sort(v.begin(), v.end(), [&](const ServerEntry& a, const ServerEntry& b) {
        if (key == SortKey::Ping) {
            // Unknown ping always last.
            if ((a.pingMs < 0) != (b.pingMs < 0)) return a.pingMs >= 0;
            if (a.pingMs < 0) return false;
            return asc ? a.pingMs < b.pingMs : a.pingMs > b.pingMs;
        }
        const int c = cmp(a, b);
        return asc ? c < 0 : c > 0;
    });
}

std::string CompactSummary(const ServerEntry& e, int ourProto, size_t maxChars) {
    const Listing& l = e.info;
    std::string tail = ", " + std::to_string(l.players);
    if (l.maxPlayers > 0) tail += "/" + std::to_string(l.maxPlayers);
    tail += e.pingMs >= 0 ? ", " + std::to_string(e.pingMs) + " ms" : std::string(", ? ms");
    if (l.password) tail += ", password";
    if (l.proto != ourProto) tail += ", other version";
    const std::string mode = ModeDisplay(l.mode);
    std::string map = l.map;
    const size_t fixed = mode.size() + 2 + tail.size();
    if (fixed + map.size() > maxChars) {
        const size_t room = maxChars > fixed + 3 ? maxChars - fixed : 3;
        if (map.size() > room) map = map.substr(0, room);
    }
    std::string s = mode + ", " + map + tail;
    if (s.size() > maxChars) s.resize(maxChars);
    return s;
}

int PageCount(size_t n, size_t perPage) {
    if (perPage == 0) return 1;
    return n == 0 ? 1 : static_cast<int>((n + perPage - 1) / perPage);
}

int ClampPage(int page, size_t n, size_t perPage) {
    const int pages = PageCount(n, perPage);
    return page < 0 ? 0 : page >= pages ? pages - 1 : page;
}

std::string EntryKey(const ServerEntry& e) {
    if (e.info.transport == "steam" && e.info.steamHost) return "steam:" + std::to_string(e.info.steamHost);
    if (!e.info.instance.empty()) return "inst:" + e.info.instance;
    return e.source + ":" + e.address + ":" + std::to_string(e.info.port);
}

void MergeEntries(std::vector<ServerEntry>& into, const std::vector<ServerEntry>& add) {
    for (ServerEntry e : add) {
        if (e.key.empty()) e.key = EntryKey(e);
        auto it = std::find_if(into.begin(), into.end(), [&](const ServerEntry& x) {
            // A Steam host is keyed by its SteamID; a direct host by its instance id (seen over loopback, LAN and master).
            return x.key == e.key || (!x.info.instance.empty() && x.info.instance == e.info.instance &&
                                      x.info.transport == "enet" && e.info.transport == "enet");
        });
        if (e.via.empty()) e.via = e.source;
        if (it == into.end()) {
            into.push_back(e);
            continue;
        }
        std::string via = it->via.empty() ? it->source : it->via;
        size_t pos = 0;  // add each new source once
        while (pos <= e.via.size()) {
            size_t end = e.via.find('+', pos);
            if (end == std::string::npos) end = e.via.size();
            const std::string one = e.via.substr(pos, end - pos);
            if (!one.empty() && ("+" + via + "+").find("+" + one + "+") == std::string::npos) via += "+" + one;
            pos = end + 1;
        }
        int ping = it->pingMs;
        if (e.pingMs >= 0 && (ping < 0 || e.pingMs < ping)) ping = e.pingMs;
        const bool friendsOnly = it->friendsOnly && e.friendsOnly;
        if (SourceRank(e.source) > SourceRank(it->source)) {
            const std::string key = it->key;
            *it = e;
            it->key = key;
        }
        it->pingMs = ping;
        it->friendsOnly = friendsOnly;
        it->via = via;
    }
}

const Json* Json::Get(const char* key) const {
    if (type != kObject) return nullptr;
    for (const auto& p : obj)
        if (p.first == key) return &p.second;
    return nullptr;
}
std::string Json::Str(const char* key, const std::string& def) const {
    const Json* j = Get(key);
    return j && j->type == kString ? j->str : def;
}
double Json::Num(const char* key, double def) const {
    const Json* j = Get(key);
    return j && j->type == kNumber ? j->num : def;
}
bool Json::Bool(const char* key, bool def) const {
    const Json* j = Get(key);
    return j && j->type == Json::kBool ? j->b : def;
}

bool ParseJson(const std::string& text, Json& out) {
    if (text.size() > (1u << 20)) return false;
    Parser p{text};
    Json v;
    if (!p.Value(v, 0)) return false;
    p.Ws();
    if (p.p != text.size()) return false;
    out = std::move(v);
    return true;
}

std::string JsonEscape(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", c);
                    o += b;
                } else {
                    o += static_cast<char>(c);
                }
        }
    }
    return o + "\"";
}

bool MasterUrlValid(const std::string& url) {
    if (url.size() < 9 || url.size() > 256 || url.compare(0, 8, "https://") != 0) return false;
    const std::string rest = url.substr(8);
    if (rest.empty() || rest[0] == '/' || rest[0] == ':') return false;
    for (char c : url)
        if (static_cast<unsigned char>(c) <= 0x20 || c == '"' || c == '\\' || c == '<' || c == '>' || c == '@') return false;
    return true;
}

std::string MasterRegisterBody(const Listing& l, const std::string& region) {
    std::string o = "{" + ListingJsonFields(l);
    o += ",\"region\":" + JsonEscape(CleanText(region, 16));
    if (l.transport == "steam")
        o += ",\"join\":{\"type\":\"steam\",\"steamid\":\"" + std::to_string(l.steamHost) + "\"}";
    else
        o += ",\"join\":{\"type\":\"direct\",\"port\":" + Num(std::clamp(l.port, 0, 65535)) + "}";
    return o + "}";
}

std::string MasterHeartbeatBody(const std::string& id, const std::string& token, const Listing& l) {
    return "{\"id\":" + JsonEscape(CleanText(id, 64)) + ",\"token\":" + JsonEscape(CleanText(token, 128)) + "," +
           ListingJsonFields(l) + "}";
}

std::string MasterUnregisterBody(const std::string& id, const std::string& token) {
    return "{\"id\":" + JsonEscape(CleanText(id, 64)) + ",\"token\":" + JsonEscape(CleanText(token, 128)) + "}";
}

std::string MasterListPath(const std::string& game, int proto) {
    std::string g;
    for (char c : game)
        if (isalnum(static_cast<unsigned char>(c))) g += c;
    return "/v1/list?game=" + g + "&proto=" + std::to_string(proto);
}

bool ParseMasterRegister(const std::string& body, MasterRegistration& out) {
    Json j;
    if (!ParseJson(body, j) || j.type != Json::kObject) return false;
    MasterRegistration r;
    r.id = CleanText(j.Str("id"), 64);
    r.token = CleanText(j.Str("token"), 128);
    r.heartbeatSec = static_cast<int>(std::clamp(j.Num("heartbeat", 30), 15.0, 300.0));
    if (r.id.empty() || r.token.empty()) return false;
    out = r;
    return true;
}

bool ParseMasterList(const std::string& body, const std::string& game, std::vector<ServerEntry>& out) {
    Json j;
    if (!ParseJson(body, j) || j.type != Json::kObject) return false;
    const Json* arr = j.Get("servers");
    if (!arr || arr->type != Json::kArray) return false;
    out.clear();
    for (const Json& s : arr->arr) {
        if (s.type != Json::kObject || out.size() >= 500) continue;
        ServerEntry e;
        ListingFromJson(s, e.info);
        if (e.info.game != game) continue;
        const Json* join = s.Get("join");
        if (!join || join->type != Json::kObject) continue;
        const std::string type = join->Str("type");
        if (type == "steam") {
            e.info.transport = "steam";
            if (!ParseU64(join->Str("steamid"), e.info.steamHost) || !IndividualSteamId(e.info.steamHost)) continue;
        } else if (type == "direct") {
            e.info.transport = "enet";
            e.address = CleanAddress(join->Str("address"));
            const double port = join->Num("port", 0);
            if (e.address.empty() || port < 1 || port > 65535) continue;
            e.info.port = static_cast<int>(port);
        } else {
            continue;
        }
        if (e.info.name.empty()) e.info.name = "BioShock game";
        e.source = "master";
        e.region = CleanText(s.Str("region"), 16);
        const double ping = s.Num("ping", -1);
        e.pingMs = ping >= 0 && ping < 10000 ? static_cast<int>(ping) : -1;
        e.key = EntryKey(e);
        out.push_back(e);
    }
    return true;
}
}  // namespace serverlist
}  // namespace coop

namespace coop {
namespace serverlist {
bool LanSourceAllowed(uint32_t ip, const std::vector<std::pair<uint32_t, uint32_t>>& links) {
    for (auto& [net, mask] : links)
        if (mask && (ip & mask) == (net & mask)) return true;
    const auto in = [ip](uint32_t net, int bits) { return (ip >> (32 - bits)) == (net >> (32 - bits)); };
    return in(0x7F000000u, 8) || in(0x0A000000u, 8) || in(0xAC100000u, 12) || in(0xC0A80000u, 16) ||
           in(0xA9FE0000u, 16) || in(0x64400000u, 10);
}

bool LanReplyLimiter::Allow(uint32_t ip, uint32_t nowMs) {
    Slot* use = nullptr;
    Slot* oldest = &slots[0];
    for (auto& s : slots) {
        if (s.n && s.ip == ip) {
            use = &s;
            break;
        }
        if (nowMs - s.windowStart > nowMs - oldest->windowStart) oldest = &s;
    }
    if (!use) {
        use = oldest;
        *use = Slot{ip, nowMs, 0};
    }
    if (nowMs - use->windowStart >= 1000) {
        use->windowStart = nowMs;
        use->n = 0;
    }
    return ++use->n <= kLanRepliesPerSource;
}
}  // namespace serverlist
}  // namespace coop
