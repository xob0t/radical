// The run's distinct managed exceptions (scripting/exception_table.h):
// - the same method, type, message and stack is one record whatever the context (asset file, path id) says, and the
//   first occurrence's context stays;
// - exceptions without a managed stack (dn2cpp) stay apart by the method they left;
// - two methods behind the same entry-point label (two AnimationEvent handlers) are two records;
// - without a method, the context tells records apart;
// - 10,000 occurrences from 10,000 assets are one record.
#include <cstdio>
#include <string>

#include "scripting/exception_table.h"
#include "test_runner.h"

namespace {

using radical::managed::ExceptionTable;

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

}  // namespace

RADICAL_TEST_MAIN() {
    const std::string nre = "System.NullReferenceException: Object reference not set to an instance of an object.";
    int deserialize = 0, hit = 0, step = 0;  // stand-ins for three MethodInfos
    {
        ExceptionTable t;
        bool is_new = false;
        t.add(&deserialize, "Item.OnAfterDeserialize", nre, "", "OnAfterDeserialize (sharedassets1 path 10)", "load", &is_new);
        expect(is_new, "the first occurrence is new");
        for (int i = 0; i < 10000; i++)
            t.add(&deserialize, "Item.OnAfterDeserialize", nre, "",
                  "OnAfterDeserialize (sharedassets1 path " + std::to_string(11 + i) + ")", "load", &is_new);
        expect(!is_new && t.records().size() == 1, "10,000 more from other assets: still one record");
        expect(t.records()[0].count == 10001, "the record counts them all");
        expect(t.records()[0].first_where == "OnAfterDeserialize (sharedassets1 path 10)",
               "the first occurrence's context stays");
        expect(t.records()[0].method == "Item.OnAfterDeserialize", "the record names the method");
    }
    {
        ExceptionTable t;
        t.add(&hit, "Player.OnHit", nre, "", "AnimationEvent", "Update", nullptr);
        t.add(&step, "Player.OnStep", nre, "", "AnimationEvent", "Update", nullptr);
        expect(t.records().size() == 2, "two AnimationEvent methods with no stack are two records");
        t.add(&hit, "Player.OnHit", nre, "", "AnimationEvent", "Update", nullptr);
        expect(t.records().size() == 2 && t.records()[0].count == 2, "the same method again counts on its record");
        t.add(&hit, "Player.OnHit", "System.InvalidOperationException: x", "", "AnimationEvent", "Update", nullptr);
        expect(t.records().size() == 3, "another type or message from the same method is a new record");
        t.add(&hit, "Player.OnHit", nre, "  at Player.OnHit ()", "AnimationEvent", "Update", nullptr);
        expect(t.records().size() == 4, "another stack is a new record");
    }
    {
        ExceptionTable t;
        t.add(nullptr, "", nre, "", "delegate A", "Update", nullptr);
        t.add(nullptr, "", nre, "", "delegate B", "Update", nullptr);
        t.add(nullptr, "", nre, "", "delegate A", "Update", nullptr);
        expect(t.records().size() == 2 && t.records()[0].count == 2, "without a method the context keys the record");
    }
    {
        ExceptionTable t;
        expect(!t.increment_if_present(&hit, "Update", nre.c_str(), ""),
               "increment_if_present returns false before first insert");
        t.add(&hit, "Player.OnHit", nre, "", "Update", "Update", nullptr);
        expect(t.increment_if_present(&hit, "LateUpdate", nre.c_str(), ""),
               "increment_if_present matches existing record by method+text+trace");
        expect(t.records().size() == 1 && t.records()[0].count == 2 && t.records()[0].first_where == "Update",
               "increment_if_present increments count and preserves first_where");
        expect(!t.increment_if_present(&hit, "Update", nre.c_str(), "  at Other()"),
               "increment_if_present rejects distinct stack trace");
    }
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
