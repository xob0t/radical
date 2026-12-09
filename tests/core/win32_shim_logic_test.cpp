// Host tests for the PS Vita Win32 shim's platform-independent logic (runtime/dn2cpp/win32_shim_logic.h):
// wildcard matching, find-path splitting, NTSTATUS mapping, FILETIME conversion, directory-info packing,
// and MoveFileEx / ReplaceFile over a fake sceIo-like filesystem.
#include <atomic>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dn2cpp/win32_shim_logic.h"

namespace ws = radical::win32shim;

namespace {

int failed = 0;

void expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
        failed++;
    }
}

template <class A, class B>
void expect_eq(const A& got, const B& want, const std::string& msg) {
    if (!(got == want)) {
        std::fprintf(stderr, "FAIL: %s: got %lld, want %lld\n", msg.c_str(), (long long)got, (long long)want);
        failed++;
    }
}

constexpr int kEnoent = int(0x80010002u);
constexpr int kEexist = int(0x80010011u);
constexpr int kEacces = int(0x8001000Du);

// sceIo-like: case-insensitive names, rename fails when the target exists, each op can be failed.
struct FakeFs {
    struct Node {
        bool dir;
        std::string data;
    };
    std::map<std::string, Node> nodes;  // keyed by lower-case path
    std::map<std::string, std::string> names;  // lower-case -> stored spelling
    std::vector<std::string> fail_rename_from;  // rename from these paths fails with EACCES
    std::vector<std::string> fail_remove;
    bool overwrite_on_rename = false;  // simulates a non-ux0: fs whose rename overwrites existing dst
    int stat_calls = 0, remove_calls = 0, rename_calls = 0;
    void reset_counts() { stat_calls = remove_calls = rename_calls = 0; }

    static std::string key(const std::string& p) {
        std::string k = p;
        for (char& c : k) c = char(ws::ascii_lower((unsigned char)c));
        return k;
    }
    void add_dir(const std::string& p) { nodes[key(p)] = {true, {}}, names[key(p)] = p; }
    void add_file(const std::string& p, const std::string& d) { nodes[key(p)] = {false, d}, names[key(p)] = p; }
    bool has(const std::string& p) const { return nodes.count(key(p)) != 0; }
    std::string data(const std::string& p) const {
        auto it = nodes.find(key(p));
        return it == nodes.end() ? "<missing>" : it->second.data;
    }
    bool parent_ok(const std::string& p) {
        std::string parent = ws::parent_dir(p);
        if (parent.empty() || parent.back() == '/') return true;  // device roots always exist
        auto it = nodes.find(key(parent));
        return it != nodes.end() && it->second.dir;
    }

    int stat(const std::string& p, bool* is_dir) {
        ++stat_calls;
        std::string parent = ws::parent_dir(p);
        if (!parent.empty() && parent.back() == '/' && p == parent) {
            *is_dir = true;
            return 0;
        }
        auto it = nodes.find(key(p));
        if (it == nodes.end()) return kEnoent;
        *is_dir = it->second.dir;
        return 0;
    }
    int remove(const std::string& p) {
        ++remove_calls;
        for (auto& f : fail_remove)
            if (key(f) == key(p)) return kEacces;
        auto it = nodes.find(key(p));
        if (it == nodes.end()) return kEnoent;
        if (it->second.dir) return kEacces;
        nodes.erase(it);
        names.erase(key(p));
        return 0;
    }
    int rename(const std::string& from, const std::string& to) {
        ++rename_calls;
        for (auto& f : fail_rename_from)
            if (key(f) == key(from)) return kEacces;
        auto it = nodes.find(key(from));
        if (it == nodes.end()) return kEnoent;
        if (!overwrite_on_rename && key(from) != key(to) && nodes.count(key(to))) return kEexist;
        if (!parent_ok(to)) return kEnoent;
        Node n = it->second;
        nodes.erase(it);
        names.erase(key(from));
        nodes[key(to)] = n;
        names[key(to)] = to;
        return 0;
    }
    bool list_dir(const std::string& dir, std::vector<ws::DirEntry>& out) const {
        out.clear();
        std::string k = key(dir);
        while (k.size() > 1 && k.back() == '/' && k[k.size() - 2] != ':') k.pop_back();
        const bool is_root = !k.empty() && k.back() == '/';
        if (!is_root) {
            auto it = nodes.find(k);
            if (it == nodes.end() || !it->second.dir) return false;
        }
        std::string prefix = k;
        if (!prefix.empty() && prefix.back() != '/' && prefix.back() != ':') prefix.push_back('/');
        for (const auto& kv : nodes) {
            if (kv.first.size() <= prefix.size() || kv.first.compare(0, prefix.size(), prefix) != 0) continue;
            std::string rest = kv.first.substr(prefix.size());
            if (rest.find('/') != std::string::npos) continue;
            std::string orig = names.at(kv.first).substr(prefix.size());
            ws::DirEntry de;
            de.name = orig;
            de.is_dir = kv.second.dir;
            de.size = static_cast<int64_t>(kv.second.data.size());
            out.push_back(std::move(de));
        }
        return true;
    }
    std::vector<ws::DirEntry> list_dir(const std::string& dir) const {
        std::vector<ws::DirEntry> out;
        list_dir(dir, out);
        return out;
    }
    size_t count() const { return nodes.size(); }
};

void test_wildcards() {
    struct C {
        const char* pat;
        const char* name;
        bool want;
    } cases[] = {
        {"*", "save", true},         {"*", "save.dat", true},       {"*.*", "save", true},
        {"*.*", "save.dat", true},   {"*.*", ".hidden", true},      {"*.dat", "SAVE.DAT", true},
        {"*.dat", "save", false},    {"*.dat", "save.dat.bak", false}, {"save?.dat", "save1.dat", true},
        {"save?.dat", "save.dat", false}, {"save.*", "save", true}, {"save.*", "save.dat", true},
        {"save.*", "saves", false},  {"slot*", "Slot12.sav", true}, {"a*b*c", "axxbyyc", true},
        {"a*b*c", "axxbyy", false},  {"exact", "EXACT", true},       {"exact", "exactly", false},
    };
    for (const C& c : cases)
        expect(ws::wildcard_match_ci(c.pat, c.name) == c.want,
               std::string("wildcard '") + c.pat + "' vs '" + c.name + "'");
}

