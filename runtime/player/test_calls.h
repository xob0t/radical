// TEST-ONLY harness: calls a fixed allowlist of the game's own static methods at given frames.
//
// Off by default. It runs only when RADICAL_TEST_CALLS=<file> is set, and every call it makes is
// logged as a warning ("test-calls: TEST-ONLY ..."), so a run that used it can't be mistaken for
// a plain one. It exists for coverage tests (docs/run-harness.md; T2D's in xob0t/t2d-radical): building a
// sandbox save with the game's own save code. It never touches game files.
//
// Only these methods can be called, each by its exact signature (kAllowed in test_calls.cpp):
//   com.bitmapbureau.terminator.savedata.SaveStats.setHighestRankThisLevel(int, int, int, bool)
//   com.bitmapbureau.terminator.savedata.SaveStats.setCheatsUnlocked(bool, bool)
//   com.bitmapbureau.terminator.savedata.SaveStats.saveStats()
// They write only the game's save file under persistentDataPath. Before anything runs, the harness
// checks that persistentDataPath, the PlayerPrefs file and temporaryCachePath all resolve inside
// the run's own sandbox, <work>/sandbox, and refuses to run otherwise.
//
// File format, one call per line ('#' starts a comment):
//   frame <n> call <Namespace.Class> <method> [args...]
// n is 0..2^30 in decimal. Args are int32 (12, -1) or bool (true, false), and must match the
// allowlisted signature exactly. Calls run at the start of frame n, after input, before the
// frame's scripts. A bad line, a method that isn't allowlisted, or a sandbox outside --work stops
// the run before the first frame (exit 2).
#pragma once

#include <string>

namespace radical::player::test_calls {

// Reads RADICAL_TEST_CALLS (no-op without it) and checks the sandbox: `work_dir` is --work.
void init(const std::string& work_dir, const std::string& sandbox_dir);
bool failed();  // the file had errors, or the sandbox check failed
void run_frame(int frame);

// The checks, exposed for the "testcalls" probe.
// True if `path` resolves to `dir` itself or to something under it (case-insensitive, either slash).
bool path_inside(const std::string& path, const std::string& dir);
// Empty if every save location is inside <work_dir>/sandbox; otherwise what is wrong.
std::string sandbox_problem(const std::string& work_dir, const std::string& sandbox_dir, const std::string& persistent,
                            const std::string& prefs, const std::string& temp);
// Empty if `klass`.`method` with these arg kinds ('i' int32, 'b' bool) is allowlisted.
std::string allowlist_problem(const std::string& klass, const std::string& method, const std::string& arg_kinds);

}  // namespace radical::player::test_calls
