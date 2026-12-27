#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace coop {
struct FVector { float X, Y, Z; };
struct FRotator { int32_t Pitch, Yaw, Roll; };  // 65536 units = 360 degrees

// Snapshot of the local player, read on the game thread.
struct LocalPlayer {
    bool valid = false;
    void* controller = nullptr;
    void* pawn = nullptr;
    void* cheatManager = nullptr;
    FVector location{};
    FRotator rotation{};  // pawn rotation
    uint8_t physics = 0;
};

// Where the local camera is, for projecting world positions onto the screen.
struct CameraView {
    bool valid = false;
    FVector location{};
    FRotator rotation{};
    float fovDegrees = 90.f;  // horizontal
};

// Starts a background thread that waits for the engine to come up, then installs the
// per-frame hook (UGameEngine::Tick vtable slot). All engine access happens inside that hook.
void StartEngineBootstrap();

// Called once per engine tick on the game thread (after the engine is up).
using FrameCallback = void (*)(float dt);
void AddFrameCallback(FrameCallback cb);
// Level-change gate (2026-12-25, guest crash exe+0x6ee204 0.24 s into its snapshot ServerTravel): from any map change
// (ServerTravel seen in LevelInfo.NextURL on any copy, UGameEngine::LoadGame: sync saves, death reloads, menu loads;
// the mod's own console open/travel) until the new level has had a local pawn for 1 s (at most 45 s), the mod's
// per-frame sync (replicas, grenade mirrors, TK props, combat, remote bodies, AI, world, autopilot) stands still and
// their messages are dropped. Hooks added with AddLevelChangeHook run once when a change begins (drop pointers).
void BeginLevelChange(const char* why);
void EndLevelChange(const char* why);  // the change did not happen (a refused or failed load)
void AddLevelChangeHook(void (*fn)());
bool TravelFrozen();
inline void BeginTravelFreeze(const char* why) { BeginLevelChange(why); }

// Lines in coop_cmd.txt starting with '!' go to this handler instead of the console.
using CommandHandler = void (*)(const char* line);
void SetCommandHandler(CommandHandler h);

// --- Game thread only ---------------------------------------------------------------------------
bool ExecConsole(const wchar_t* cmd);
LocalPlayer ReadLocalPlayer();
CameraView ReadCamera();
// Sets the local controller's view rotation (what the camera looks along).
bool SetViewRotation(const FRotator& r);
// Sets the view and keeps every other SetViewRotation caller (autopilot, autocombat, story) off it for ms real
// milliseconds: an injected click acts on its button-up, which must find the crosshair still on its target.
bool SetViewRotationLocked(const FRotator& r, unsigned ms);
// The local pawn's level object (Actor.XLevel, +0xFC); 0 without a pawn.
uintptr_t LocalLevelObject();
std::string DumpProps(const void* obj, const char* parts);
std::string DumpAllProps(const void* obj, int maxDepth);
// AActor::FastTrace(End, Start) called directly (exe+0x55a8b0, thiscall, the C++ helper behind execFastTrace:
// XLevel->SingleLineCheck with world flags 0x80286; true when no world geometry is in between). Calling the script
// natives Trace / FastTrace / LineOfSightTo through ProcessEvent never runs them in this build (no result is ever
// written: "hit none" at the distance to the origin, FastTrace always 0). 1 clear, 0 blocked, -1 unavailable.
int NativeFastTrace(void* actor, const float end[3], const float start[3]);
// XLevel->SingleLineCheck (XLevel vtable +0x168, as AActor::FastTrace calls it) with caller flags. Returns 1 when
// nothing was hit, 0 when something was (hitActor / hitLoc filled; hitActor is the LevelInfo for BSP), -1 if
// unavailable. User 2026-12-22 (Medical): FastTrace's world-only flags (0x80286) let the bots shoot at players
// behind the meltable ice block (a ReactiveActor): kSightTraceFlags adds non-pawn actors (TRACE_Others 0x10).
constexpr uint32_t kSightTraceFlags = 0x80286u | 0x10u;
int NativeLineCheck(void* actor, const float end[3], const float start[3], uint32_t flags, void** hitActor, float hitLoc[3]);
// PvP test 2026-12-22 (hang on a same-map restart): caches of actor pointers were reset only when the map NAME
// changed. True once when the level object differs from `last` (a new load, the same map too); 0 is ignored.
bool LevelSwapped(uintptr_t& last);
std::string CurrentMapName();  // package name of the loaded level, e.g. "0-Lighthouse"