void test_split_find_path() {
    struct C {
        const char* in;
        const char* dir;
        const char* pat;
    } cases[] = {
        {"ux0:data/rub/*.sav", "ux0:data/rub", "*.sav"},
        {"ux0:data/rub/", "ux0:data/rub", "*"},
        {"ux0:/save.dat", "ux0:/", "save.dat"},
        {"ux0:*", "ux0:/", "*"},
        {"/foo", "/", "foo"},
        {"/", "/", "*"},
        {"foo", "app0:/", "foo"},
    };
    for (const C& c : cases) {
        std::string dir, pat;
        ws::split_find_path(c.in, dir, pat);
        expect(dir == c.dir && pat == c.pat,
               std::string("split '") + c.in + "' -> ('" + dir + "', '" + pat + "')");
    }
    expect(ws::parent_dir("ux0:data/a/b.txt") == "ux0:data/a", "parent of ux0:data/a/b.txt");
    expect(ws::parent_dir("ux0:data") == "ux0:/", "parent of ux0:data");
    expect(ws::parent_dir("ux0:/data") == "ux0:/", "parent of ux0:/data");
    expect(ws::parent_dir("ux0:data/a/") == "ux0:data", "parent of ux0:data/a/");
}

void test_status_mapping() {
    expect_eq(ws::nt_status_to_dos_error(0), 0u, "SUCCESS");
    expect_eq(ws::nt_status_to_dos_error(0xC0000034u), 2u, "OBJECT_NAME_NOT_FOUND");
    expect_eq(ws::nt_status_to_dos_error(0xC000003Au), 3u, "OBJECT_PATH_NOT_FOUND");
    expect_eq(ws::nt_status_to_dos_error(0x80000006u), 18u, "NO_MORE_FILES");
    expect_eq(ws::nt_status_to_dos_error(0xC0000008u), 6u, "INVALID_HANDLE");
    expect_eq(ws::nt_status_to_dos_error(0xC000000Du), 87u, "INVALID_PARAMETER");
    expect_eq(ws::nt_status_to_dos_error(0xC00000BBu), 50u, "NOT_SUPPORTED");
    expect_eq(ws::nt_status_to_dos_error(0xC0000002u), 120u, "NOT_IMPLEMENTED");
    expect_eq(ws::nt_status_to_dos_error(0xC0000022u), 5u, "ACCESS_DENIED");
    expect_eq(ws::nt_status_to_dos_error(0xC0000103u), 267u, "NOT_A_DIRECTORY");
    expect_eq(ws::nt_status_to_dos_error(0x80000005u), 234u, "BUFFER_OVERFLOW");
    expect_eq(ws::nt_status_to_dos_error(0xC0070020u), 32u, "NTWIN32 facility");
    expect_eq(ws::sce_err_to_win32(kEnoent), 2u, "ENOENT");
    expect_eq(ws::sce_err_to_win32(kEexist), 183u, "EEXIST");
    expect_eq(ws::sce_err_to_win32(int(0x80010014u)), 3u, "ENOTDIR");
}

void test_filetime() {
    expect_eq(ws::datetime_to_filetime({1970, 1, 1, 0, 0, 0, 0}), 116444736000000000LL, "1970-01-01");
    expect_eq(ws::datetime_to_filetime({2000, 1, 1, 0, 0, 0, 0}), 125911584000000000LL, "2000-01-01");
    expect_eq(ws::datetime_to_filetime({2026, 12, 4, 12, 34, 56, 789012}), 134408612967890120LL, "2026-12-04");
    expect_eq(ws::datetime_to_filetime({2024, 2, 29, 23, 59, 59, 0}), 133537247990000000LL, "leap day");
    expect_eq(ws::datetime_to_filetime({1601, 1, 1, 0, 0, 0, 0}), 0LL, "epoch");
    expect_eq(ws::datetime_to_filetime({0, 0, 0, 0, 0, 0, 0}), 0LL, "unset");
    expect_eq(ws::datetime_to_filetime({2020, 13, 1, 0, 0, 0, 0}), 0LL, "bad month");
}

void test_pack_dir_info() {
    std::vector<ws::DirEntry> entries = {
        {"a.sav", 10, false, 1, 2, 3},
        {"longer_name.sav", 20, false, 4, 5, 6},
        {"sub", 0, true, 7, 8, 9},
    };
    alignas(8) uint8_t buf[4096];
    size_t cursor = 0;
    uint32_t written = 0;
    // Everything fits: three chained entries, `written` ends at the last name.
    uint32_t st = ws::pack_full_dir_info(entries, cursor, buf, sizeof buf, false, &written);
    expect_eq(st, ws::kStatusSuccess, "pack all: status");
    expect_eq(cursor, size_t(3), "pack all: cursor");
    auto* e0 = reinterpret_cast<ws::FileFullDirInfo*>(buf);
    expect_eq(e0->next_entry_offset, 80u, "entry 0 next (68 + 10 bytes, aligned)");
    auto* e1 = reinterpret_cast<ws::FileFullDirInfo*>(buf + 80);
    expect_eq(e1->file_name_length, 30u, "entry 1 name bytes");
    expect_eq(e1->last_write_time, 6LL, "entry 1 write time");
    expect_eq(e1->next_entry_offset, 104u, "entry 1 next (68 + 30, aligned)");
    auto* e2 = reinterpret_cast<ws::FileFullDirInfo*>(buf + 184);
    expect_eq(e2->next_entry_offset, 0u, "last entry next");
    expect_eq(e2->file_attributes, int32_t(ws::kFileAttrDirectory), "dir attribute");
    expect_eq(written, 184u + 68u + 6u, "written ends at the last entry");
    // Then no more files.
    st = ws::pack_full_dir_info(entries, cursor, buf, sizeof buf, false, &written);
    expect_eq(st, ws::kStatusNoMoreFiles, "exhausted");
    expect_eq(written, 0u, "exhausted written");

    // A buffer that holds exactly the first entry: one entry, never past `length`.
    cursor = 0;
    st = ws::pack_full_dir_info(entries, cursor, buf, 78, false, &written);
    expect_eq(st, ws::kStatusSuccess, "tight: status");
    expect_eq(cursor, size_t(1), "tight: one entry");
    expect_eq(written, 78u, "tight: written within length");
    // 79 bytes: the aligned offset of entry 1 (80) is past the end; must stop, not overrun.
    cursor = 0;
    st = ws::pack_full_dir_info(entries, cursor, buf, 79, false, &written);
    expect_eq(cursor, size_t(1), "offset past length stops");
    expect_eq(written, 78u, "offset past length written");

    // The first entry doesn't fit: STATUS_BUFFER_OVERFLOW, nothing consumed.
    cursor = 1;
    st = ws::pack_full_dir_info(entries, cursor, buf, 72, false, &written);
    expect_eq(st, ws::kStatusBufferOverflow, "overflow status");
    expect_eq(cursor, size_t(1), "overflow cursor unchanged");

    // ReturnSingleEntry.
    cursor = 0;
    st = ws::pack_full_dir_info(entries, cursor, buf, sizeof buf, true, &written);
    expect_eq(cursor, size_t(1), "single entry");
    expect_eq(e0->next_entry_offset, 0u, "single entry next");
}

