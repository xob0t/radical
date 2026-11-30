using System.Collections.Generic;
using UnityEngine;

// The keyboard for InControl's KeyBindingSource (InControl.cs): InControl's Key values, each with the name InControl
// gives it and the Unity KeyCodes it reads. The game turns binding names into glyphs
// (MainMenu.parseBindingButtonsForAction compares their upper-case form with "UP ARROW", "LEFT SHIFT", "PAD ENTER",
// ...), so the names are InControl's own (UnityKeyboardProvider, its Windows names). Command reads LeftCommand and
// RightCommand (Unity's LeftMeta and RightMeta); Tilde, Percent, the curly brackets and Pipe have no KeyCode and read
// nothing. The PS Vita has no keyboard: Input.GetKey answers false there. Adapted from the T2D port's
// tools/downgrade/compat/Keys.cs (t2d-no-fate-vita, MIT; see InControl.cs).
namespace InControl
{
    internal static class KeyTable
    {
        sealed class Entry
        {
            public readonly string Name;
            public readonly KeyCode[] Codes;

            public Entry(string name, params KeyCode[] codes)
            {
                Name = name;
                Codes = codes;
            }
        }

        // Modifier keys, which a listener takes as keys of their own only when asked to
        // (BindingListenOptions.IncludeModifiersAsFirstClassKeys).
        static readonly HashSet<Key> Modifiers = new HashSet<Key>
        {
            Key.Shift, Key.Alt, Key.Command, Key.Control,
            Key.LeftShift, Key.LeftAlt, Key.LeftCommand, Key.LeftControl,
            Key.RightShift, Key.RightAlt, Key.RightCommand, Key.RightControl,
        };

