// UnityEngine.LowLevel.PlayerLoop: the default system tree, GetCurrentPlayerLoop/SetPlayerLoop, and the
// managed systems a game inserts (PlayerLoopSystem.updateDelegate), run at their places in Radical's frame.
//
// Radical's frame loop (player.cpp) is not driven by the tree: it keeps its own fixed order and, at the points where
// its phases stand for Unity's native systems, calls run_to(<that system>). run_to runs every managed system that
// lies, in the tree's depth-first order, between the last point reached and that system. So a delegate inserted
// before PreLateUpdate.ScriptRunBehaviourLateUpdate runs before Radical sends LateUpdate, one appended to
// PostLateUpdate runs at end_frame(), and the FixedUpdate subtree's delegates run once per fixed step.
//
// Native systems are told apart by their updateFunction, which (as in Unity) is an opaque native pointer: each of
// Radical's default systems gets its own. A system the game removed is skipped; Radical still runs its own phase.
// A SetPlayerLoop made during a frame takes effect at the next frame's start.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace radical::player_loop {

// The native systems Radical's frame loop stands at, in the default tree's order.
enum class Native {
    WaitForLastPresentationAndUpdateTime,  // TimeUpdate: the frame's time
    UpdateInputManager,                    // EarlyUpdate: input latched for the frame
    ScriptRunDelayedStartupFrame,          // EarlyUpdate: Start
    PhysicsResetInterpolatedTransformPosition,  // EarlyUpdate: restore fixed 3D poses
    FixedUpdateGroup,                      // FixedUpdate (the top-level system, looped once per fixed step)
    ScriptRunBehaviourFixedUpdate,         // FixedUpdate: FixedUpdate messages
    PhysicsFixedUpdate,                    // FixedUpdate: opt-in 3D physics
    Physics2DFixedUpdate,                  // FixedUpdate: the 2D physics step and its messages
    ScriptRunDelayedFixedFrameRate,        // FixedUpdate: WaitForFixedUpdate coroutines
    PhysicsUpdate,                         // PreUpdate: present interpolated 3D poses
    Physics2DUpdate,                       // PreUpdate: the 2D physics step when simulationMode is Update
    AIUpdate,                              // PreUpdate: navigation before scripts
    ScriptRunBehaviourUpdate,              // Update: Update messages
    ScriptRunDelayedDynamicFrameRate,      // Update: Invoke, yield-null coroutines
    ScriptRunDelayedTasks,                 // Update: UnitySynchronizationContext tasks
    DirectorUpdate,                        // Update: PlayableDirectors
    AIUpdatePostScript,                    // PreLateUpdate: script-driven Transform changes
    DirectorUpdateAnimationBegin,          // PreLateUpdate: Animators
    LegacyAnimationUpdate,                 // PreLateUpdate: legacy Animation components
    ParticleSystemBeginUpdateAll,          // PreLateUpdate: particle systems
    ScriptRunBehaviourLateUpdate,          // PreLateUpdate: LateUpdate messages
    ScriptRunDelayedDynamicFrameRateLate,  // PostLateUpdate: the frame's last delayed calls (Start of what was turned on
                                           // after Update), after DirectorLateUpdate and the systems a game put there
    FinishFrameRendering,                  // PostLateUpdate: cameras render
    TriggerEndOfFrameCallbacks,            // PostLateUpdate: WaitForEndOfFrame coroutines
    Count
};

// Frame start: applies a SetPlayerLoop made since the last frame. `where` labels the phase ("frame 12").
void begin_frame(const std::string& where);
// Runs the managed systems up to (not including) native system `n`; nothing if `n` was already passed or removed.
void run_to(Native n);
// FixedUpdate: enter_fixed_update() runs the managed systems before the FixedUpdate group (the rest of EarlyUpdate,
// say) while Time still reads the frame's values, so call it before entering the fixed-step state. Each fixed step
// then runs the FixedUpdate subtree's managed systems (begin_fixed_step, run_to inside it, end_fixed_step); after the
// frame's steps, end_fixed_steps() moves past the subtree (skipping it with no step).
void enter_fixed_update();
void begin_fixed_step();
void end_fixed_step();
void end_fixed_steps();
// True when managed code installed any custom PlayerLoop delegate.
bool has_delegates();
// Frame end: the managed systems after the last native system Radical stood at.
void end_frame();
// Logs what the game inserted and how often each managed system ran (end of the run).
void log_summary();

// UnitySynchronizationContext.ExecuteTasks: what Update.ScriptRunDelayedTasks runs (async continuations posted to
// the main thread's SynchronizationContext).
void execute_synchronization_context_tasks();

// TEST-ONLY: sets a tree as SetPlayerLoop would (applied at the next begin_frame), without a managed runtime. Its
// managed systems call `on_run(index)` instead of a delegate. A native system is named by its group and system
// ("Update", "ScriptRunBehaviourUpdate"); fixed_group marks the FixedUpdate top-level system.
struct TestSystem {
    int32_t descendants = 0;
    bool managed = false;
    const char* group = nullptr;
    const char* system = nullptr;
    bool fixed_group = false;
};
void set_tree_for_test(const std::vector<TestSystem>& tree, void (*on_run)(size_t index));
// TEST-ONLY: calls a dn2cpp delegate's invocation list (a fake object: `header` bytes, then target, method and prev)
// as a PlayerLoop system's is called. False if an exception left it.
bool call_dn2cpp_delegate_for_test(void* del, size_t header);

}  // namespace radical::player_loop
