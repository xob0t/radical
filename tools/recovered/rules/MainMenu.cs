using Mono.Cecil.Cil;
using Repairs;

// Repairs to Rewind's Assembly-CSharp beyond the T2D port's rules, in the port's rule style (tools/downgrade/repairs
// in t2d-no-fate-vita, docs/repairs.md there), written from the native code read with tools/recovered/disasm.py.
static partial class Rules
{
    // MainMenu.addFullScreenOption(font, left, top), a silent error (no marker of its own). With FULL_SCREEN the
    // native code (0x1804E7BF0) tests Main.stageRef.getDisplayState() against StageDisplayState.NORMAL with an inlined
    // String.Equals, and every exit of that compare, before it picks the setting's start value, does
    // `add ebx, 0x10; mov edi, ebx`: _top + 16 is both the row's y (addSetting's fifth argument, edi) and the return
    // value (eax = ebx). The three copies are at 0x1804E7DB0 (the strings are the same object), 0x1804E7DA4 (one is
    // null, or the lengths differ) and 0x1804E7D67 (the characters compared). Rewind kept only the last, on the
    // character-compare path, so on the other two V13 stays 0: the row is drawn at y 0 and 0 is returned, and
    // MainMenu.showOptions and Game.pause place the rows after it from 0, over the title and each other. The store
    // moves to before the compare, where it holds on every path (nothing in the compare writes _top or V13). The
    // inlined compare's own markers go by the family.
    static void MainMenuAddFullScreenOption(Engine e)
    {
        MethodRepair m = e.Method("com.bitmapbureau.terminator.apps.MainMenu::addFullScreenOption(BmpFont,Int32,Int32)", "b519b43d");
        m.Anchor(new[] { "ldarg.2", "ldc.i4.s 16", "add", "stloc.s V_13" }, 0, "b709f0b7").With(il => { });
        m.Anchor(new[] { "ldsfld com.twissgreen.engine.display.StageDisplayState::NORMAL", "stloc.s V_7" }, 0, "bbcdcbc0")
            .With(il => il.Ldsfld("com.twissgreen.engine.display.StageDisplayState::NORMAL").Stloc(7)
                          .Arg(2).I4(16).Op(OpCodes.Add).Stloc(13));
        m.Families();
    }
}