// --- Objects & actors (game thread only) ----------------------------------------------------------
// Loaded UClass objects whose name contains `substr` (case-insensitive), as "Package.Name" strings.
std::vector<std::string> FindLoadedClasses(const char* substr, size_t maxResults = 50);
// Loaded UClass by exact name (e.g. "ShockPlayer"), or nullptr.
void* FindLoadedClass(const char* name);
// Spawns an actor of `cls` in the local player's level. Returns the actor or nullptr.
void* SpawnActorOfClass(void* cls, const FVector& loc, const FRotator& rot);
// Moves an actor through the level (keeps collision data consistent). noCheck skips collision tests.
bool MoveActorTo(void* actor, const FVector& loc, bool noCheck = true);
bool SetActorRotation(void* actor, const FRotator& rot);
// Calls a script/native function by name through ProcessEvent. `parms` must be at least the
// function's ParmsSize (checked); pass nullptr for functions without parameters.
bool CallFunction(void* obj, const wchar_t* name, void* parms = nullptr, size_t parmsSize = 0);
// Count of CallFunction calls that faulted (caught) since start; callers compare before/after.
unsigned CallFunctionFaults();
bool ActorSetPhysics(void* actor, uint8_t physics);
// An FName as laid out in memory and in script parameter blocks (8 bytes).
struct FNameValue { int32_t index = 0, number = 0; };
// Looks up an existing name (never adds). False if the name is not in the name table.
bool LookupName(const wchar_t* text, FNameValue& out);
// Text of a name's table entry, without the Number suffix ("" for None/invalid).
std::string NameEntryText(const FNameValue& n);
uintptr_t NameEntryAddr(int32_t idx);  // FName table entry address (changes when a slot is reused after a load)
// ParmsSize of obj's script function `name`, or -1 if there is no such function.
int FunctionParmsSize(void* obj, const wchar_t* name);
bool ActorSetCollision(void* actor, bool collideActors, bool blockActors);

// Full object path from the Outer chain, e.g. "2-SubBay.MedicalDoor11" (stable across copies that
// loaded the same save for map-placed actors).
std::string ObjectPath(const void* obj);
// Finds a loaded object by ObjectPath (scans all objects; for occasional use only).
void* FindObjectByPath(const std::string& path);
// True if obj's class or one of its superclasses has this name (e.g. "Pickup").
bool IsA(const void* obj, const char* className);
// Still a live object (in GObjects), an Actor, of the local player's current level, not bDeleteMe.
bool ObjectInGObjects(const void* obj);
bool ActorLive(const void* actor);
// Identity of a UObject taken when we start caching its pointer: GObjects index, FName and class.
// StampMatches is false once the object was freed or its memory or GObjects slot went to another object,
// so a cached pointer is re-checked before every write (2026-12-25 5-Hephaestus guest crash, write-after-free).
struct ObjStamp {
    int32_t index = -1;
    int32_t name = -1;
    int32_t number = 0;
    uintptr_t cls = 0;
};
ObjStamp StampOf(const void* obj);
bool StampMatches(const void* obj, const ObjStamp& s);
// UFunction object for obj's script function `name`, or nullptr.
void* FindFunctionObject(void* obj, const wchar_t* name);
// Loaded objects whose class (or a superclass) is className, nearest to `from` first (actors only).
std::vector<std::pair<float, void*>> FindNearestActors(const char* className, const FVector& from, size_t max);
// Base address of BioshockHD.exe.
uintptr_t ExeBase();
// UViewport::Exec (console command entry, thiscall(const TCHAR* Cmd, FOutputDevice& Ar) ret 8), or 0
// until the signature scan has run / if it failed.
uintptr_t ViewportExecAddress();

