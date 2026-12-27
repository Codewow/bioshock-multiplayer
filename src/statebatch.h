#pragma once
// Host -> client player-state batches (protocol 3, 2026-12-27; up to 16 players).
//
// Before: the host relayed every client's 96-byte StateMsg to every other client, 20 times a second: with 16
// players each guest got 15 x 20 = 300 messages/s (~31 KB/s with ENet overhead) and the host sent 4500/s.
// Now the host sends each guest one batch per tick with every other player in it (28 bytes each; the name and the
// map ride along only when they change and every 2 s), far players at half rate and players on another map at
// 4 Hz. Batches go out every 25 ms with the samples that arrived since, so the relay adds ~12 ms on average. Pure code (no engine, no network): unit-tested in tests/coop_tests.cpp.
//
// Wire: [type 7][count]{entry}*count
//   entry: [id][bits: 1 = info][x f32][y f32][z f32][pitch u16][yaw u16][roll u16][physics][vx i16][vy i16][vz i16]
//          [flags] (28 bytes) + if info: [nameLen][name][mapLen][map] (name <= 23, map <= 31 bytes)
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace coop {
constexpr uint8_t kStateBatchType = 7;
constexpr size_t kStateEntryBytes = 28;
constexpr size_t kStateBatchMaxBytes = 1150;  // under one ENet MTU (1392): an unreliable batch is never fragmented
constexpr size_t kStateNameMax = 23, kStateMapMax = 31;

struct CompactState {
    uint8_t id = 0;
    float x = 0, y = 0, z = 0;
    uint16_t pitch = 0, yaw = 0, roll = 0;
    uint8_t physics = 0;
    int16_t vx = 0, vy = 0, vz = 0;
    uint8_t flags = 0;
    bool hasInfo = false;
    std::string name, map;  // only with hasInfo
};

// Velocity (uu/s) to the wire: rounded, clamped to int16.
int16_t PackVelocity(float v);

// Bytes this entry takes on the wire.
size_t StateEntrySize(const CompactState& e);
// Appends entries from `in` (starting at *next) to a new batch in `out` until the next one would pass maxBytes.
// Advances *next past the ones written. Returns false if not even one fits (then nothing is written).
bool EncodeStateBatch(const std::vector<CompactState>& in, size_t* next, std::vector<uint8_t>& out,
                      size_t maxBytes = kStateBatchMaxBytes);
// Strict: false on any short, overlong or inconsistent batch (then `out` is left empty).
bool DecodeStateBatch(const uint8_t* data, size_t len, std::vector<CompactState>& out);

// Host relay rate. The host builds batches every kStateBatchTickMs and puts a player in a guest's batch when it has a
// newer sample than the one last sent to that guest and at least StateMinIntervalMs passed: same map and within
// kStateFarDist (uu) of the guest: 20 Hz (45 ms); same map, farther: 10 Hz; another map: 4 Hz.
constexpr uint32_t kStateBatchTickMs = 25;
constexpr float kStateFarDist = 6000.f;
uint32_t StateMinIntervalMs(bool sameMap, float dist2);
// Name/map info: when it changed (the next kInfoRepeat sends carry it, in case one is lost) and every 2 s.
constexpr int kInfoRepeat = 3;
constexpr uint32_t kInfoRefreshMs = 2000;
}  // namespace coop
