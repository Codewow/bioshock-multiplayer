#include "guestkit.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace coop {
namespace {
const char* const kCampaignOrder[] = {"0-Lighthouse", "1-Welcome", "1-Medical",    "2-Fisheries", "2-SubBay",
                                      "3-Arcadia",    "3-Market",  "4-Recreation", "5-Hephaestus", "5-Ryan",
                                      "6-Resi",       "6-Slums",   "7-Science",    "7-Gauntlet",  "7-BossFight"};
// Plasmids the story's level scripts hand out or need (story-sync logs: the scripts that react to them on the story
// path). 1-Welcome GotElectricBolt (the overdose), 1-Medical GotIncinerate (the ice) and GotTelekinesis (the
// TunnelCollapse debris, DebrisBlockage_GotTelekinesisTV). Every other plasmid and every tonic is bought or found
// (Gatherer's Garden, hidden pickups, Event_PlasmidFound_* hints): the picker's.
struct KitEntry {
    const char* plasmid;
    const char* map;
    const char* pickup;  // Label of the level's story pickup (live 1-Medical: IncineratePickup, TKPlasmid), or null
};
const KitEntry kKit[] = {{"ElectricBolt", "1-Welcome", nullptr},
                         {"Incineration", "1-Medical", "IncineratePickup"},
                         {"Telekinesis", "1-Medical", "TKPlasmid"}};

int MapIndex(const std::string& map) {
    for (int i = 0; i < static_cast<int>(sizeof(kCampaignOrder) / sizeof(kCampaignOrder[0])); ++i)
        if (_stricmp(kCampaignOrder[i], map.c_str()) == 0) return i;
    return -1;
}
std::string Base(const std::string& name) { return name.substr(0, name.rfind('#')); }
// ElectricBolt, ElectricBoltTwo, ElectricBoltThree: one family.
bool SameFamily(const std::string& name, const char* family) {
    const std::string b = Base(name);
    const size_t n = strlen(family);
    if (b.size() < n || _strnicmp(b.c_str(), family, n) != 0) return false;
    const std::string rest = b.substr(n);
    return rest.empty() || rest == "Two" || rest == "Three";
}

struct Rec {
    char kind;
    std::string rest;
    std::vector<std::string> tok;
};
std::vector<Rec> Parse(const std::string& text) {
    std::vector<Rec> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(at, e - at);
        at = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() < 3 || line[1] != ' ') continue;
        Rec r{line[0], line.substr(2), {}};
        std::string cur;
        for (char ch : r.rest) {
            if (ch == ' ') {
                if (!cur.empty()) r.tok.push_back(cur);
                cur.clear();
            } else {
                cur += ch;
            }
        }
        if (!cur.empty()) r.tok.push_back(cur);
        out.push_back(r);
    }
    return out;
}
const Rec* First(const std::vector<Rec>& v, char k) {
    for (auto& r : v)
        if (r.kind == k) return &r;
    return nullptr;
}
}  // namespace

bool GuestItemLooksConsumable(const std::string& cls) {
    // Loot classes seen in the tests (loot: scaled ...): hypos, bandages, food, drinks, cigarettes, auto-hacks, U-Invent
    // parts. The Lazarus Vector parts (3-Arcadia quest) are story items the level script gives everyone: kit.
    static const char* const kParts[] = {"hypo",   "bandage", "twinkie", "powerbar", "coffee", "cigarette", "chips",
                                         "autohack", "whiskey", "beer",   "wine",     "booze",  "scotch",    "vodka",
                                         "food",   "medkit",  "firstaid", "credits"};
    static const char* const kQuestParts[] = {"enzymesample", "distilledwater", "chlorophyllsolution"};
    std::string l = cls;
    for (auto& c : l) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (l == "gin") return true;
    for (const char* p : kParts)
        if (l.find(p) != std::string::npos) return true;
    if (l.size() > 9 && l.compare(l.size() - 9, 9, "component") == 0) {
        for (const char* q : kQuestParts)
            if (l.find(q) != std::string::npos) return false;
        return true;
    }
    return false;
}

std::vector<std::pair<std::string, std::string>> StoryKitPickups(const std::string& map) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const KitEntry& k : kKit)
        if (k.pickup && _stricmp(k.map, map.c_str()) == 0) out.push_back({k.plasmid, k.pickup});
    return out;
}

bool IsStoryKitPlasmid(const std::string& cls) {
    for (const KitEntry& k : kKit)
        if (SameFamily(cls, k.plasmid)) return true;
    return false;
}

std::vector<std::string> StoryKitPlasmids(const std::string& map, const std::vector<std::string>& hostAvailable) {
    std::vector<std::string> out;
    const int here = MapIndex(map);
    for (const KitEntry& k : kKit) {
        const int at = MapIndex(k.map);
        bool hostHas = false;
        for (auto& n : hostAvailable)
            if (SameFamily(n, k.plasmid)) hostHas = true;
        // an earlier level's grant always; this level's (or an unknown map's) once the host has passed it
        if ((here >= 0 && at < here) || ((here < 0 || at == here) && hostHas)) out.push_back(k.plasmid);
    }
    return out;
}