        static readonly Dictionary<Key, Entry> table = new Dictionary<Key, Entry>
        {
            { Key.None, new Entry("None", KeyCode.None) },
            { Key.Shift, new Entry("Shift", KeyCode.LeftShift, KeyCode.RightShift) },
            { Key.Alt, new Entry("Alt", KeyCode.LeftAlt, KeyCode.RightAlt) },
            { Key.Command, new Entry("Command", KeyCode.LeftCommand, KeyCode.RightCommand) },
            { Key.Control, new Entry("Control", KeyCode.LeftControl, KeyCode.RightControl) },
            { Key.LeftShift, new Entry("Left Shift", KeyCode.LeftShift) },
            { Key.LeftAlt, new Entry("Left Alt", KeyCode.LeftAlt) },
            { Key.LeftCommand, new Entry("Left Command", KeyCode.LeftCommand) },
            { Key.LeftControl, new Entry("Left Control", KeyCode.LeftControl) },
            { Key.RightShift, new Entry("Right Shift", KeyCode.RightShift) },
            { Key.RightAlt, new Entry("Right Alt", KeyCode.RightAlt) },
            { Key.RightCommand, new Entry("Right Command", KeyCode.RightCommand) },
            { Key.RightControl, new Entry("Right Control", KeyCode.RightControl) },
            { Key.Escape, new Entry("Escape", KeyCode.Escape) },
            { Key.F1, new Entry("F1", KeyCode.F1) },
            { Key.F2, new Entry("F2", KeyCode.F2) },
            { Key.F3, new Entry("F3", KeyCode.F3) },
            { Key.F4, new Entry("F4", KeyCode.F4) },
            { Key.F5, new Entry("F5", KeyCode.F5) },
            { Key.F6, new Entry("F6", KeyCode.F6) },
            { Key.F7, new Entry("F7", KeyCode.F7) },
            { Key.F8, new Entry("F8", KeyCode.F8) },
            { Key.F9, new Entry("F9", KeyCode.F9) },
            { Key.F10, new Entry("F10", KeyCode.F10) },
            { Key.F11, new Entry("F11", KeyCode.F11) },
            { Key.F12, new Entry("F12", KeyCode.F12) },
            { Key.Key0, new Entry("Num 0", KeyCode.Alpha0) },
            { Key.Key1, new Entry("Num 1", KeyCode.Alpha1) },
            { Key.Key2, new Entry("Num 2", KeyCode.Alpha2) },
            { Key.Key3, new Entry("Num 3", KeyCode.Alpha3) },
            { Key.Key4, new Entry("Num 4", KeyCode.Alpha4) },
            { Key.Key5, new Entry("Num 5", KeyCode.Alpha5) },
            { Key.Key6, new Entry("Num 6", KeyCode.Alpha6) },
            { Key.Key7, new Entry("Num 7", KeyCode.Alpha7) },
            { Key.Key8, new Entry("Num 8", KeyCode.Alpha8) },
            { Key.Key9, new Entry("Num 9", KeyCode.Alpha9) },
            { Key.A, new Entry("A", KeyCode.A) },
            { Key.B, new Entry("B", KeyCode.B) },
            { Key.C, new Entry("C", KeyCode.C) },
            { Key.D, new Entry("D", KeyCode.D) },
            { Key.E, new Entry("E", KeyCode.E) },
            { Key.F, new Entry("F", KeyCode.F) },
            { Key.G, new Entry("G", KeyCode.G) },
            { Key.H, new Entry("H", KeyCode.H) },
            { Key.I, new Entry("I", KeyCode.I) },
            { Key.J, new Entry("J", KeyCode.J) },
            { Key.K, new Entry("K", KeyCode.K) },
            { Key.L, new Entry("L", KeyCode.L) },
            { Key.M, new Entry("M", KeyCode.M) },
            { Key.N, new Entry("N", KeyCode.N) },
            { Key.O, new Entry("O", KeyCode.O) },
            { Key.P, new Entry("P", KeyCode.P) },
            { Key.Q, new Entry("Q", KeyCode.Q) },
            { Key.R, new Entry("R", KeyCode.R) },
            { Key.S, new Entry("S", KeyCode.S) },
            { Key.T, new Entry("T", KeyCode.T) },
            { Key.U, new Entry("U", KeyCode.U) },
            { Key.V, new Entry("V", KeyCode.V) },
            { Key.W, new Entry("W", KeyCode.W) },
            { Key.X, new Entry("X", KeyCode.X) },
            { Key.Y, new Entry("Y", KeyCode.Y) },
            { Key.Z, new Entry("Z", KeyCode.Z) },
            { Key.Backquote, new Entry("Backquote", KeyCode.BackQuote) },
            { Key.Minus, new Entry("Minus", KeyCode.Minus) },
            { Key.Equals, new Entry("Equals", KeyCode.Equals) },
            { Key.Backspace, new Entry("Backspace", KeyCode.Backspace) },
            { Key.Tab, new Entry("Tab", KeyCode.Tab) },
            { Key.LeftBracket, new Entry("Left Bracket", KeyCode.LeftBracket) },
            { Key.RightBracket, new Entry("Right Bracket", KeyCode.RightBracket) },
            { Key.Backslash, new Entry("Backslash", KeyCode.Backslash) },
            { Key.Semicolon, new Entry("Semicolon", KeyCode.Semicolon) },
            { Key.Quote, new Entry("Quote", KeyCode.Quote) },
            { Key.Return, new Entry("Return", KeyCode.Return) },
            { Key.Comma, new Entry("Comma", KeyCode.Comma) },
            { Key.Period, new Entry("Period", KeyCode.Period) },
            { Key.Slash, new Entry("Slash", KeyCode.Slash) },
            { Key.Space, new Entry("Space", KeyCode.Space) },
            { Key.Insert, new Entry("Insert", KeyCode.Insert) },
            { Key.Delete, new Entry("Delete", KeyCode.Delete) },
            { Key.Home, new Entry("Home", KeyCode.Home) },
            { Key.End, new Entry("End", KeyCode.End) },
            { Key.PageUp, new Entry("PageUp", KeyCode.PageUp) },
            { Key.PageDown, new Entry("PageDown", KeyCode.PageDown) },
            { Key.LeftArrow, new Entry("Left Arrow", KeyCode.LeftArrow) },
            { Key.RightArrow, new Entry("Right Arrow", KeyCode.RightArrow) },
            { Key.UpArrow, new Entry("Up Arrow", KeyCode.UpArrow) },
            { Key.DownArrow, new Entry("Down Arrow", KeyCode.DownArrow) },
            { Key.Pad0, new Entry("Pad 0", KeyCode.Keypad0) },
            { Key.Pad1, new Entry("Pad 1", KeyCode.Keypad1) },
            { Key.Pad2, new Entry("Pad 2", KeyCode.Keypad2) },
            { Key.Pad3, new Entry("Pad 3", KeyCode.Keypad3) },
            { Key.Pad4, new Entry("Pad 4", KeyCode.Keypad4) },
            { Key.Pad5, new Entry("Pad 5", KeyCode.Keypad5) },
            { Key.Pad6, new Entry("Pad 6", KeyCode.Keypad6) },
            { Key.Pad7, new Entry("Pad 7", KeyCode.Keypad7) },
            { Key.Pad8, new Entry("Pad 8", KeyCode.Keypad8) },
            { Key.Pad9, new Entry("Pad 9", KeyCode.Keypad9) },
            { Key.Numlock, new Entry("Numlock", KeyCode.Numlock) },
            { Key.PadDivide, new Entry("Pad Divide", KeyCode.KeypadDivide) },
            { Key.PadMultiply, new Entry("Pad Multiply", KeyCode.KeypadMultiply) },
            { Key.PadMinus, new Entry("Pad Minus", KeyCode.KeypadMinus) },
            { Key.PadPlus, new Entry("Pad Plus", KeyCode.KeypadPlus) },
            { Key.PadEnter, new Entry("Pad Enter", KeyCode.KeypadEnter) },
            { Key.PadPeriod, new Entry("Pad Period", KeyCode.KeypadPeriod) },
            { Key.Clear, new Entry("Clear", KeyCode.Clear) },
            { Key.PadEquals, new Entry("Pad Equals", KeyCode.KeypadEquals) },
            { Key.F13, new Entry("F13", KeyCode.F13) },
            { Key.F14, new Entry("F14", KeyCode.F14) },
            { Key.F15, new Entry("F15", KeyCode.F15) },
            { Key.AltGr, new Entry("Alt Graphic", KeyCode.AltGr) },
            { Key.CapsLock, new Entry("Caps Lock", KeyCode.CapsLock) },
            { Key.ExclamationMark, new Entry("Exclamation", KeyCode.Exclaim) },
            { Key.Tilde, new Entry("Tilde", KeyCode.None) },
            { Key.At, new Entry("At", KeyCode.At) },
            { Key.Hash, new Entry("Hash", KeyCode.Hash) },
            { Key.Dollar, new Entry("Dollar", KeyCode.Dollar) },
            { Key.Percent, new Entry("Percent", KeyCode.None) },
            { Key.Caret, new Entry("Caret", KeyCode.Caret) },
            { Key.Ampersand, new Entry("Ampersand", KeyCode.Ampersand) },
            { Key.Asterisk, new Entry("Asterisk", KeyCode.Asterisk) },
            { Key.LeftParen, new Entry("Left Paren", KeyCode.LeftParen) },
            { Key.RightParen, new Entry("Right Paren", KeyCode.RightParen) },
            { Key.Underscore, new Entry("Underscore", KeyCode.Underscore) },
            { Key.Plus, new Entry("Plus", KeyCode.Plus) },
            { Key.LeftBrace, new Entry("LeftBrace", KeyCode.None) },
            { Key.RightBrace, new Entry("RightBrace", KeyCode.None) },
            { Key.Pipe, new Entry("Pipe", KeyCode.None) },
            { Key.Colon, new Entry("Colon", KeyCode.Colon) },
            { Key.DoubleQuote, new Entry("Double Quote", KeyCode.DoubleQuote) },
            { Key.LessThan, new Entry("Less Than", KeyCode.Less) },
            { Key.GreaterThan, new Entry("Greater Than", KeyCode.Greater) },
            { Key.QuestionMark, new Entry("Question Mark", KeyCode.Question) },
        };

