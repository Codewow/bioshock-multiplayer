#pragma once
// M9: host-authoritative enemies ("enemy replication"). The host runs the real AI and streams every
// relevant enemy (position, rotation, velocity, health, full-body/weapon animation clips, fire
// events, deaths); clients drive frozen "replicas" of those enemies and suppress their own.
// Messages 112-127. Design notes: header of rep.cpp.
#include <string>

namespace coop {
// Registers the message handlers and the per-frame callback. Call once from StartSession.
void StartReplication();
// "!rep ..." debug commands (the line without the leading '!'). False if not a rep command.
bool RepCommand(const char* line);

// Game thread. True while replication is in force on this machine: the host is streaming enemies to
// at least one client in its map, or this client is receiving the host's stream for its map.
// While true, enemy damage is host-authoritative (ai.cpp) whatever the ai authority setting is, and
// difficulty scaling must not be applied locally on a client (it arrives through host health).
bool EnemyReplicationActive();
// Game thread. True if `actor` is a client-side replica of a host enemy (or a suppressed local enemy).
bool IsEnemyReplica(const void* actor);
// Game thread. True if `actor` is a suppressed local enemy on this client (frozen or hidden: the host has no such
// enemy, or a replica stands in for it). Shift 20: hits on it are not sent to the host.
bool RepIsSuppressed(const void* actor);
// Game thread. Enemies the host streams / replicas this client drives (perf counts).
void RepPerfCounts(unsigned& hostTracked, unsigned& replicas);
// Path to put on the wire for an enemy: the host's object path for a replica (its local path can
// differ when the replica was spawned here), else ObjectPath(obj).
std::string RepWirePath(const void* obj);
// The replica that stands for the host object `hostPath`, or nullptr (then resolve the path locally).
void* RepFindByHostPath(const std::string& hostPath);
// Called by ai.cpp around every AShockPawn::TakeDamage: a frozen replica gets its normal physics and
// AI LOD back for the duration of the hit (so a lethal hit dies/ragdolls like a normal enemy) and is
// frozen again afterwards if it is still alive.
// 2026-12-26: a replica the local player interacts with in a scripted two-actor sequence (a Little Sister's rescue or
// harvest) must run her own AI for it: thawed and no longer driven by the host. Returns false if not a replica.
bool RepReleaseForLocalSequence(void* actor, const char* why);
bool RepRetakeAfterLocalSequence(void* actor, const char* why);
void RepBeforeDamage(void* victim);
void RepAfterDamage(void* victim);
}  // namespace coop