void test_move() {
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/b", "old");
        // Missing source: nothing touched.
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/b", ws::kMoveFileReplaceExisting), 2u, "missing src");
        expect(fs.data("ux0:data/b") == "old", "missing src keeps dst");
        expect_eq(ws::move_file(fs, "ux0:nodir/a", "ux0:data/b", 0), 3u, "missing src dir");
        // Same path: no-op success.
        expect_eq(ws::move_file(fs, "ux0:data/b", "ux0:data/b", ws::kMoveFileReplaceExisting), 0u, "src == dst");
        expect(fs.data("ux0:data/b") == "old", "src == dst keeps file");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/a", "new");
        fs.add_file("ux0:data/b", "old");
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/b", 0), 183u, "no overwrite: ERROR_ALREADY_EXISTS");
        expect(fs.data("ux0:data/a") == "new" && fs.data("ux0:data/b") == "old", "no overwrite keeps both");
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/b", ws::kMoveFileReplaceExisting), 0u, "overwrite");
        expect(!fs.has("ux0:data/a") && fs.data("ux0:data/b") == "new", "overwrite result");
        expect_eq(fs.count(), size_t(2), "overwrite leaves no parking file");
    }
    {
        // Rename into place fails: the original destination comes back.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/a", "new");
        fs.add_file("ux0:data/b", "old");
        fs.fail_rename_from.push_back("ux0:data/a");
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/b", ws::kMoveFileReplaceExisting), 5u, "rename fails");
        expect(fs.data("ux0:data/a") == "new" && fs.data("ux0:data/b") == "old", "rename failure rolls back");
        expect_eq(fs.count(), size_t(3), "rename failure leaves no parking file");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_dir("ux0:data/d");
        fs.add_file("ux0:data/a", "new");
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/d", ws::kMoveFileReplaceExisting), 5u, "dst is a dir");
        expect(fs.data("ux0:data/a") == "new", "dst is a dir keeps src");
        fs.reset_counts();
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/c", 0), 0u, "plain move");
        expect_eq(fs.stat_calls, 0, "plain move skips stat calls");
        expect_eq(fs.rename_calls, 1, "plain move is a single rename");
        expect_eq(ws::move_file(fs, "ux0:data/c", "ux0:none/c", 0), 3u, "move into a missing dir");
        expect_eq(ws::move_file(fs, "ux0:data/d", "ux0:data/e", 0), 0u, "directory move");
    }
    {
        // Non-ux0: paths do not assume rename refuses to overwrite; move_file must stat first
        // so MOVEFILE_REPLACE_EXISTING=0 never clobbers an existing destination.
        FakeFs fs;
        fs.overwrite_on_rename = true;
        fs.add_dir("uma0:data");
        fs.add_dir("uma0:data/d");
        fs.add_file("uma0:data/a", "new");
        fs.add_file("uma0:data/b", "old");
        expect_eq(ws::move_file(fs, "uma0:data/a", "uma0:data/b", 0), 183u,
                  "non-ux0 no overwrite returns ERROR_ALREADY_EXISTS even if rename overwrites");
        expect(fs.data("uma0:data/a") == "new" && fs.data("uma0:data/b") == "old",
               "non-ux0 no overwrite preserves both files");
        expect_eq(ws::move_file(fs, "uma0:data/a", "uma0:data/d", ws::kMoveFileReplaceExisting), 5u,
                  "non-ux0 dst dir returns ERROR_ACCESS_DENIED");
        expect(fs.data("uma0:data/a") == "new", "non-ux0 dst dir keeps src");
        expect_eq(ws::move_file(fs, "uma0:data/a", "uma0:data/b", ws::kMoveFileReplaceExisting), 0u,
                  "non-ux0 replace succeeds");
        expect(!fs.has("uma0:data/a") && fs.data("uma0:data/b") == "new", "non-ux0 replace result");
    }
}