        static Entry Find(Key key)
        {
            Entry entry;
            return table.TryGetValue(key, out entry) ? entry : null;
        }

        public static string Name(Key key)
        {
            Entry entry = Find(key);
            return entry == null ? key.ToString() : entry.Name;
        }

        public static bool IsHeld(Key key)
        {
            Entry entry = Find(key);
            if (entry == null || key == Key.None) return false;
            foreach (KeyCode code in entry.Codes)
                if (Input.GetKey(code)) return true;
            return false;
        }

        // The key that went down since the last tick, for rebinding; None when there is none, and on the first tick asked
        // (a key held when the listening started, such as the one that chose the menu item, doesn't count). By tick, not
        // Input.GetKeyDown: the game updates its input from FixedUpdate, which runs zero or more times a frame. The
        // combined modifiers (Shift, Alt, ...) are never offered: their left and right keys are.
        static HashSet<Key> held = new HashSet<Key>();
        static ulong heldTick;

        public static Key PressedNow(ulong tick, bool modifiersAsKeys)
        {
            var now = new HashSet<Key>();
            Key found = Key.None;
            foreach (KeyValuePair<Key, Entry> pair in table)
            {
                Key key = pair.Key;
                if (key == Key.None || key == Key.Shift || key == Key.Alt ||
                    key == Key.Command || key == Key.Control)
                    continue;
                if (!modifiersAsKeys && Modifiers.Contains(key)) continue;
                if (!IsHeld(key)) continue;
                now.Add(key);
                if (found == Key.None && !held.Contains(key)) found = key;
            }
            bool consecutive = heldTick + 1 == tick;
            held = now;
            heldTick = tick;
            return consecutive ? found : Key.None;
        }

        // A one-key array, for the game's keyboard bindings (new Key[] { key }): repairs of the game's
        // PlayerActions..ctor and CreateWithKeyboardBindings can pass Rewind's constant here.
        public static Key[] One(int key)
        {
            return new[] { (Key)key };
        }
    }
}