std::string ComposeGuestState(const std::string& hostText, const std::string& ownText, const std::string& map,
                              const std::function<bool(const std::string&)>& itemIsOwn, std::string& report) {
    const std::vector<Rec> host = Parse(hostText), own = Parse(ownText);
    const bool haveOwn = !own.empty();
    std::vector<std::string> hostAvail;
    for (auto& r : host)
        if (r.kind == 'A') hostAvail.push_back(r.rest);
    const std::vector<std::string> kit = StoryKitPlasmids(map, hostAvail);
    std::map<std::string, const Rec*> ownWeapons;
    for (auto& r : own)
        if (r.kind == 'W' && r.tok.size() == 6) ownWeapons[r.tok[0]] = &r;

    std::string o;
    int weapons = 0, kitItems = 0, ownItems = 0;
    // Weapons and the held one: the host's (story pickups), upgrades only from this guest's own weapon of that class.
    for (auto& r : host) {
        if (r.kind != 'W' || r.tok.size() != 6) continue;
        auto ow = ownWeapons.find(r.tok[0]);
        const std::string pts = ow != ownWeapons.end() ? ow->second->tok[2] : "0";
        const std::string st = ow != ownWeapons.end() ? ow->second->tok[4] : "-";
        const std::string at = ow != ownWeapons.end() ? ow->second->tok[5] : "-";
        o += "W " + r.tok[0] + " " + r.tok[1] + " " + pts + " " + r.tok[3] + " " + st + " " + at + "\n";
        ++weapons;
    }
    if (const Rec* h = First(host, 'H')) o += "H " + h->rest + "\n";
    // Items: ammo and story / quest items from the host; consumables are own progress.
    for (auto& r : host)
        if (r.kind == 'I' && r.tok.size() == 2 && !itemIsOwn(r.tok[0])) o += "I " + r.rest + "\n", ++kitItems;
    for (auto& r : own)
        if (r.kind == 'I' && r.tok.size() == 2 && itemIsOwn(r.tok[0])) o += "I " + r.rest + "\n", ++ownItems;
    // Plasmids and tonics: own ones plus the story kit.
    std::set<std::string> availBase;
    std::string avail;
    for (auto& r : own)
        if (r.kind == 'A' && availBase.insert(Base(r.rest)).second) avail += "A " + r.rest + "\n";
    std::vector<std::string> added;
    for (auto& k : kit) {
        bool have = false;
        for (auto& b : availBase)
            if (SameFamily(b, k.c_str())) have = true;
        if (!have) availBase.insert(k), avail += "A " + k + "#0\n", added.push_back(k);
    }
    o += avail;
    // Tracks: own (slots and what is equipped); none saved: the host's slot counts, the kit on track 1, no tonics.
    std::vector<std::vector<std::string>> tracks(5);
    std::vector<int> unlocked(5, 0);
    bool anyTrack = false;
    for (auto& r : haveOwn ? own : host) {
        if (r.kind != 'T' || r.tok.size() != 8) continue;
        const int ti = atoi(r.tok[0].c_str());
        if (ti < 1 || ti > 4) continue;
        anyTrack = true;
        unlocked[ti] = atoi(r.tok[1].c_str());
        tracks[ti].assign(r.tok.begin() + 2, r.tok.end());
        if (!haveOwn)
            for (auto& s : tracks[ti]) s = "None#0";
    }
    int equippedKit = 0;
    if (anyTrack) {
        // every kit plasmid on track 1 if not there yet, in a free unlocked slot
        for (auto& k : kit) {
            bool on = false;
            for (auto& s : tracks[1])
                if (SameFamily(s, k.c_str())) on = true;
            if (on) continue;
            for (int i = 0; i < 6 && i < (unlocked[1] < 1 ? 1 : unlocked[1]); ++i)
                if (Base(tracks[1][i]) == "None") {
                    tracks[1][i] = k + "#0";
                    ++equippedKit;
                    break;
                }
        }
        for (int ti = 1; ti <= 4; ++ti) {
            if (tracks[ti].size() != 6) continue;
            o += "T " + std::to_string(ti) + " " + std::to_string(unlocked[ti]);
            for (auto& s : tracks[ti]) o += " " + s;
            o += "\n";
        }
    }
    const Rec* f = haveOwn ? First(own, 'F') : nullptr;
    if (!f) f = First(host, 'F');
    if (f) o += "F " + f->rest + "\n";
    if (const Rec* e = First(host, 'E')) o += "E " + e->rest + "\n";
    const Rec* c = haveOwn ? First(own, 'C') : nullptr;
    const Rec* d = haveOwn ? First(own, 'D') : nullptr;
    o += "C " + (c ? c->rest : std::string("0")) + "\n";
    o += "D " + (d ? d->rest : std::string("0")) + "\n";
    if (const Rec* p = First(host, 'P')) o += "P " + p->rest + "\n";

    std::string kitNames;
    for (auto& k : kit) kitNames += (kitNames.empty() ? "" : ",") + k;
    report = std::string(haveOwn ? "own progress + story kit" : "story kit only (no own progress saved)") + ": " +
             std::to_string(weapons) + " weapons, " + std::to_string(kitItems) + " kit items, " + std::to_string(ownItems) +
             " own items, story plasmids [" + (kitNames.empty() ? "none" : kitNames) + "] (" + std::to_string(added.size()) +
             " added, " + std::to_string(equippedKit) + " equipped), money " + (c ? c->rest : "0") + ", ADAM " + (d ? d->rest : "0");
    return o;
}
}  // namespace coop