void test_recover_replace_leftovers() {
    // 1. parse_replace_aside parsing & ranking.
    {
        std::string base;
        int rank = -1;
        expect(ws::parse_replace_aside("save.radical-replace", base, &rank) && base == "save" && rank == 0,
               "parse plain .radical-replace");
        expect(ws::parse_replace_aside("SAVE.RADICAL-REPLACE", base, &rank) && base == "SAVE" && rank == 0,
               "parse case-insensitive .RADICAL-REPLACE");
        expect(ws::parse_replace_aside("save.radical-replace1", base, &rank) && base == "save" && rank == 1,
               "parse numbered .radical-replace1");
        expect(ws::parse_replace_aside("save.radical-replace42", base, &rank) && base == "save" && rank == 42,
               "parse numbered .radical-replace42");
        expect(ws::parse_replace_aside("save.radical-replace-last", base, &rank) && base == "save" && rank == 1000000,
               "parse .radical-replace-last");
        expect(ws::parse_replace_aside("ux0:data/save.dat.radical-replace3", base, &rank) &&
                   base == "ux0:data/save.dat" && rank == 3,
               "parse full path with extension");
        expect(!ws::parse_replace_aside(".radical-replace", base), "reject empty base");
        expect(!ws::parse_replace_aside("ux0:data/.radical-replace", base), "reject empty basename after slash");
        expect(!ws::parse_replace_aside("save.radical-replace.txt", base), "reject trailing extension");
        expect(!ws::parse_replace_aside("save.radical-replace-foo", base), "reject unknown suffix");
        expect(!ws::parse_replace_aside("save.radical-replace1a", base), "reject mixed digits/alpha");
        expect(!ws::parse_replace_aside("ux0:data.radical-replace/save", base), "ignore directory suffix");
    }

    // 2. recover_replace_path: single-file recovery on missing lookup, including stacked ranks.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save.radical-replace", "old");
        fs.reset_counts();
        expect(ws::recover_replace_path(fs, "ux0:data/save"), "recover_replace_path restores missing target");
        expect_eq(fs.rename_calls, 1, "ux0 recover_replace_path takes 1 rename");
        expect_eq(fs.stat_calls, 0, "ux0 recover_replace_path takes 0 stats");
        expect(fs.data("ux0:data/save") == "old" && !fs.has("ux0:data/save.radical-replace"),
               "restored target has old contents and aside is gone");
        expect(!ws::recover_replace_path(fs, "ux0:data/missing"), "returns false when no aside exists");
        expect(!ws::recover_replace_path(fs, "ux0:data/save.radical-replace"), "never recovers an aside path itself");
    }
    {
        // Stacked leftovers: recover_replace_path picks the highest rank and cleans older ones.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save.radical-replace", "rank0");
        fs.add_file("ux0:data/save.radical-replace1", "rank1");
        fs.add_file("ux0:data/save.radical-replace2", "rank2");
        expect(ws::recover_replace_path(fs, "ux0:data/save"), "recover_replace_path handles stacked leftovers");
        expect(fs.data("ux0:data/save") == "rank2" && !fs.has("ux0:data/save.radical-replace") &&
                   !fs.has("ux0:data/save.radical-replace1") && !fs.has("ux0:data/save.radical-replace2"),
               "stacked leftovers restore highest rank and clean older ones");
    }
    {
        // Only a non-zero rank leftover (no rank 0) or `-last` leftover: still recovered.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/slot1.radical-replace1", "only-rank1");
        fs.add_file("ux0:data/slot2.radical-replace3", "older");
        fs.add_file("ux0:data/slot2.radical-replace-last", "newest-last");
        expect(ws::recover_replace_path(fs, "ux0:data/slot1"), "recovers rank-1-only leftover");
        expect(fs.data("ux0:data/slot1") == "only-rank1" && !fs.has("ux0:data/slot1.radical-replace1"),
               "rank-1-only restored cleanly");
        expect(ws::recover_replace_path(fs, "ux0:data/slot2"), "recovers -last over numbered leftover");
        expect(fs.data("ux0:data/slot2") == "newest-last" && !fs.has("ux0:data/slot2.radical-replace3") &&
                   !fs.has("ux0:data/slot2.radical-replace-last"),
               "-last restored and older numbered aside deleted");
    }
    {
        // Unrelated leftover in the same directory: querying a truly missing file returns false
        // and leaves unrelated leftovers untouched.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/other.radical-replace", "other-data");
        expect(!ws::recover_replace_path(fs, "ux0:data/missing.sav"),
               "unrelated leftover does not make missing.sav report restored");
        expect(fs.data("ux0:data/other.radical-replace") == "other-data" && !fs.has("ux0:data/missing.sav"),
               "unrelated leftover left untouched while missing.sav remains absent");
    }
    {
        // Non-ux0: recover_replace_path checks existing target so an overwriting rename cannot clobber it.
        FakeFs fs;
        fs.overwrite_on_rename = true;
        fs.add_dir("uma0:data");
        fs.add_file("uma0:data/save", "new");
        fs.add_file("uma0:data/save.radical-replace", "old");
        expect(!ws::recover_replace_path(fs, "uma0:data/save"), "non-ux0 does not overwrite existing target");
        expect(fs.data("uma0:data/save") == "new" && !fs.has("uma0:data/save.radical-replace"),
               "existing target preserved and stale aside cleaned on non-ux0");
    }

    // 3. recover_replace_dir: zero syscalls on clean dir, restore missing, clean stale, multi-leftover ranking.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/a.sav", "ok");
        auto entries = fs.list_dir("ux0:data");
        fs.reset_counts();
        auto st = ws::recover_replace_dir(fs, "ux0:data", entries);
        expect_eq(st.restored, size_t(0), "clean dir restores 0");
        expect_eq(st.removed, size_t(0), "clean dir removes 0");
        expect_eq(fs.stat_calls + fs.rename_calls + fs.remove_calls, 0, "clean dir issues 0 syscalls");
    }
    {
        // Missing target + multiple leftovers: restores highest-ranked (newest) and deletes older ones.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save.radical-replace", "older");
        fs.add_file("ux0:data/save.radical-replace1", "newest");
        fs.add_file("ux0:data/keep.sav", "k");
        fs.add_file("ux0:data/keep.sav.radical-replace", "stale");
        auto entries = fs.list_dir("ux0:data");
        auto st = ws::recover_replace_dir(fs, "ux0:data", entries);
        expect_eq(st.restored, size_t(1), "restores missing save");
        expect_eq(st.removed, size_t(2), "removes older save aside and stale keep.sav aside");
        expect(fs.data("ux0:data/save") == "newest" && !fs.has("ux0:data/save.radical-replace") &&
                   !fs.has("ux0:data/save.radical-replace1"),
               "newest parked target restored and older leftover deleted");
        expect(fs.data("ux0:data/keep.sav") == "k" && !fs.has("ux0:data/keep.sav.radical-replace"),
               "existing target kept and stale leftover deleted");
        expect_eq(entries.size(), size_t(2), "entries updated in-place to only the 2 live files");
        bool saw_save = false, saw_keep = false;
        for (const auto& de : entries) {
            if (de.name == "save") saw_save = true;
            if (de.name == "keep.sav") saw_keep = true;
        }
        expect(saw_save && saw_keep, "entries reflect restored name and hide removed leftovers");
    }
    {
        // Unexpected rename error (EACCES): preserves leftover rather than deleting user data.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save.radical-replace", "precious");
        fs.fail_rename_from.push_back("ux0:data/save.radical-replace");
        auto entries = fs.list_dir("ux0:data");
        auto st = ws::recover_replace_dir(fs, "ux0:data", entries);
        expect_eq(st.restored, size_t(0), "locked aside not restored");
        expect_eq(st.removed, size_t(0), "locked aside not deleted");
        expect(fs.data("ux0:data/save.radical-replace") == "precious", "locked aside preserved intact");
    }

    // 4. Crash-injection sweep across every mutating syscall of MoveFileEx(REPLACE) and ReplaceFile(no bak).
    struct Crash {};
    struct CrashFs {
        FakeFs inner;
        int budget = 0;
        int muts = 0;
        int stat(const std::string& p, bool* d) { return inner.stat(p, d); }
        int remove(const std::string& p) {
            if (muts++ >= budget) throw Crash{};
            return inner.remove(p);
        }
        int rename(const std::string& a, const std::string& b) {
            if (muts++ >= budget) throw Crash{};
            return inner.rename(a, b);
        }
    };
    for (int mode = 0; mode < 2; ++mode) {
        for (int n = 0; n < 6; ++n) {
            CrashFs cfs;
            cfs.inner.add_dir("ux0:data");
            cfs.inner.add_file("ux0:data/save", "old");
            cfs.inner.add_file("ux0:data/repl", "new");
            cfs.budget = n;
            bool crashed = false;
            try {
                if (mode == 0)
                    ws::move_file(cfs, "ux0:data/repl", "ux0:data/save", ws::kMoveFileReplaceExisting);
                else
                    ws::replace_file(cfs, "ux0:data/save", "ux0:data/repl", "");
            } catch (const Crash&) {
                crashed = true;
            }
            // Simulate restart recovery sweep on ux0:data.
            auto entries = cfs.inner.list_dir("ux0:data");
            ws::recover_replace_dir(cfs.inner, "ux0:data", entries);
            expect(cfs.inner.has("ux0:data/save"), "target always exists after crash recovery");
            const std::string val = cfs.inner.data("ux0:data/save");
            expect(val == "old" || val == "new", "target has intact old or new contents after recovery");
            for (const auto& de : cfs.inner.list_dir("ux0:data")) {
                std::string dummy;
                expect(!ws::parse_replace_aside(de.name, dummy), "no .radical-replace* leftover remains after recovery");
            }
            if (!crashed) break;
        }
    }

    // 5. delete_file cleans `<path>.radical-replace*` leftovers so a deleted slot cannot resurrect.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/slot1.sav", "live");
        fs.add_file("ux0:data/slot1.sav.radical-replace", "stale0");
        fs.add_file("ux0:data/SLOT1.SAV.RADICAL-REPLACE1", "stale1");
        fs.add_file("ux0:data/slot1.sav.radical-replace-last", "stale-last");
        fs.add_file("ux0:data/slot2.sav.radical-replace", "keep-other");
        expect_eq(ws::delete_file(fs, "ux0:data/slot1.sav"), ws::kErrSuccess, "delete_file succeeds");
        expect(!fs.has("ux0:data/slot1.sav") && !fs.has("ux0:data/slot1.sav.radical-replace") &&
                   !fs.has("ux0:data/SLOT1.SAV.RADICAL-REPLACE1") &&
                   !fs.has("ux0:data/slot1.sav.radical-replace-last"),
               "delete_file removes file and all stacked .radical-replace* asides");
        expect(fs.has("ux0:data/slot2.sav.radical-replace"), "delete_file leaves unrelated file asides alone");
        expect(!ws::recover_replace_path(fs, "ux0:data/slot1.sav"),
               "deleted save slot does not resurrect on subsequent lookup");
    }
    {
        // Deleting a slot whose live file was stranded under `.radical-replace1` cleans the aside too.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/slot1.sav.radical-replace1", "stranded");
        expect_eq(ws::delete_file(fs, "ux0:data/slot1.sav"), ws::kErrSuccess,
                  "delete_file removes stranded aside when live file is missing");
        expect(!fs.has("ux0:data/slot1.sav.radical-replace1") && !ws::recover_replace_path(fs, "ux0:data/slot1.sav"),
               "stranded slot stays deleted");
        expect_eq(ws::delete_file(fs, "ux0:data/slot1.sav"), ws::kErrFileNotFound,
                  "deleting already-absent file returns ERROR_FILE_NOT_FOUND");
        expect_eq(ws::delete_file(fs, "ux0:missing_dir/slot1.sav"), ws::kErrPathNotFound,
                  "deleting under missing parent returns ERROR_PATH_NOT_FOUND");
    }
    {
        // Directory or failed remove must not delete asides.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_dir("ux0:data/sub");
        fs.add_file("ux0:data/sub.radical-replace", "aside-for-dir-name");
        expect_eq(ws::delete_file(fs, "ux0:data/sub"), ws::kErrAccessDenied, "delete_file rejects directory");
        expect(fs.has("ux0:data/sub.radical-replace"), "directory rejection preserves unrelated aside");

        fs.add_file("ux0:data/locked", "live");
        fs.add_file("ux0:data/locked.radical-replace", "stale");
        fs.fail_remove.push_back("ux0:data/locked");
        expect_eq(ws::delete_file(fs, "ux0:data/locked"), ws::kErrAccessDenied, "failed remove returns error");
        expect(fs.has("ux0:data/locked") && fs.has("ux0:data/locked.radical-replace"),
               "failed remove preserves live file and aside");
    }

    // 6. Serializing move_file/replace_file with recovery under a single mutex prevents EEXIST
    // collisions when another thread concurrently checks existence or enumerates the directory.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "v0");
        std::mutex replace_mu;
        std::atomic<bool> done{false};
        std::atomic<int> probe_failures{0};

        std::thread reader([&] {
            while (!done.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::mutex> lk(replace_mu);
                    bool is_dir = false;
                    if (fs.stat("ux0:data/save", &is_dir) < 0) {
                        if (!ws::recover_replace_path(fs, "ux0:data/save")) probe_failures.fetch_add(1);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(replace_mu);
                    std::vector<ws::DirEntry> entries;
                    if (fs.list_dir("ux0:data", entries)) {
                        ws::recover_replace_dir(fs, "ux0:data", entries);
                    }
                }
            }
        });

        int write_failures = 0;
        for (int i = 1; i <= 400; ++i) {
            std::string body = "v" + std::to_string(i);
            std::lock_guard<std::mutex> lk(replace_mu);
            fs.add_file("ux0:data/save.tmp", body);
            uint32_t err = (i & 1) ? ws::move_file(fs, "ux0:data/save.tmp", "ux0:data/save", ws::kMoveFileReplaceExisting)
                                   : ws::replace_file(fs, "ux0:data/save", "ux0:data/save.tmp", "");
            if (err != ws::kErrSuccess || fs.data("ux0:data/save") != body) write_failures++;
        }
        done.store(true, std::memory_order_release);
        reader.join();

        expect_eq(write_failures, 0, "serialized concurrent replaces suffer zero EEXIST or lost writes");
        expect_eq(probe_failures.load(), 0, "concurrent reader always observes live save");
        expect(fs.data("ux0:data/save") == "v400", "final save version intact after concurrent stress");
    }
}

