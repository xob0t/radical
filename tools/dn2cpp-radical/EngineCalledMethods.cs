namespace Dn2Cpp.Radical;

// The UnityEngine methods Radical's runtime looks up by name and calls through il2cpp_runtime_invoke, in the
// --preserve-list syntax ("Namespace.Type::Method"). Radical is the "native side" of these calls, so nothing in IL
// reaches them and Unity's [RequiredByNativeCode] doesn't mark all of them (Unity 6000.3's TileBase.GetTileDataNoRef,
// GetTileAnimationDataNoRef and ITilemap.SetTilemapInstance carry none). RadicalBackend roots each one that exists in
// the build and keeps its method-table row under --trim-reflection. A method missing from a build is ignored.
//
// Add an entry with the runtime code that looks it up; tests/dn2cpp/native_invokers_test.py checks a sample. (Two
// methods Radical calls by name aren't here because dn2cpp has no body for them, its own built-in types:
// System.Object::.ctor, a no-op the bridge runs as one, and System.Exception::get_StackTrace, which
// managed::exception_stack_trace skips for il2cpp_format_stack_trace when it isn't invokable.)
internal static class EngineCalledMethods
{
    internal static readonly string[] Lines =
    {
        // runtime/player/player.cpp: scene events (fire_scene_loaded_event and its siblings).
        "UnityEngine.SceneManagement.SceneManager::Internal_SceneLoaded",
        "UnityEngine.SceneManagement.SceneManager::Internal_SceneUnloaded",
        "UnityEngine.SceneManagement.SceneManager::Internal_ActiveSceneChanged",
        // runtime/player/player.cpp: AsyncOperation.completed, and isDone for a wrapper without a native operation (an
        // icall in Unity 6, which the player then reads from the operation itself).
        "UnityEngine.AsyncOperation::InvokeCompletionEvent",
        "UnityEngine.AsyncOperation::get_isDone",
        // runtime/player/player.cpp: call_enumerator_move_next / call_enumerator_current on CustomYieldInstruction
        // (WaitUntil, WaitWhile, WaitForSecondsRealtime, and game subclasses).
        "UnityEngine.CustomYieldInstruction::MoveNext",
        "UnityEngine.CustomYieldInstruction::get_Current",
        // runtime/animation/animator.cpp: make_event_object, the AnimationEvent an event receiver is passed.
        "UnityEngine.AnimationEvent::.ctor",
        // runtime/player/player.cpp: send_director_event.
        "UnityEngine.Playables.PlayableDirector::SendOnPlayableDirectorPlay",
        "UnityEngine.Playables.PlayableDirector::SendOnPlayableDirectorPause",
        "UnityEngine.Playables.PlayableDirector::SendOnPlayableDirectorStop",
        // runtime/player/player.cpp: engine_required_components ([RequireComponent] on AddComponent).
        "UnityEngine.AttributeHelperEngine::GetRequiredComponents",
        // runtime/player/player.cpp: engine init at start-up; runtime/player/player_loop.cpp: posted tasks.
        // (ClassLibraryInitializer.Init isn't listed: its UnityLogWriter.Init needs System.Console.SetOut, which dn2cpp
        // has no intrinsic for, so it can't be compiled; engine init skips it when it has no invoker.)
        "UnityEngine.UnitySynchronizationContext::InitializeSynchronizationContext",
        "UnityEngine.UnitySynchronizationContext::ExecuteTasks",
        // runtime/scripting/managed.cpp: send_log_callback (Application.logMessageReceived).
        "UnityEngine.Application::CallLogCallback",
        // runtime/render/ui.cpp: invoke_canvas_static_event.
        "UnityEngine.Canvas::SendPreWillRenderCanvases",
        "UnityEngine.Canvas::SendWillRenderCanvases",
        // runtime/bindings/tilemap.cpp: resolve_from_asset.
        "UnityEngine.Tilemaps.TileBase::GetTileDataNoRef",
        "UnityEngine.Tilemaps.TileBase::GetTileAnimationDataNoRef",
        "UnityEngine.Tilemaps.TileBase::GetTileAnimationDataRef",
        "UnityEngine.Tilemaps.ITilemap::SetTilemapInstance",
        "UnityEngine.Tilemaps.ITilemap::CreateInstanceFromTilemap",
    };
}
