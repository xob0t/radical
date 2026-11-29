// TEST-ONLY harness: calls the game's own static managed methods at given frames.
//
// Off by default. It runs only when RADICAL_TEST_CALLS=<file> is set, and every call it makes is
// logged as a warning ("test-calls: TEST-ONLY ..."), so a run that used it can't be mistaken for
// a plain one. It exists for coverage tests (tools/coverage): for example, to build a sandbox save
// with the game's own save code, or as a last resort to start a level the game's menus can't
// reach in a script. It never touches game files; what the called code writes goes where the game
// writes it (the sandbox's persistentDataPath and PlayerPrefs).
//
// File format, one call per line ('#' starts a comment):
//   frame <n> call <Namespace.Class> <method> [args...]
// Args are int32 (12, -1), bool (true, false), double (1.5) or string ("text"). The method is the
// static one of that name whose parameters match the args in number and type (int32 args also
// match float and double parameters). Calls run at the start of frame n, after input, before
// the frame's scripts. A bad line stops the run before the first frame, like a bad input script.
#pragma once

namespace radical::player::test_calls {

void init();             // reads RADICAL_TEST_CALLS; no-op without it
bool failed();           // the file had errors
void run_frame(int frame);

}  // namespace radical::player::test_calls