void test_replace() {
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/repl", "new");
        // Target missing: ERROR_FILE_NOT_FOUND, replacement untouched.
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", ""), 2u, "missing target");
        expect(fs.data("ux0:data/repl") == "new", "missing target keeps replacement");
        expect_eq(ws::replace_file(fs, "ux0:data/repl", "ux0:data/none", ""), 2u, "missing replacement");
        expect(fs.data("ux0:data/repl") == "new", "missing replacement keeps target");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.add_file("ux0:data/save.bak", "older");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "ux0:data/save.bak"), 0u, "with backup");
        expect(fs.data("ux0:data/save") == "new" && fs.data("ux0:data/save.bak") == "old" && !fs.has("ux0:data/repl"),
               "with backup result");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.reset_counts();
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", ""), 0u, "no backup");
        expect(fs.data("ux0:data/save") == "new" && !fs.has("ux0:data/repl"), "no backup result");
        expect_eq(fs.count(), size_t(2), "no backup leaves no parking file");
        expect_eq(fs.stat_calls, 2, "no backup skips speculative aside stat");
        expect_eq(fs.rename_calls, 2, "no backup uses two renames");
        expect_eq(fs.remove_calls, 1, "no backup removes parked file");
    }
    {
        // Stale parking file from an interrupted replace: falls back to numbered suffix without clobbering it.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.add_file("ux0:data/save.radical-replace", "stale");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", ""), 0u, "stale aside collision");
        expect(fs.data("ux0:data/save") == "new" && !fs.has("ux0:data/repl") &&
                   fs.data("ux0:data/save.radical-replace") == "stale",
               "stale aside preserved, replacement installed");
    }
    {
        // Backup path is a directory: remove fails cleanly and leaves target/repl untouched.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_dir("ux0:data/bakdir");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "ux0:data/bakdir"),
                  ws::kErrUnableToRemoveReplaced, "backup is directory");
        expect(fs.data("ux0:data/save") == "old" && fs.data("ux0:data/repl") == "new",
               "backup is directory leaves both files untouched");
    }
    {
        // Moving the replacement fails: the target is restored under its own name.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.fail_rename_from.push_back("ux0:data/repl");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "ux0:data/save.bak"),
                  ws::kErrUnableToMoveReplacement, "move replacement fails");
        expect(fs.data("ux0:data/save") == "old" && fs.data("ux0:data/repl") == "new", "rolled back");
        expect(!fs.has("ux0:data/save.bak"), "rolled back from backup");
    }
    {
        // The target can't be moved aside: both files untouched.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.fail_rename_from.push_back("ux0:data/save");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", ""), ws::kErrUnableToRemoveReplaced,
                  "target stuck");
        expect(fs.data("ux0:data/save") == "old" && fs.data("ux0:data/repl") == "new", "target stuck untouched");
    }
    {
        // An old backup that can't be removed: nothing changes.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.add_file("ux0:data/save.bak", "older");
        fs.fail_remove.push_back("ux0:data/save.bak");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "ux0:data/save.bak"),
                  ws::kErrUnableToRemoveReplaced, "backup stuck");
        expect(fs.data("ux0:data/save") == "old" && fs.data("ux0:data/repl") == "new" &&
                   fs.data("ux0:data/save.bak") == "older",
               "backup stuck untouched");
    }
    {
        // Aside removal failure reports aside_left = true so the clean-directory tracker invalidates.
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.fail_remove.push_back("ux0:data/save.radical-replace");
        bool aside_left = false;
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "", &aside_left), ws::kErrSuccess,
                  "replace succeeds even if aside removal fails");
        expect(aside_left, "failed aside removal sets aside_left=true");
        expect(fs.data("ux0:data/save") == "new", "new save installed");
    }
}

