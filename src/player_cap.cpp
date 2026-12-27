#include "player_cap.h"

#include <cmath>

namespace coop {
namespace {
int ClampOr(int v, int lo, int hi, int def) { return v <= 0 ? def : v < lo ? lo : v > hi ? hi : v; }
}  // namespace

PlayerLimits MakePlayerLimits(int coop, int pvp, int horde) {
    PlayerLimits l;
    l.coop = ClampOr(coop, 2, kMaxCoopPlayers, kDefaultCoopPlayers);
    l.pvp = ClampOr(pvp, 2, kMaxPvpPlayers, kDefaultPvpPlayers);
    l.horde = ClampOr(horde, 2, kMaxHordePlayers, kDefaultHordePlayers);
    return l;
}

int PlayerLimitFor(SessionKind k, const PlayerLimits& l) {
    switch (k) {
        case SessionKind::Ffa:
        case SessionKind::Tdm: return l.pvp;
        case SessionKind::Horde: return l.horde;
        default: return l.coop;
    }
}

int BotsAllowed(int wanted, int humans, int limit) {
    if (wanted <= 0) return 0;
    const int room = limit - (humans < 0 ? 0 : humans);
    if (room <= 0) return 0;
    return wanted < room ? wanted : room;
}

BoardLayout ScoreboardLayout(int rows, int maxRowsPerColumn) {
    BoardLayout b;
    if (maxRowsPerColumn < 1) maxRowsPerColumn = 1;
    if (rows <= 0) return b;
    b.columns = (rows + maxRowsPerColumn - 1) / maxRowsPerColumn;
    b.rowsPerColumn = (rows + b.columns - 1) / b.columns;  // balanced: 11 rows -> 6 + 5, not 10 + 1
    return b;
}

std::string OrdinalText(int place) {
    if (place < 1) return "-";
    const int t = place % 100;
    const char* suf = (t >= 11 && t <= 13) ? "th" : place % 10 == 1 ? "st" : place % 10 == 2 ? "nd" : place % 10 == 3 ? "rd" : "th";
    return std::to_string(place) + suf;
}

void SpawnRingOffset(int k, float* dx, float* dy) {
    *dx = *dy = 0.f;
    if (k <= 0) return;
    int ring = 1, first = 1;
    while (k >= first + 6 * ring) first += 6 * ring++;
    const int slots = 6 * ring, slot = k - first;
    const float ang = 6.2831853f * static_cast<float>(slot) / static_cast<float>(slots) + 0.5f * static_cast<float>(ring - 1);
    *dx = cosf(ang) * 100.f * static_cast<float>(ring);
    *dy = sinf(ang) * 100.f * static_cast<float>(ring);
}
}  // namespace coop
