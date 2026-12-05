#include "player/report.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <vector>

#include "core/log.h"
#include "player/player.h"
#include "scripting/icalls.h"
#include "scripting/managed.h"

namespace radical::report {

namespace {

struct MessageStat {
    int order;
    int calls = 0;
    int threw = 0;
};
std::map<std::string, MessageStat> g_messages;
int g_last_frame = -1;
std::string g_crash;
std::vector<std::string> g_probes;
std::vector<std::string> g_probe_lines;

// Where the run is: the active scene and how many scenes are loaded. Engine state only; a game's own markers
// belong in its port.
std::string read_progress() {
    std::string out;
    const player::SceneRecord* active = player::find_scene(player::active_scene_handle());
    out += "active scene " + (active ? "'" + active->name + "'" : std::string("(none)"));
    out += ", " + std::to_string(player::scene_count()) + " loaded";
    return out;
}

const char* kind_name(const icalls::Icall& ic) {
    if (ic.kind == icalls::Kind::Stubbed && ic.creates_placeholder) return "STUB+o";
    switch (ic.kind) {
        case icalls::Kind::Implemented: return "impl";
        case icalls::Kind::Stubbed: return "STUB";
        case icalls::Kind::Libil2cpp: return "il2cpp";
    }
    return "?";
}

}  // namespace

void note_message_begin(const std::string& what) {
    if (!g_messages.count(what)) g_messages.emplace(what, MessageStat{int(g_messages.size())});
}

void note_message(const std::string& what, bool ok) {
    note_message_begin(what);
    auto it = g_messages.find(what);
    it->second.calls++;
    if (!ok) it->second.threw++;
}

void note_frame(int frame) { g_last_frame = frame; }

void note_crash(const std::string& text) { g_crash = text; }

void note_probe(const std::string& line) { g_probe_lines.push_back(line); }

void probe(const std::string& when) {
    std::string line = when + ": " + read_progress();
    RLOG("progress", "%s", line.c_str());
    g_probes.push_back(line);
}

bool write(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        RERROR("report", "cannot write %s", path.c_str());
        return false;
    }
    const auto& all = icalls::all();
    int impl = 0, stub = 0, lib = 0;
    for (const auto& ic : all) {
        if (ic.kind == icalls::Kind::Implemented) impl++;
        else if (ic.kind == icalls::Kind::Stubbed) stub++;
        else lib++;
    }
    std::fprintf(f, "Radical icall report\n====================\n\n");
    std::fprintf(f, "Engine icalls bound: %d (implemented %d, stubbed %d, already registered by libil2cpp %d)\n",
                 int(all.size()), impl, stub, lib);
    std::fprintf(f, "Frames completed: %d\n", g_last_frame + 1);
    if (player::state.quit_requested)
        std::fprintf(f, "Application.Quit(%d) was called\n%s", player::state.quit_code, player::state.quit_stack.c_str());
    if (!g_crash.empty()) std::fprintf(f, "NATIVE CRASH:\n%s\n", g_crash.c_str());

    if (!g_probe_lines.empty()) {
        std::fprintf(f, "\nTest probes (--probe)\n---------------------\n");
        for (const auto& p : g_probe_lines) std::fprintf(f, "%s\n", p.c_str());
    }

    std::fprintf(f, "\nProgress probes\n---------------\n");
    for (const auto& p : g_probes) std::fprintf(f, "%s\n", p.c_str());

    std::fprintf(f, "\nScript messages run (first-run order): calls, threw\n---------------------------------------------------\n");
    std::vector<std::pair<std::string, MessageStat>> msgs(g_messages.begin(), g_messages.end());
    std::sort(msgs.begin(), msgs.end(), [](auto& a, auto& b) { return a.second.order < b.second.order; });
    for (auto& m : msgs) std::fprintf(f, "%-60s %6d %6d\n", m.first.c_str(), m.second.calls, m.second.threw);

    auto called = icalls::called_in_order();
    int called_impl = 0, called_stub = 0;
    for (const auto& ic : called) (ic.kind == icalls::Kind::Implemented ? called_impl : called_stub)++;
    std::fprintf(f, "\nIcalls called, in first-call order (%d: %d implemented, %d stubbed)\n", int(called.size()), called_impl,
                 called_stub);
    std::fprintf(f, "-----------------------------------------------------------------\n");
    std::fprintf(f, "  kinds: impl = ours; STUB = logging stub (returns zero, zeroes struct returns);\n"
                    "         STUB+o = stub that also gave the managed object being constructed a placeholder\n"
                    "         native object (and returned true where the icall returns bool)\n");
    std::fprintf(f, "  #  kind       calls  name\n"
                    "                       [phase of first call] caller RVA; managed stack at first call\n");
    for (const auto& ic : called) {
        std::fprintf(f, "%3d  %-6s %9llu  %s\n", ic.first_order, kind_name(ic), (unsigned long long)ic.calls,
                     ic.name.c_str());
        if (ic.first_caller_in_game)
            std::fprintf(f, "                       [%s] caller GameAssembly+0x%llx\n", ic.first_phase.c_str(),
                         (unsigned long long)ic.first_caller_rva);
        else
            std::fprintf(f, "                       [%s] caller 0x%llx\n", ic.first_phase.c_str(),
                         (unsigned long long)ic.first_caller_rva);
        if (!ic.first_stack.empty()) std::fprintf(f, "%s", ic.first_stack.c_str());
    }

    const auto& exc = managed::exceptions();
    std::fprintf(f, "\nManaged exceptions (%d distinct)\n--------------------------------\n", int(exc.size()));
    for (const auto& e : exc) {
        std::fprintf(f, "x%d first in %s [%s]%s%s\n  %s\n%s\n", e.count, e.first_where.c_str(), e.first_phase.c_str(),
                     e.method.empty() ? "" : ", left ", e.method.c_str(), e.text.c_str(), e.trace.c_str());
    }

    std::fprintf(f, "\nAll bound icalls (kind, return type, name)\n------------------------------------------\n");
    for (const auto& ic : all) {
        std::string ret = ic.return_type;
        if (ic.hidden_return_size) ret += " [hidden return, " + std::to_string(ic.hidden_return_size) + " bytes]";
        std::fprintf(f, "%-6s %-28s %s\n", kind_name(ic), ret.c_str(), ic.name.c_str());
    }
    std::fclose(f);
    RLOG("report", "wrote %s", path.c_str());
    return true;
}

}  // namespace radical::report