void test_clean_replace_dir_tracker() {
    ws::CleanReplaceDirTracker tracker;
    expect(!tracker.is_clean("ux0:data/save1"), "fresh dir not marked clean");
    tracker.mark_clean("ux0:data/save1/");
    expect(tracker.is_clean("ux0:data/save1"), "trailing slash normalized");
    expect(tracker.is_clean("UX0:DATA/SAVE1"), "case-insensitive dir key");
    tracker.invalidate("ux0:data/save1");
    expect(!tracker.is_clean("ux0:data/save1"), "invalidated dir no longer clean");

    tracker.mark_clean("ux0:");
    expect(tracker.is_clean("ux0:/"), "device root normalized");
    tracker.clear();
    expect_eq(tracker.size(), size_t(0), "clear empties tracker");

    // recover_replace_path reports dir_clean_out = true when parent has zero .radical-replace* entries.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/slot.sav", "ok");
        bool dir_clean = false;
        expect(!ws::recover_replace_path(fs, "ux0:data/missing", &dir_clean), "missing slot returns false");
        expect(dir_clean, "clean parent reports dir_clean_out=true");

        fs.add_file("ux0:data/other.radical-replace", "leftover");
        dir_clean = true;
        expect(!ws::recover_replace_path(fs, "ux0:data/missing", &dir_clean), "unrelated aside still returns false");
        expect(!dir_clean, "parent with unrelated aside reports dir_clean_out=false");
    }

    // delete_file with skip_aside_scan=true skips directory enumeration when caller knows dir is clean.
    {
        struct CountingDirFs : FakeFs {
            int list_calls = 0;
            bool list_dir(const std::string& dir, std::vector<ws::DirEntry>& out) {
                ++list_calls;
                return FakeFs::list_dir(dir, out);
            }
        };
        CountingDirFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/tmp.sav", "data");
        expect_eq(ws::delete_file(fs, "ux0:data/tmp.sav", true), ws::kErrSuccess, "delete_file clean fast path");
        expect_eq(fs.list_calls, 0, "skip_aside_scan issues 0 list_dir calls");
        expect(!fs.has("ux0:data/tmp.sav"), "file deleted");
    }
}

