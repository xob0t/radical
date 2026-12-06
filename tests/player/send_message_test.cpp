// GameObject.SendMessage and MonoBehaviour.OnCancellationTokenCreated (bindings/core.cpp, player::send_message), the
// parts that need no managed runtime: SendMessage reaches no inactive GameObject and reports a missing receiver once
// per name; OnCancellationTokenCreated marks the script so its destroy cancels the token (MonoBehaviour.RaiseCancellation,
// which tests/dn2cpp/native_invokers_test.py checks a dn2cpp build can call). Headless.
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

#include "core/log.h"
#include "core/object.h"
#include "core/profile.h"
#include "player/player.h"
#include "scripting/icalls.h"

using namespace radical;

namespace {

int g_failures = 0;

void expect(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_failures++;
}

int count_lines(const std::string& text, const std::string& needle) {
    int n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1)) n++;
    return n;
}

}  // namespace

int main() {
    profile::set_main_thread();  // the late-token raise runs on the main thread only
    log_open("send_message_test.log");
    auto* go = new GameObject();
    go->name = "Target";
    go->add_component(new Transform());

    expect(!player::send_message(go, "OnHit", nullptr, 0), "a GameObject with no scripts receives nothing");
    expect(!player::send_message(go, "OnHit", nullptr, 0), "twice");
    expect(!player::send_message(go, "OnQuiet", nullptr, 1), "DontRequireReceiver: nothing received, nothing logged");
    go->set_active_self(false);
    expect(!player::send_message(go, "OnHit", nullptr, 1), "an inactive GameObject receives nothing");
    expect(!player::send_message(go, "OnHit", nullptr, 0), "and with RequireReceiver says so");
    expect(!player::send_message(nullptr, "OnHit", nullptr, 1), "no GameObject: nothing");
    log_flush();
    std::ifstream in("send_message_test.log");
    std::stringstream text;
    text << in.rdbuf();
    expect(count_lines(text.str(), "SendMessage OnHit has no receiver!") == 3,
           "RequireReceiver with no receiver logs Unity's error every time, an inactive target's too");
    expect(count_lines(text.str(), "SendMessage OnQuiet") == 0, "DontRequireReceiver logs nothing");

    for (const char* family : {"UnityEngine.GameObject::BroadcastMessage_Injected", "UnityEngine.GameObject::SendMessageUpwards_Injected",
                               "UnityEngine.Component::SendMessage_Injected", "UnityEngine.Component::BroadcastMessage_Injected",
                               "UnityEngine.Component::SendMessageUpwards_Injected"}) {
        const std::string sig = std::string(family) +
                                "(System.IntPtr,UnityEngine.Bindings.ManagedSpanWrapper&,System.Object,UnityEngine.SendMessageOptions)";
        expect(icalls::registered_for_test(sig.c_str()) != nullptr, family);
    }

    // The choice of method, by class level (most derived first).
    using player::MessageLevel;
    using player::MessagePick;
    MessagePick pick;
    auto lv = [](bool none, bool one, bool fits) {
        MessageLevel l;
        l.parameterless = none;
        l.one_parameter = one;
        l.one_parameter_fits = fits;
        return l;
    };
    expect(player::pick_message_receiver({lv(false, true, true)}, false, &pick) == 0 && pick == MessagePick::RequiresOne,
           "null means no argument: a one-parameter method isn't called (Unity's 'requires 1' error)");
    expect(player::pick_message_receiver({lv(true, true, false)}, false, &pick) == 0 && pick == MessagePick::Parameterless,
           "null: the parameterless overload");
    expect(player::pick_message_receiver({lv(true, true, true)}, true, &pick) == 0 && pick == MessagePick::WithValue,
           "a value: the one-parameter method it fits");
    expect(player::pick_message_receiver({lv(true, true, false)}, true, &pick) == 0 && pick == MessagePick::Parameterless,
           "a value that fits no parameter: the parameterless method, the value ignored");
    expect(player::pick_message_receiver({lv(false, false, false), lv(false, true, true)}, true, &pick) == 1 &&
               pick == MessagePick::WithValue,
           "a level without the name defers to its base");
    expect(player::pick_message_receiver({lv(true, false, false), lv(false, true, true)}, true, &pick) == 0 &&
               pick == MessagePick::Parameterless,
           "the most derived level with the name decides, even over a base method the value fits");
    expect(player::pick_message_receiver({lv(false, false, false)}, true, &pick) == -1 && pick == MessagePick::None,
           "no level has the name: nothing");

    auto created = reinterpret_cast<void (*)(intptr_t)>(
        icalls::registered_for_test("UnityEngine.MonoBehaviour::OnCancellationTokenCreated_Injected(System.IntPtr)"));
    expect(created != nullptr, "MonoBehaviour.OnCancellationTokenCreated is registered");
    auto* mb = new MonoBehaviour();
    expect(!mb->cancellation_token_created.load(), "a script has no destroy token until one is asked for");
    if (created) created(reinterpret_cast<intptr_t>(mb));
    expect(mb->cancellation_token_created.load(), "OnCancellationTokenCreated marks the script for RaiseCancellation on destroy");
    // A token first asked for after the destroy raised the script's (OnDestroy, a cancel callback): not left pending.
    auto* late = new MonoBehaviour();
    late->destroying = true;
    late->cancellation_raised = true;
    if (created) created(reinterpret_cast<intptr_t>(late));
    expect(!late->cancellation_token_created.load(), "a token asked for after the destroy raised it is raised at once");

    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
