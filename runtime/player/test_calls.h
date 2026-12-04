// TEST-ONLY harness: calls an opt-in allowlist of the game's own static methods at given frames.
//
// Off by default. It runs only when RADICAL_TEST_CALLS=<file> is set, and every call it makes is
// logged as a warning ("test-calls: TEST-ONLY ..."), so a run that used it can't be mistaken for
// a plain one. It exists for coverage tests (docs/run-harness.md): a port can, for example, build a
// sandbox save with the game's own save code. It never touches game files.
//
// The engine allows nothing by itself. The methods that may be called come from
// RADICAL_TEST_CALLS_ALLOW, each by its exact signature; unset or empty, every call is refused:
//   RADICAL_TEST_CALLS_ALLOW=<entry>[;<entry>...]   or   RADICAL_TEST_CALLS_ALLOW=@<file>
//   entry: Namespace.Class.method(<kinds>), one char per parameter: 'i' System.Int32, 'b' System.Boolean
//   e.g.   Game.Save.SaveData.setLevelDone(iib);Game.Save.SaveData.save()
// Entries are separated by ';', ',' or white space (a file may put one per line); '#' starts a
// comment to the end of its line. A relative @<file> resolves against the launch directory. A bad
// entry, or an @<file> that can't be read, stops the run before the first frame (exit 2).
//
// Before anything runs, the harness checks that persistentDataPath, the PlayerPrefs file and
// temporaryCachePath all resolve inside the run's own sandbox, <work>/sandbox, and refuses to run
// otherwise.
//
// File format, one call per line ('#' starts a comment):
//   frame <n> call <Namespace.Class> <method> [args...]
// n is 0..2^30 in decimal. Args are int32 (12, -1) or bool (true, false), and must match the
// allowlisted signature exactly. Calls run at the start of frame n, after input, before the
// frame's scripts.
//   frame <n> gc-collect
// runs a full collection of the managed heap (il2cpp_gc_collect), as the GC would when the heap fills; no game method,
// so no allowlist entry (a test that needs a collection at a given moment).
//   frame <n> load-scene <build index>
// loads a build scene through the engine's own loader (LoadSceneMode.Single), as SceneManager.LoadScene does; it
// calls no game method, so it needs no allowlist entry (a scene a game's menus can't reach in a run, for tests). A bad line, a method that isn't allowlisted, or a sandbox outside --work stops
// the run before the first frame (exit 2).
#pragma once

#include <string>
#include <vector>

namespace radical::player::test_calls {

// One allowlisted method: `klass` is Namespace.Class, `args` one char per parameter ('i', 'b').
struct Allowed {
    std::string klass;
    std::string method;
    std::string args;
};

// Reads RADICAL_TEST_CALLS (no-op without it), checks the sandbox (`work_dir` is --work) and reads
// RADICAL_TEST_CALLS_ALLOW.
void init(const std::string& work_dir, const std::string& sandbox_dir);
bool failed();  // the file had errors, or the sandbox check failed
void run_frame(int frame);

// The checks, exposed for the "testcalls" probe.
// True if `path` resolves to `dir` itself or to something under it (case-insensitive, either slash).
bool path_inside(const std::string& path, const std::string& dir);
// Empty if every save location is inside <work_dir>/sandbox; otherwise what is wrong.
std::string sandbox_problem(const std::string& work_dir, const std::string& sandbox_dir, const std::string& persistent,
                            const std::string& prefs, const std::string& temp);
// Parses RADICAL_TEST_CALLS_ALLOW's text (without the '@'): empty on success, else what is wrong.
std::string parse_allowlist(const std::string& text, std::vector<Allowed>& out);
// Replaces the allowlist (init sets it from RADICAL_TEST_CALLS_ALLOW).
void set_allowlist(std::vector<Allowed> allowed);
// Empty if `klass`.`method` with these arg kinds ('i' int32, 'b' bool) is allowlisted.
std::string allowlist_problem(const std::string& klass, const std::string& method, const std::string& arg_kinds);

}  // namespace radical::player::test_calls