void test_write_buffer() {
    struct FakeSink {
        std::string data;
        size_t pos = 0;
        int write_calls = 0;
        int pwrite_calls = 0;
        size_t max_chunk = 0;  // 0 = unlimited; >0 simulates short writes
        int fail_after_calls = -1;
        int fail_rc = int(0x8001001Cu);  // ENOSPC

        int write(const void* p, size_t len) {
            ++write_calls;
            if (fail_after_calls >= 0 && (write_calls + pwrite_calls) > fail_after_calls) return fail_rc;
            size_t n = (max_chunk > 0 && len > max_chunk) ? max_chunk : len;
            if (pos + n > data.size()) data.resize(pos + n, '\0');
            std::memcpy(data.data() + pos, p, n);
            pos += n;
            return static_cast<int>(n);
        }
        int pwrite(const void* p, size_t len, int64_t off) {
            ++pwrite_calls;
            if (fail_after_calls >= 0 && (write_calls + pwrite_calls) > fail_after_calls) return fail_rc;
            size_t n = (max_chunk > 0 && len > max_chunk) ? max_chunk : len;
            size_t uoff = static_cast<size_t>(off);
            if (uoff + n > data.size()) data.resize(uoff + n, '\0');
            std::memcpy(data.data() + uoff, p, n);
            return static_cast<int>(n);
        }
    };

    // 1. Many small sequential writes coalesce into 1 underlying write on flush.
    {
        FakeSink sink;
        ws::WriteBuffer wb(true, 4096);
        std::string expected;
        for (int i = 0; i < 64; ++i) {
            std::string chunk = "line-" + std::to_string(i) + "\n";
            size_t out = 0;
            expect_eq(wb.write(sink, chunk.data(), chunk.size(), false, 0, &out), 0, "small write ok");
            expect_eq(out, chunk.size(), "small write reports full byte count");
            expected += chunk;
        }
        expect(wb.dirty(), "buffer dirty before flush");
        expect_eq(sink.write_calls, 0, "zero syscalls while fitting in buffer");
        expect_eq(wb.flush(sink), 0, "flush ok");
        expect(!wb.dirty(), "clean after flush");
        expect_eq(sink.write_calls, 1, "64 small writes coalesced into 1 syscall");
        expect(sink.data == expected, "byte-identical flushed payload");
    }

    // 2. Buffer overflow flushes automatically and handles large writes directly.
    {
        FakeSink sink;
        ws::WriteBuffer wb(true, 64);
        std::string a(40, 'a'), b(40, 'b'), big(128, 'c');
        size_t out = 0;
        expect_eq(wb.write(sink, a.data(), a.size(), false, 0, &out), 0, "write a");
        expect_eq(sink.write_calls, 0, "a buffered");
        expect_eq(wb.write(sink, b.data(), b.size(), false, 0, &out), 0, "write b triggers flush of a");
        expect_eq(sink.write_calls, 1, "a flushed before buffering b");
        expect_eq(wb.write(sink, big.data(), big.size(), false, 0, &out), 0, "big write flushes b and writes directly");
        expect_eq(sink.write_calls, 3, "b flushed + big written directly");
        expect(!wb.dirty(), "clean after direct big write");
        expect(sink.data == a + b + big, "byte-identical combined payload");
    }

    // 3. Contiguous overlapped pwrites coalesce; non-contiguous offset flushes first.
    {
        FakeSink sink;
        ws::WriteBuffer wb(true, 1024);
        size_t out = 0;
        expect_eq(wb.write(sink, "hello ", 6, true, 10, &out), 0, "pwrite 1");
        expect_eq(wb.write(sink, "world", 5, true, 16, &out), 0, "contiguous pwrite 2");
        expect_eq(sink.pwrite_calls, 0, "contiguous pwrites buffered together");
        expect_eq(wb.write(sink, "XYZ", 3, true, 2, &out), 0, "discontiguous pwrite flushes previous");
        expect_eq(sink.pwrite_calls, 1, "previous range flushed in 1 pwrite");
        expect_eq(wb.flush(sink), 0, "final flush");
        expect_eq(sink.pwrite_calls, 2, "second range flushed in 1 pwrite");
        expect(sink.data.substr(2, 3) == "XYZ" && sink.data.substr(10, 11) == "hello world",
               "positioned writes landed at exact offsets");
    }

    // 4. Write-through (disabled buffering) writes immediately with zero buffering.
    {
        FakeSink sink;
        ws::WriteBuffer wb(false, 4096);
        size_t out = 0;
        expect_eq(wb.write(sink, "abc", 3, false, 0, &out), 0, "unbuffered write 1");
        expect_eq(wb.write(sink, "def", 3, false, 0, &out), 0, "unbuffered write 2");
        expect(!wb.dirty(), "unbuffered never dirty");
        expect_eq(sink.write_calls, 2, "unbuffered issues 1 syscall per write");
        expect(sink.data == "abcdef", "unbuffered payload exact");
    }

    // 5. Short-write retry loop and error propagation.
    {
        FakeSink sink;
        sink.max_chunk = 5;
        ws::WriteBuffer wb(true, 1024);
        std::string payload = "0123456789abcdef";
        size_t out = 0;
        expect_eq(wb.write(sink, payload.data(), payload.size(), false, 0, &out), 0, "buffer short-write payload");
        expect_eq(wb.flush(sink), 0, "flush retries short writes to completion");
        expect_eq(sink.write_calls, 4, "16 bytes in 5-byte chunks = 4 writes");
        expect(sink.data == payload, "short-write payload intact");
    }
    {
        FakeSink sink;
        sink.fail_after_calls = 0;
        ws::WriteBuffer wb(true, 1024);
        size_t out = 0;
        expect_eq(wb.write(sink, "abc", 3, false, 0, &out), 0, "buffered before error");
        int rc = wb.flush(sink);
        expect(rc < 0 && ws::sce_err_to_win32(rc) == ws::kErrDiskFull, "flush propagates ENOSPC");
    }
}

