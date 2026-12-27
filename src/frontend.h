#pragma once
#include <string>

namespace coop {
// Native front-end integration (main menu "MULTIPLAYER" item and pages), see re/menu.md.
//
// The front end is a gameswf movie, ContentBaked\pc\FlashMovies\pausePC.swf. The shipped file is
// never touched: when gameswf opens it, our file-opener wrapper builds (once, cached under
// %LOCALAPPDATA%\BioShockCoop\cache) a patched copy from the player's own installed movie
// (swfpatch.cpp applies the recipe in src/generated/pause_patch.inc: copies of original tags plus our
// own bytes; the repo holds no game bytes), after checking the length and CRC of every original tag it
// copies from or touches, and hands that copy to the game. Any mismatch (game update, other mods)
// means the original movie is used unchanged and the F10 menu is the way in. [Menu] NativeMenu=0 in
// coop.ini turns all of it off.
//
// The patched movie reports selections with fscommand RunConsoleCommand "CoopMenu <args>", which
// FlashGUIController turns into a console command; our UViewport::Exec hook catches those.

// DllMain (before the game's own initialisation): redirects gameswf's file opener. Validates the two
// instructions that register the opener byte for byte before patching their immediate.
void InstallFrontEndRedirect();

// Game thread, any time (retries until the engine signatures are resolved): hooks UViewport::Exec.
bool EnsureFrontEndExecHook();

// Called on the thread that runs the console command (the game thread) with the text after
// "CoopMenu ", e.g. "open", "select 3", "back", "ready".
using FrontEndCommandFn = void (*)(const std::string& args);
void SetFrontEndCommandHandler(FrontEndCommandFn fn);

// True once the patched movie was served to the game this session.
bool FrontEndPatched();
// The patched start screen reported "ready": clears the failure counter (see frontend.cpp).
void FrontEndReady();

// Game thread: call an ActionScript function on _root of the 'Pause' movie (main menu / pause menu)
// through the game's own FlashMovie.CallMethod* natives. False if the movie is not available.
bool FlashCallVoid(const wchar_t* method);
bool FlashMovieCall(const wchar_t* movieName, const wchar_t* method, int a, bool withInt);
// Game thread: the 'Pause' movie is playing (main menu, pause menu, end-of-level film splash).
bool FlashMoviePlaying();
// Game thread: a GUI movie by its Gui.ini name ('PlaneMovie' = the New Game plane film, 'Bathysphere', ...) is playing.
bool NamedMoviePlaying(const wchar_t* movieName);
// GetTickCount64 of the last SELECTEDNEWGAME / LOADGAME <tag> (not BSCoopSync) console command; 0 if none.
uint64_t FrontEndNewGameAtMs();
uint64_t FrontEndLoadGameAtMs();
// Game thread: PCOptions.DifficultyValue (0 easy, 1 normal, 2 hard, 3 extreme); -1 / false if unavailable.
int ReadDifficulty();
bool WriteDifficulty(int v);
// The Harvest/Rescue prompt is up (the game pushed the GathererChoice input context).
bool GathererChoicePromptUp();
// Game thread: the next `count` console commands equal to cmd (case-insensitive) within ms are not run (logged).
void SwallowConsoleCommand(const wchar_t* cmd, unsigned ms, int count);
bool FlashCallInt(const wchar_t* method, int a);
bool FlashCallStrStrInt(const wchar_t* method, const std::wstring& a, const std::wstring& b, int c);
}  // namespace coop