// UObject helpers (safe against bad pointers).
std::string ObjectName(const void* obj);
std::string ClassName(const void* obj);
// Byte offset of a named property on obj's class (walking superclasses), or -1. Cached.
int FindPropertyOffset(const void* obj, const char* propertyName);

// --- Class / property introspection and runtime loading (game thread only) ----------------------
// UClass flags: 1 = CLASS_Abstract (SpawnActor refuses abstract classes). The flags offset is found
// at runtime from classes of known abstractness (Actor/Pawn/Info/Controller vs AIController/
// PlayerStart/PathNode/Emitter). Returns 1 abstract, 0 concrete, -1 unknown (offset not found).
int ClassIsAbstract(const void* cls);
// True if cls is `base` or derives from it (by class name, walking UStruct::SuperField).
bool ClassDerives(const void* cls, const char* base);
// The UProperty object for a named property of obj's class (walking superclasses), or nullptr.
void* FindPropertyObject(const void* obj, const char* propertyName);
// Bool properties (UBoolProperty::BitMask found at runtime from Actor.bDeleteMe = 0x200 and
// ShockPawn.bDoNotTakeAnyDamage = 0x2). Get: 1/0, -1 unknown. Set: false if not possible.
int GetBoolProp(const void* obj, const char* name);
bool SetBoolProp(void* obj, const char* name, bool v);
// Object / class / name property access (4-byte object refs, 8-byte FNames), SEH-guarded.
void* GetObjectProp(const void* obj, const char* name);
bool SetObjectProp(void* obj, const char* name, void* v);
std::string GetNameProp(const void* obj, const char* name);
std::string NameText(int32_t idx);  // an FName index as text ("?" if unknown)
// Byte offset of a parameter of obj's script function fn, or -1.
int FunctionParamOffset(void* obj, const wchar_t* fn, const char* param);
// "Name@offset(PropertyClass) ... size N" for a function's parameters (debugging).
std::string DescribeParams(void* obj, const wchar_t* fn);
// Object.DynamicLoadObject(path, class'<className>', MayFail=true) called on anyObj. Finds objects in
// memory or in a package the engine can open; nullptr if neither. Logged by the caller.
void* DynamicLoadByPath(void* anyObj, const wchar_t* path, const char* className);
// Loaded objects whose class (or a superclass) is className and whose name contains nameSubstr
// (case-insensitive; "" = any), at most max. Scans all objects: occasional use only.
std::vector<void*> FindObjectsOfClass(const char* className, const char* nameSubstr, size_t max);
// Same, but for a class that is not an Actor class the game thread may answer from the object snapshot (up to 6 s
// old: objects made since can be missing). For polls that run every few seconds anyway (hook installers).
std::vector<void*> FindObjectsOfClassCached(const char* className, const char* nameSubstr, size_t max);
// Game thread, every frame: one step of the object snapshot build (engine.cpp).
void ScanSnapshotFrame();
// "GObjects walks N (... ms), snapshot answers N, builds N": the 30 s perf line; reset clears the counts.
std::string ScanStatsLine(bool reset);
// Lift buttons (ElevatorButton / ElevatorCallButton): the scans took the first 64 in GObjects order. After a load or
// travel the previous level's buttons are still in GObjects until garbage collection, and on 6-Slums (12:45, loaded from
// 6-Resi) none of the 64 was in this level: the lift picker found no ride button 140 uu away in the car (and the
// locked-door fallback no call button 160 uu from the door). The scan now covers every object (callers filter by level).
constexpr size_t kLiftButtonScan = 100000;
// "Struct.Prop TypeProperty @off = value" for every property of obj (walking superclasses) whose name
// or owning class contains `filter` (case-insensitive; "" = all). For debugging dumps.
// "Class.Function" for every function of obj's class chain whose name contains filter.
std::vector<std::string> DescribeFunctions(const void* obj, const char* filter);
std::vector<std::string> DescribeProperties(const void* obj, const char* filter);
// Number of object slots in GObjects, or -1 (perf counts).
int ObjectCount();
}  // namespace coop