void test_stat_cache_and_fast_paths() {
    // 1. Key normalization.
    expect(ws::normalize_path_key("UX0:data\\Save1//Slot.sav/") == "ux0:data/save1/slot.sav",
           "normalize_path_key lowercases, converts slashes, collapses repeats");
    expect(ws::normalize_path_key("ux0:") == "ux0:/", "normalize_path_key preserves device root");
    expect(ws::normalize_path_key("ux0:/") == "ux0:/", "normalize_path_key keeps ux0:/");

    // 2. Generation-checked inserts, commits, tree invalidation, and bounded size.
    {
        ws::StatCache cache(4);
        const uint64_t g0 = cache.generation();
        ws::CachedStat st;
        st.kind = ws::CachedPathKind::File;
        st.size = 1234;
        st.write_time = 9999;
        st.has_attrs = true;
        expect(cache.put_stat_if_unchanged(g0, "ux0:data/save1/slot.sav", st), "put_stat succeeds at current gen");
        ws::CachedStat out;
        expect(cache.get("UX0:DATA/SAVE1/SLOT.SAV", out) && out.kind == ws::CachedPathKind::File &&
                   out.size == 1234 && out.has_attrs,
               "stat cache lookup is case-insensitive and returns full attrs");

        // Concurrent mutation invalidates path and bumps generation so an in-flight probe cannot poison it.
        const uint64_t g_stale_probe = cache.generation();
        const uint64_t g_mut = cache.invalidate("ux0:data/save1/slot.sav");
        expect(!cache.get("ux0:data/save1/slot.sav", out), "invalidate evicts path");
        expect(cache.commit_kind(g_mut, "ux0:data/save1/slot.sav", ws::CachedPathKind::File),
               "commit_kind succeeds at post-invalidate gen");
        expect(cache.get("ux0:data/save1/slot.sav", out) && out.kind == ws::CachedPathKind::File && !out.has_attrs,
               "commit_kind(File) sets has_attrs=false so GetFileAttributesExW still refreshes timestamps");

        ws::CachedStat stale_miss;
        stale_miss.kind = ws::CachedPathKind::Missing;
        stale_miss.has_attrs = true;
        expect(!cache.put_stat_if_unchanged(g_stale_probe, "ux0:data/save1/slot.sav", stale_miss),
               "stale pre-mutation probe rejected");
        expect(!cache.put_stat_if_unchanged(g_mut, "ux0:data/save1/slot.sav", stale_miss),
               "mid-mutation probe rejected after commit_kind advances generation");
        expect(cache.is_known_file("ux0:data/save1/slot.sav"), "committed file entry remains intact");

        // Tree invalidation removes dir + descendants while preserving siblings.
        const uint64_t g1 = cache.generation();
        ws::CachedStat dir_st;
        dir_st.kind = ws::CachedPathKind::Dir;
        dir_st.has_attrs = true;
        cache.put_stat_if_unchanged(g1, "ux0:data/save1", dir_st);
        cache.put_stat_if_unchanged(g1, "ux0:data/save2/slot.sav", st);
        cache.invalidate_tree("ux0:data/save1");
        expect(!cache.get("ux0:data/save1", out), "invalidate_tree removes dir");
        expect(!cache.get("ux0:data/save1/slot.sav", out), "invalidate_tree removes descendant");
        expect(cache.is_known_file("ux0:data/save2/slot.sav"), "invalidate_tree keeps sibling dir");

        // Bounded capacity clears cleanly on overflow.
        const uint64_t g2 = cache.generation();
        cache.put_stat_if_unchanged(g2, "ux0:data/a", st);
        cache.put_stat_if_unchanged(g2, "ux0:data/b", st);
        cache.put_stat_if_unchanged(g2, "ux0:data/c", st);
        cache.put_stat_if_unchanged(g2, "ux0:data/d", st);
        expect(cache.size() <= 4, "stat cache stays within capacity bound");
    }

    // 3. replace_file with known_target_file + known_repl_file skips both upfront stats while
    //    keeping crash-safe parking and exact Win32 error rollback on unexpected ENOENT.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        fs.add_file("ux0:data/repl", "new");
        fs.reset_counts();
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/repl", "", nullptr, true, true), 0u,
                  "known-file replace succeeds");
        expect_eq(fs.stat_calls, 0, "known-file replace issues 0 stat calls");
        expect_eq(fs.rename_calls, 2, "known-file replace still uses crash-safe 2-rename parking");
        expect_eq(fs.remove_calls, 1, "known-file replace removes parked file");
        expect(fs.data("ux0:data/save") == "new" && !fs.has("ux0:data/repl"), "known-file replace installed new data");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/repl", "new");
        expect_eq(ws::replace_file(fs, "ux0:data/missing", "ux0:data/repl", "", nullptr, true, true), 2u,
                  "stale known_target_file ENOENT maps to ERROR_FILE_NOT_FOUND");
        expect(fs.data("ux0:data/repl") == "new", "stale known_target_file keeps repl untouched");
    }
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/save", "old");
        expect_eq(ws::replace_file(fs, "ux0:data/save", "ux0:data/missing_repl", "", nullptr, true, true), 2u,
                  "stale known_repl_file ENOENT rolls back target and returns ERROR_FILE_NOT_FOUND");
        expect(fs.data("ux0:data/save") == "old" && fs.count() == size_t(2),
               "stale known_repl_file restores target with no leftover aside");
    }

    // 4. move_file overwrite and delete_file with known-file hints issue 0 stat calls.
    {
        FakeFs fs;
        fs.add_dir("ux0:data");
        fs.add_file("ux0:data/a", "new");
        fs.add_file("ux0:data/b", "old");
        fs.reset_counts();
        expect_eq(ws::move_file(fs, "ux0:data/a", "ux0:data/b", ws::kMoveFileReplaceExisting, nullptr, true, true), 0u,
                  "known-file move overwrite succeeds");
        expect_eq(fs.stat_calls, 0, "known-file move overwrite issues 0 stat calls");
        expect(fs.data("ux0:data/b") == "new" && !fs.has("ux0:data/a"), "known-file move overwrite result");

        fs.reset_counts();
        expect_eq(ws::delete_file(fs, "ux0:data/b", true, true), 0u, "known-file delete succeeds");
        expect_eq(fs.stat_calls, 0, "known-file delete issues 0 stat calls");
        expect(!fs.has("ux0:data/b"), "known-file delete removed file");
    }
}

}  // namespace

int main() {
    test_wildcards();
    test_split_find_path();
    test_status_mapping();
    test_filetime();
    test_pack_dir_info();
    test_move();
    test_replace();
    test_recover_replace_leftovers();
    test_clean_replace_dir_tracker();
    test_write_buffer();
    test_stat_cache_and_fast_paths();
    if (failed) {
        std::fprintf(stderr, "%d check(s) failed\n", failed);
        return 1;
    }
    std::printf("win32 shim logic: all checks passed\n");
    return 0;
}
