using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.IO;
using System.Text;
using UnityEngine;

// InControl for T2D's recovered build: the subset of InControl's API that the game's code uses, written anew over
// Unity's Input (Pad.cs, Keys.cs), built as an assembly named InControl in place of the recovered one
// (tools/recovered/build.py, docs/recovered.md "InControl"). Adapted from the T2D port's
// tools/downgrade/compat/InControl.cs, Pad.cs and Keys.cs (t2d-no-fate-vita at 3615abb, MIT, Copyright (c) 2026
// xob0t), where the types are T2DCompat.InControl_<Name> and a rewriter sends the game's references there. Here the
// types keep InControl's own namespace and names, so Assembly-CSharp's references bind as Rewind wrote them
// (RecoveredRepairs bind checks every one). Rewind's InControl has 183 methods with gaps, and after the repairs 87
// with markers and 12 that don't compile; the game names 19 of its types and 91 of their members.
//
// The members keep InControl's names and signatures, and the fields IL2CPP inlined into the game's code are public
// fields of the same names and types: the game reads OneAxisInputControl's enabled, ownerEnabled, thisState and
// lastState itself (InControl's WasPressed and State, inlined in UnityMain.inputsStandaloneInControl), and writes
// lowerDeadZone and stateThreshold. The enums keep InControl's values, which the game's code holds as constants.
//
// What it does, as InControl does for the game:
// - InputManager.UpdateInternal (from UnityMain.FixedUpdate) advances the tick, reads the pad (Pad.cs) into its
//   InputDevice's controls, then updates every PlayerActionSet alive: each action's value is the largest of its
//   bindings' (a device control's, or 1 for a key combination held), with its dead zone and state threshold.
// - A set without a Device reads InputManager.ActiveDevice (the game's join listener); one with a Device reads it.
// - Rebinding: ListenForBindingReplacing listens as InControl's listeners do: nothing held, then a control (or key
//   combination, KeyCombo.Detect) held, then its release gives the binding; the game's OnBindingFound,
//   OnBindingAdded and OnBindingRejected run then, and OnBindingEnded at the action's next update.
// - The active device is the one with the latest input (any value past its dead zone), and a pad that comes back is
//   the same InputDevice object, its controls cleared while it was gone.
// - Save and Load use InControl's own format (PlayerActionSet.SaveData: "BIND", version 2, each action's name and
//   bindings; base64), read from Rewind's IL of InControl, so the bindings strings in a PC save load, and the other
//   way round. Unlike the port, which wrote its own text format.
// - A device binding's Name is the control's name on the device the action reads (InControl's profiles' names: "A",
//   "Left Bumper", "Cross", ...), or the control type's name ("Action1") when there is no device, as InControl's
//   DeviceBindingSource.Name gives it; the game maps both to glyphs (MainMenu.parseBindingButtonsForAction).
// Left out: mouse bindings (a saved one is read and dropped), touch, InControl's device profiles (Pad.cs has the
// two layouts Radical's pads give), vibration and light colour (they do nothing), and InputManager's native and
// XInput options (set and ignored).
namespace InControl
{
    // ---- enums: InControl's values ----

    public enum InputControlType
    {
        None = 0,
        LeftStickUp = 1, LeftStickDown = 2, LeftStickLeft = 3, LeftStickRight = 4, LeftStickButton = 5,
        RightStickUp = 6, RightStickDown = 7, RightStickLeft = 8, RightStickRight = 9, RightStickButton = 10,
        DPadUp = 11, DPadDown = 12, DPadLeft = 13, DPadRight = 14,
        LeftTrigger = 15, RightTrigger = 16, LeftBumper = 17, RightBumper = 18,
        Action1 = 19, Action2 = 20, Action3 = 21, Action4 = 22,
        Back = 100, Start = 101, Select = 102, System = 103, Options = 104, Pause = 105, Menu = 106, Share = 107,
        Home = 108, View = 109, Power = 110, Capture = 111, Assistant = 112, Plus = 113, Minus = 114, Create = 115,
        Mute = 116, Guide = 117,
        LeftSL = 261, LeftSR = 262, RightSL = 263, RightSR = 264,
        LeftStickX = 301, LeftStickY = 302, RightStickX = 303, RightStickY = 304, DPadX = 305, DPadY = 306,
    }

    public enum InputDeviceStyle
    {
        Unknown, Xbox360, XboxOne, XboxSeriesX, PlayStation2, PlayStation3, PlayStation4, PlayStation5, PlayStationVita,
        PlayStationMove, Steam, SteamDeck, AppleMFi, AmazonFireTV, NVIDIAShield, NintendoNES, NintendoSNES, Nintendo64,
        NintendoGameCube, NintendoWii, NintendoWiiU, NintendoSwitch, GoogleStadia, Vive, Oculus, Logitech, Thrustmaster,
    }

    public enum BindingSourceType { None, DeviceBindingSource, KeyBindingSource, MouseBindingSource, UnknownDeviceBindingSource }

    public enum BindingSourceRejectionType { None, DuplicateBindingOnAction, DuplicateBindingOnActionSet }

    // InControl's Key, in its order (the game's keyboard bindings are these numbers). Keys.cs maps them to KeyCodes.
    public enum Key
    {
        None, Shift, Alt, Command, Control, LeftShift, LeftAlt, LeftCommand, LeftControl, RightShift, RightAlt,
        RightCommand, RightControl, Escape, F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
        Key0, Key1, Key2, Key3, Key4, Key5, Key6, Key7, Key8, Key9,
        A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
        Backquote, Minus, Equals, Backspace, Tab, LeftBracket, RightBracket, Backslash, Semicolon, Quote, Return,
        Comma, Period, Slash, Space, Insert, Delete, Home, End, PageUp, PageDown, LeftArrow, RightArrow, UpArrow,
        DownArrow, Pad0, Pad1, Pad2, Pad3, Pad4, Pad5, Pad6, Pad7, Pad8, Pad9, Numlock, PadDivide, PadMultiply,
        PadMinus, PadPlus, PadEnter, PadPeriod, Clear, PadEquals, F13, F14, F15, AltGr, CapsLock, ExclamationMark,
        Tilde, At, Hash, Dollar, Percent, Caret, Ampersand, Asterisk, LeftParen, RightParen, Underscore, Plus,
        LeftBrace, RightBrace, Pipe, Colon, DoubleQuote, LessThan, GreaterThan, QuestionMark,
    }

    public delegate Vector2 DeadZoneFunc(float x, float y, float lowerDeadZone, float upperDeadZone);

    public struct InputControlState
    {
        public bool State;
        public float Value;
        public float RawValue;

        public void Set(float value, float threshold)
        {
            Value = value;
            State = value < -threshold || value > threshold;
        }
    }

    // ---- controls ----

    public class OneAxisInputControl
    {
        // Public: the game's code reads and writes these fields itself (inlined by IL2CPP).
        public bool enabled = true;
        public bool ownerEnabled = true;
        public InputControlState thisState;
        public InputControlState lastState;
        public float lowerDeadZone;
        public float upperDeadZone = 1f;
        public float stateThreshold;
        public bool Raw;

        InputControlState nextState;
        ulong pendingTick;
        bool clearInputState;

        public ulong UpdateTick { get; protected set; }
        public bool State { get { return enabled && ownerEnabled && thisState.State; } }
        public float Value { get { return enabled && ownerEnabled ? thisState.Value : 0f; } }
        public bool IsPressed { get { return State; } }
        public bool WasPressed { get { return enabled && ownerEnabled && thisState.State && !lastState.State; } }
        public bool WasReleased { get { return enabled && ownerEnabled && !thisState.State && lastState.State; } }
        public float LowerDeadZone { get { return lowerDeadZone; } set { lowerDeadZone = Mathf.Clamp01(value); } }
        public float UpperDeadZone { get { return upperDeadZone; } set { upperDeadZone = Mathf.Clamp01(value); } }
        public float StateThreshold { get { return stateThreshold; } set { stateThreshold = Mathf.Clamp01(value); } }

        // InControl's HasInput: any value at all after the dead zone, not only past the state threshold. A device with a
        // control that has input is the one being used (InputDevice.Update, InputManager's active device).
        internal bool HasInput { get { return enabled && ownerEnabled && Math.Abs(thisState.Value) > 1e-7f; } }

        void Prepare(ulong tick)
        {
            if (tick <= pendingTick) return;
            lastState = thisState;
            nextState = default(InputControlState);
            pendingTick = tick;
        }

        // The largest value of a tick wins, as InControl's UpdateWithValue: an action's bindings each give one.
        public void UpdateWithValue(float value, ulong tick)
        {
            Prepare(tick);
            if (Math.Abs(value) < Math.Abs(nextState.RawValue)) return;
            nextState.RawValue = value;
            nextState.Set(Raw ? value : ApplyDeadZone(value), stateThreshold);
        }

        float ApplyDeadZone(float value)
        {
            float magnitude = Math.Abs(value);
            if (magnitude < lowerDeadZone) return 0f;
            if (magnitude > upperDeadZone) return Math.Sign(value);
            float range = upperDeadZone - lowerDeadZone;
            return range <= 0f ? Math.Sign(value) : Math.Sign(value) * (magnitude - lowerDeadZone) / range;
        }

        // As InControl's Commit: the first commit after ClearInputState makes the new state the last one too (no press
        // or release edge) and always stamps the tick, even when every control is neutral; otherwise the tick is stamped
        // when the state or the value differs from the last tick's.
        public void Commit()
        {
            thisState = nextState;
            if (clearInputState)
            {
                lastState = nextState;
                UpdateTick = pendingTick;
                clearInputState = false;
                return;
            }
            if (thisState.State != lastState.State || Math.Abs(thisState.Value - lastState.Value) > 1e-7f)
                UpdateTick = pendingTick;
        }

        public void CommitWithValue(float value, ulong tick)
        {
            UpdateWithValue(value, tick);
            Commit();
        }

        public void ClearInputState()
        {
            lastState = default(InputControlState);
            thisState = default(InputControlState);
            nextState = default(InputControlState);
            clearInputState = true;
        }

        public static implicit operator float(OneAxisInputControl control)
        {
            return control.Value;
        }
    }

    public class InputControl : OneAxisInputControl
    {
        public readonly InputControlType Target;
        public readonly string Handle;

        public InputControl(string handle, InputControlType target)
        {
            Handle = handle;
            Target = target;
        }
    }

    public class TwoAxisInputControl
    {
        // The game sets its own (UnityMain.BetterAnalog) for the up/down bias of its controller settings.
        public DeadZoneFunc DeadZoneFunc;
        float lowerDeadZone;
        float upperDeadZone = 1f;

        public float X { get; private set; }
        public float Y { get; private set; }
        public float LowerDeadZone { get { return lowerDeadZone; } set { lowerDeadZone = Mathf.Clamp01(value); } }
        public float UpperDeadZone { get { return upperDeadZone; } set { upperDeadZone = Mathf.Clamp01(value); } }
        public Vector2 Vector { get { return new Vector2(X, Y); } }

        // Applies the dead zone to a stick's raw axes (y up), as InControl's TwoAxisInputControl: the game's function if
        // it set one, else a circular dead zone.
        internal Vector2 Process(float x, float y, float lower)
        {
            Vector2 value = DeadZoneFunc != null ? DeadZoneFunc(x, y, lower, upperDeadZone) : Circular(x, y, lower, upperDeadZone);
            X = value.x;
            Y = value.y;
            return value;
        }

        internal void Clear()
        {
            X = 0f;
            Y = 0f;
        }

        public static Vector2 Circular(float x, float y, float lower, float upper)
        {
            var raw = new Vector2(x, y);
            float magnitude = raw.magnitude;
            if (magnitude < lower || magnitude < 1e-5f) return Vector2.zero;
            float range = upper - lower;
            float scaled = range <= 0f ? 1f : Mathf.Clamp01((magnitude - lower) / range);
            return raw / magnitude * scaled;
        }
    }

    // ---- devices ----

    public class InputDevice
    {
        public static readonly InputDevice Null = new InputDevice("None", InputDeviceStyle.Unknown, null);

        readonly Dictionary<int, InputControl> controls = new Dictionary<int, InputControl>();
        readonly TwoAxisInputControl leftStick = new TwoAxisInputControl();
        readonly TwoAxisInputControl rightStick = new TwoAxisInputControl();
        internal readonly Pad.Reader Reader;

        public string Name { get; internal set; }
        public InputDeviceStyle DeviceStyle { get; private set; }
        public bool IsAttached { get; internal set; }
        public ulong LastInputTick { get; private set; }
        public bool IsNull { get { return Reader == null; } }

        internal InputDevice(string name, InputDeviceStyle style, Pad.Reader reader)
        {
            Name = name;
            DeviceStyle = style;
            Reader = reader;
            float deadZone = reader == null ? 0.2f : reader.StickDeadZone;
            foreach (InputControlType type in Pad.Controls)
            {
                // As InControl: a stick's directions take the stick's value after its two-axis dead zone (Raw), and
                // their own lower dead zones only feed that dead zone (the game sets both, MainMenu.setControllerDeadZoneOnDevice).
                // A control counts as pressed (for the active device and rebinding) past half way.
                var control = new InputControl(Pad.ControlName(type), type) { stateThreshold = 0.5f };
                if (Pad.IsStickDirection(type))
                {
                    control.Raw = true;
                    control.lowerDeadZone = deadZone;
                }
                controls[(int)type] = control;
            }
            leftStick.LowerDeadZone = rightStick.LowerDeadZone = deadZone;
        }

        float LowerDeadZone(TwoAxisInputControl stick, InputControlType up)
        {
            float lower = stick.LowerDeadZone;
            for (InputControlType type = up; type <= up + 3; type++)
                lower = Math.Max(lower, GetControl(type).lowerDeadZone);
            return lower;
        }

        public InputControl GetControl(InputControlType type)
        {
            InputControl control;
            return controls.TryGetValue((int)type, out control) ? control : null;
        }

        public TwoAxisInputControl LeftStick { get { return leftStick; } }
        public TwoAxisInputControl RightStick { get { return rightStick; } }
        public InputControl LeftStickUp { get { return GetControl(InputControlType.LeftStickUp); } }
        public InputControl LeftStickDown { get { return GetControl(InputControlType.LeftStickDown); } }
        public InputControl LeftStickLeft { get { return GetControl(InputControlType.LeftStickLeft); } }
        public InputControl LeftStickRight { get { return GetControl(InputControlType.LeftStickRight); } }
        public InputControl LeftStickX { get { return GetControl(InputControlType.LeftStickX); } }
        public InputControl LeftStickY { get { return GetControl(InputControlType.LeftStickY); } }
        public InputControl RightStickUp { get { return GetControl(InputControlType.RightStickUp); } }
        public InputControl RightStickDown { get { return GetControl(InputControlType.RightStickDown); } }
        public InputControl RightStickLeft { get { return GetControl(InputControlType.RightStickLeft); } }
        public InputControl RightStickRight { get { return GetControl(InputControlType.RightStickRight); } }
        public InputControl RightStickX { get { return GetControl(InputControlType.RightStickX); } }
        public InputControl RightStickY { get { return GetControl(InputControlType.RightStickY); } }

        // Neither the PS Vita nor the test player's pad reader can do these.
        public void Vibrate(float leftMotor, float rightMotor) { }
        public void SetLightColor(float red, float green, float blue) { }

        internal void Update(ulong tick)
        {
            if (Reader == null) return;
            Reader.Poll();
            bool input = false;
            Vector2 left = leftStick.Process(Reader.Axis(Pad.LeftX), Reader.Axis(Pad.LeftY),
                LowerDeadZone(leftStick, InputControlType.LeftStickUp));
            Vector2 right = rightStick.Process(Reader.Axis(Pad.RightX), Reader.Axis(Pad.RightY),
                LowerDeadZone(rightStick, InputControlType.RightStickUp));
            foreach (InputControl control in controls.Values)
            {
                float value;
                switch (control.Target)
                {
                    case InputControlType.LeftStickUp: value = Math.Max(0f, left.y); break;
                    case InputControlType.LeftStickDown: value = Math.Max(0f, -left.y); break;
                    case InputControlType.LeftStickLeft: value = Math.Max(0f, -left.x); break;
                    case InputControlType.LeftStickRight: value = Math.Max(0f, left.x); break;
                    case InputControlType.LeftStickX: value = left.x; break;
                    case InputControlType.LeftStickY: value = left.y; break;
                    case InputControlType.RightStickUp: value = Math.Max(0f, right.y); break;
                    case InputControlType.RightStickDown: value = Math.Max(0f, -right.y); break;
                    case InputControlType.RightStickLeft: value = Math.Max(0f, -right.x); break;
                    case InputControlType.RightStickRight: value = Math.Max(0f, right.x); break;
                    case InputControlType.RightStickX: value = right.x; break;
                    case InputControlType.RightStickY: value = right.y; break;
                    default: value = Reader.Control(control.Target); break;
                }
                control.CommitWithValue(value, tick);
                if (control.HasInput) input = true;
            }
            if (input) LastInputTick = tick;
        }

        // InControl's InputDevice.ClearInputState, when the pad goes: no control keeps the input it had last.
        internal void ClearInputState()
        {
            leftStick.Clear();
            rightStick.Clear();
            foreach (InputControl control in controls.Values) control.ClearInputState();
        }

        // The first control held past half way, in the device's order, for rebinding (InControl's
        // DeviceBindingSourceListener.ListenForControl); never a signed axis (LeftStickX ...), which the game doesn't
        // offer. None when there is none.
        internal InputControlType PressedControl()
        {
            foreach (InputControl control in controls.Values)
                if (!Pad.IsAxisPair(control.Target) && IsPressed(control)) return control.Target;
            return InputControlType.None;
        }

        internal static bool IsPressed(InputControl control)
        {
            float value = control.Value;
            return value < -0.5f || value > 0.5f;
        }
    }

    // ---- bindings ----

    public abstract class BindingSource : IEquatable<BindingSource>
    {
        public PlayerAction BoundTo { get; internal set; }
        public abstract string Name { get; }
        public abstract string DeviceName { get; }
        public abstract BindingSourceType BindingSourceType { get; }
        public abstract float GetValue(InputDevice device);
        public abstract bool Equals(BindingSource other);
        // InControl's BindingSource.Save and Load: what follows the binding's type in a saved action.
        internal abstract void Save(BinaryWriter writer);
        internal abstract void Load(BinaryReader reader, ushort dataFormatVersion);
        internal abstract int Hash { get; }

        public override bool Equals(object other)
        {
            return Equals(other as BindingSource);
        }

        public override int GetHashCode()
        {
            return (int)BindingSourceType * 397 ^ Hash;
        }
    }

    public class DeviceBindingSource : BindingSource
    {
        public InputControlType Control { get; private set; }

        internal DeviceBindingSource() { }

        public DeviceBindingSource(InputControlType control)
        {
            Control = control;
        }

        // As InControl: "" until the binding is on an action; then the control's name on the device the action reads
        // (its set's, else the active one), or the control type's name when there is no device.
        public override string Name
        {
            get
            {
                if (BoundTo == null) return "";
                InputDevice device = BoundTo.Owner.Device ?? InputManager.ActiveDevice;
                InputControl control = device == null || device.IsNull ? null : device.GetControl(Control);
                return control == null ? Control.ToString() : control.Handle;
            }
        }
        public override string DeviceName { get { return "Controller"; } }
        public override BindingSourceType BindingSourceType { get { return BindingSourceType.DeviceBindingSource; } }

        public override float GetValue(InputDevice device)
        {
            if (device == null) return 0f;
            InputControl control = device.GetControl(Control);
            return control == null ? 0f : control.Value;
        }

        public override bool Equals(BindingSource other)
        {
            var device = other as DeviceBindingSource;
            return device != null && device.Control == Control;
        }

        internal override int Hash { get { return (int)Control; } }
        internal override void Save(BinaryWriter writer) { writer.Write((int)Control); }
        internal override void Load(BinaryReader reader, ushort dataFormatVersion) { Control = (InputControlType)reader.ReadInt32(); }
    }

    // InControl's KeyCombo: up to eight keys held together, one byte each in includeData (key i in bits 8i to 8i + 7),
    // and up to eight that must not be held in excludeData. The fields are InControl's, which its saved bindings hold.
    public struct KeyCombo
    {
        int includeSize;
        ulong includeData;
        int excludeSize;
        ulong excludeData;

        public KeyCombo(params Key[] keys)
        {
            includeSize = 0;
            includeData = 0;
            excludeSize = 0;
            excludeData = 0;
            if (keys != null)
                foreach (Key key in keys) AddInclude(key);
        }

        public void AddInclude(Key key)
        {
            if (includeSize == 8) return;
            for (int i = 0; i < includeSize; i++)
                if (GetInclude(i) == key) return;
            int shift = includeSize * 8;
            includeData = (includeData & ~(0xFFUL << shift)) | ((ulong)((int)key & 0xFF) << shift);
            includeSize++;
        }

        public Key GetInclude(int index)
        {
            return (Key)(int)((includeData >> (index * 8)) & 0xFF);
        }

        Key GetExclude(int index)
        {
            return (Key)(int)((excludeData >> (index * 8)) & 0xFF);
        }

        // InControl's KeyCombo.Detect, the keys held now, for a key listener. With modifiersAsKeys (T2D sets
        // IncludeModifiersAsFirstClassKeys): the first of Left Shift ... Right Control held, alone (Left Control with
        // Right Alt held is AltGr's pair: both), else the first other key held. Without: the combined Shift, Alt, Command
        // and Control held, with the first other key held; modifiers alone are no combination.
        public static KeyCombo Detect(bool modifiersAsKeys)
        {
            var combo = new KeyCombo();
            if (modifiersAsKeys)
            {
                for (Key key = Key.LeftShift; key <= Key.RightControl; key++)
                {
                    if (!KeyTable.IsHeld(key)) continue;
                    combo.AddInclude(key);
                    if (key == Key.LeftControl && KeyTable.IsHeld(Key.RightAlt)) combo.AddInclude(Key.RightAlt);
                    return combo;
                }
            }
            else
            {
                for (Key key = Key.Shift; key <= Key.Control; key++)
                    if (KeyTable.IsHeld(key)) combo.AddInclude(key);
            }
            for (Key key = Key.Escape; key <= Key.QuestionMark; key++)
            {
                if (!KeyTable.IsHeld(key)) continue;
                combo.AddInclude(key);
                return combo;
            }
            return new KeyCombo();
        }

        public int IncludeCount { get { return includeSize; } }
        public int KeyCount { get { return includeSize; } }

        public Key[] Keys
        {
            get
            {
                var keys = new Key[includeSize];
                for (int i = 0; i < includeSize; i++) keys[i] = GetInclude(i);
                return keys;
            }
        }

        public bool IsPressed
        {
            get
            {
                if (includeSize == 0) return false;
                for (int i = 0; i < includeSize; i++)
                    if (!KeyTable.IsHeld(GetInclude(i))) return false;
                for (int i = 0; i < excludeSize; i++)
                    if (KeyTable.IsHeld(GetExclude(i))) return false;
                return true;
            }
        }

        // The same keys, in any order.
        public bool SameAs(KeyCombo other)
        {
            if (includeSize != other.includeSize || excludeSize != other.excludeSize) return false;
            for (int i = 0; i < includeSize; i++)
                if (!other.Includes(GetInclude(i))) return false;
            for (int i = 0; i < excludeSize; i++)
                if (!other.Excludes(GetExclude(i))) return false;
            return true;
        }

        bool Includes(Key key)
        {
            for (int i = 0; i < includeSize; i++)
                if (GetInclude(i) == key) return true;
            return false;
        }

        bool Excludes(Key key)
        {
            for (int i = 0; i < excludeSize; i++)
                if (GetExclude(i) == key) return true;
            return false;
        }

        // Order-free, as SameAs.
        internal int Hash
        {
            get
            {
                int hash = includeSize * 7919 + excludeSize;
                for (int i = 0; i < includeSize; i++) hash += 31 * (int)GetInclude(i);
                for (int i = 0; i < excludeSize; i++) hash += 17 * (int)GetExclude(i);
                return hash;
            }
        }

        public override string ToString()
        {
            var names = new List<string>();
            foreach (Key key in Keys) names.Add(KeyTable.Name(key));
            return string.Join(" + ", names.ToArray());
        }

        // InControl's KeyCombo.Save and Load (format version 1 had no exclude keys).
        internal void Save(BinaryWriter writer)
        {
            writer.Write(includeSize);
            writer.Write(includeData);
            writer.Write(excludeSize);
            writer.Write(excludeData);
        }

        // A size outside 0-8 is refused: InControl never writes one, and a combination with one would throw later, where
        // the game reads its keys or its name.
        internal void Load(BinaryReader reader, ushort dataFormatVersion)
        {
            if (dataFormatVersion != 1 && dataFormatVersion != 2)
                throw new InvalidDataException("Unknown data format version: " + dataFormatVersion);
            includeSize = Size(reader.ReadInt32(), "include");
            includeData = reader.ReadUInt64();
            if (dataFormatVersion == 1) return;
            excludeSize = Size(reader.ReadInt32(), "exclude");
            excludeData = reader.ReadUInt64();
        }

        static int Size(int size, string what)
        {
            if (size < 0 || size > 8) throw new InvalidDataException("A key combination's " + what + " size is " + size + ", not 0 to 8.");
            return size;
        }
    }

    public class KeyBindingSource : BindingSource
    {
        public KeyCombo Control { get; private set; }

        internal KeyBindingSource() { }

        public KeyBindingSource(params Key[] keys)
        {
            Control = new KeyCombo(keys);
        }

        public KeyBindingSource(KeyCombo keyCombo)
        {
            Control = keyCombo;
        }

        public override string Name { get { return Control.ToString(); } }
        public override string DeviceName { get { return "Keyboard"; } }
        public override BindingSourceType BindingSourceType { get { return BindingSourceType.KeyBindingSource; } }

        public override float GetValue(InputDevice device)
        {
            return Control.IsPressed ? 1f : 0f;
        }

        public override bool Equals(BindingSource other)
        {
            var key = other as KeyBindingSource;
            return key != null && key.Control.SameAs(Control);
        }

        internal override int Hash { get { return Control.Hash; } }
        internal override void Save(BinaryWriter writer) { Control.Save(writer); }

        internal override void Load(BinaryReader reader, ushort dataFormatVersion)
        {
            KeyCombo combo = default(KeyCombo);
            combo.Load(reader, dataFormatVersion);
            Control = combo;
        }
    }

    // A saved binding of a kind this InControl doesn't read (a mouse button, an unknown device's control): loaded so
    // the rest of the saved set loads, and kept, so a save writes it back, but it never has a value.
    sealed class UnreadBindingSource : BindingSource
    {
        readonly BindingSourceType type;
        int control, range;

        internal UnreadBindingSource(BindingSourceType type)
        {
            this.type = type;
        }

        public override string Name { get { return ""; } }
        public override string DeviceName { get { return type == BindingSourceType.MouseBindingSource ? "Mouse" : "Unknown Controller"; } }
        public override BindingSourceType BindingSourceType { get { return type; } }
        public override float GetValue(InputDevice device) { return 0f; }

        public override bool Equals(BindingSource other)
        {
            var unread = other as UnreadBindingSource;
            return unread != null && unread.type == type && unread.control == control && unread.range == range;
        }

        internal override int Hash { get { return control * 31 + range; } }

        // InControl's MouseBindingSource saves its Mouse control; UnknownDeviceBindingSource its control, then its range.
        internal override void Save(BinaryWriter writer)
        {
            writer.Write(control);
            if (type == BindingSourceType.UnknownDeviceBindingSource) writer.Write(range);
        }

        internal override void Load(BinaryReader reader, ushort dataFormatVersion)
        {
            control = reader.ReadInt32();
            if (type == BindingSourceType.UnknownDeviceBindingSource) range = reader.ReadInt32();
        }
    }

    public class BindingListenOptions
    {
        public bool IncludeControllers = true;
        public bool IncludeUnknownControllers;
        public bool IncludeNonStandardControls = true;
        public bool IncludeMouseButtons;
        public bool IncludeMouseScrollWheel;
        public bool IncludeKeys = true;
        public bool IncludeModifiersAsFirstClassKeys;
        public uint MaxAllowedBindings;
        public uint MaxAllowedBindingsPerType;
        public bool AllowDuplicateBindingsPerSet;
        public bool UnsetDuplicateBindingsOnSet;
        public bool RejectRedundantBindings;
        public BindingSource ReplaceBinding;
        public Func<PlayerAction, BindingSource, bool> OnBindingFound;
        public Action<PlayerAction, BindingSource> OnBindingAdded;
        public Action<PlayerAction, BindingSource, BindingSourceRejectionType> OnBindingRejected;
        public Action<PlayerAction> OnBindingEnded;
    }

    // ---- actions ----

    public class PlayerAction : OneAxisInputControl
    {
        readonly List<BindingSource> defaultBindings = new List<BindingSource>();
        readonly List<BindingSource> regularBindings = new List<BindingSource>();
        readonly ReadOnlyCollection<BindingSource> bindings;
        public BindingListenOptions ListenOptions;

        public string Name { get; private set; }
        public PlayerActionSet Owner { get; private set; }
        public ReadOnlyCollection<BindingSource> Bindings { get { return bindings; } }
        public bool IsListeningForBinding { get { return Owner.listenWithAction == this; } }

        public PlayerAction(string name, PlayerActionSet owner)
        {
            Name = name;
            Owner = owner;
            bindings = new ReadOnlyCollection<BindingSource>(regularBindings);
            owner.AddPlayerAction(this);
        }

        BindingListenOptions Options { get { return ListenOptions ?? Owner.ListenOptions; } }

        // A device control the platform's pad layout never reports (the PS Vita's bumpers, an XInput pad's Options) is
        // left out, so the controls menu shows only buttons there are (Pad.Offers).
        public void AddDefaultBinding(BindingSource binding)
        {
            if (binding == null || defaultBindings.Exists(b => b.Equals(binding))) return;
            var device = binding as DeviceBindingSource;
            if (device != null && !Pad.Offers(device.Control)) return;
            defaultBindings.Add(binding);
            AddBinding(binding);
        }

        public void AddDefaultBinding(params Key[] keys)
        {
            AddDefaultBinding(new KeyBindingSource(keys));
        }

        public void AddDefaultBinding(InputControlType control)
        {
            AddDefaultBinding(new DeviceBindingSource(control));
        }

        public bool AddBinding(BindingSource binding)
        {
            if (binding == null || HasBinding(binding)) return false;
            regularBindings.Add(binding);
            binding.BoundTo = this;
            return true;
        }

        public bool HasBinding(BindingSource binding)
        {
            return binding != null && regularBindings.Exists(b => b.Equals(binding));
        }

        public void RemoveBinding(BindingSource binding)
        {
            regularBindings.RemoveAll(b => b.Equals(binding));
        }

        public void ClearBindings()
        {
            regularBindings.Clear();
        }

        public void ResetBindings()
        {
            regularBindings.Clear();
            foreach (BindingSource binding in defaultBindings) AddBinding(binding);
        }

        public void ListenForBinding()
        {
            ListenForBindingReplacing(null);
        }

        // As InControl: the listeners start over (each waits for nothing held, then a press, then its release).
        public void ListenForBindingReplacing(BindingSource binding)
        {
            Options.ReplaceBinding = binding;
            Owner.listenWithAction = this;
            deviceListener.Reset();
            keyListener.Reset();
        }

        // As InControl: OnBindingEnded runs at the action's next update, not here, so a callback that listens again
        // (the game's do) still gets it.
        public void StopListeningForBinding()
        {
            if (Owner.listenWithAction != this) return;
            Owner.listenWithAction = null;
            bindingEnded = true;
        }

        readonly DeviceListener deviceListener = new DeviceListener();
        readonly KeyListener keyListener = new KeyListener();
        bool bindingEnded;

        // InControl's PlayerAction.Update: the value from the bindings, the deferred OnBindingEnded, then the listeners.
        internal void Update(ulong tick, InputDevice device)
        {
            // While the set listens for a binding, its actions read nothing (InControl's PreventInputWhileListeningForBinding).
            float value = 0f;
            if (Owner.listenWithAction == null)
                foreach (BindingSource binding in regularBindings)
                {
                    float v = binding.GetValue(device);
                    if (Math.Abs(v) > Math.Abs(value)) value = v;
                }
            CommitWithValue(value, tick);
            if (bindingEnded)
            {
                bindingEnded = false;
                BindingListenOptions options = Options;
                if (options.OnBindingEnded != null) options.OnBindingEnded(this);
            }
            Detect(device);
        }

        // InControl's DeviceBindingSourceListener: phase 0 waits until no control is held past half way, phase 1 for one
        // that is, phase 2 for that one's release, which gives the binding.
        sealed class DeviceListener
        {
            InputControlType found;
            int phase;

            public void Reset()
            {
                found = InputControlType.None;
                phase = 0;
            }

            public BindingSource Listen(BindingListenOptions options, InputDevice device)
            {
                if (!options.IncludeControllers || device == null || device.IsNull) return null;
                if (found != InputControlType.None && phase == 2)
                {
                    InputControl held = device.GetControl(found);
                    if (held == null || !InputDevice.IsPressed(held))
                    {
                        var binding = new DeviceBindingSource(found);
                        Reset();
                        return binding;
                    }
                }
                InputControlType now = device.PressedControl();
                if (now == InputControlType.None)
                {
                    if (phase == 0) phase = 1;
                }
                else if (phase == 1)
                {
                    found = now;
                    phase = 2;
                }
                return null;
            }
        }

        // InControl's KeyBindingSourceListener: the same three phases over KeyCombo.Detect; the combination held when the
        // press is seen is the one bound, once it is no longer held.
        sealed class KeyListener
        {
            KeyCombo found;
            int phase;

            public void Reset()
            {
                found = new KeyCombo();
                phase = 0;
            }

            public BindingSource Listen(BindingListenOptions options)
            {
                if (!options.IncludeKeys) return null;
                if (found.IncludeCount > 0 && !found.IsPressed && phase == 2)
                {
                    var binding = new KeyBindingSource(found);
                    Reset();
                    return binding;
                }
                KeyCombo now = KeyCombo.Detect(options.IncludeModifiersAsFirstClassKeys);
                if (now.IncludeCount == 0)
                {
                    if (phase == 0) phase = 1;
                }
                else if (phase == 1)
                {
                    found = now;
                    phase = 2;
                }
                return null;
            }
        }

        // A new binding while listening (InControl's PlayerAction.DetectBindings): the device listener first, then the
        // keys, as InControl orders its listeners (its unknown-device and mouse listeners aren't here).
        void Detect(InputDevice device)
        {
            if (Owner.listenWithAction != this) return;
            BindingListenOptions options = Options;
            BindingSource found = deviceListener.Listen(options, device) ?? keyListener.Listen(options);
            if (found == null) return;
            if (options.OnBindingFound != null && !options.OnBindingFound(this, found)) return;
            if (HasBinding(found))
            {
                if (options.RejectRedundantBindings)
                {
                    if (options.OnBindingRejected != null) options.OnBindingRejected(this, found, BindingSourceRejectionType.DuplicateBindingOnAction);
                    return;
                }
                StopListeningForBinding();
                if (options.OnBindingAdded != null) options.OnBindingAdded(this, found);
                return;
            }
            if (options.UnsetDuplicateBindingsOnSet) Owner.RemoveBinding(found);
            if (!options.AllowDuplicateBindingsPerSet && Owner.HasBinding(found))
            {
                if (options.OnBindingRejected != null) options.OnBindingRejected(this, found, BindingSourceRejectionType.DuplicateBindingOnActionSet);
                return;
            }
            StopListeningForBinding();
            BindingSource replace = options.ReplaceBinding;
            int at = replace == null ? -1 : regularBindings.FindIndex(b => b.Equals(replace));
            if (at >= 0)
            {
                regularBindings[at] = found;
                found.BoundTo = this;
            }
            else
            {
                if (options.MaxAllowedBindingsPerType > 0)
                {
                    while (regularBindings.FindAll(b => b.BindingSourceType == found.BindingSourceType).Count >= options.MaxAllowedBindingsPerType)
                        regularBindings.RemoveAt(regularBindings.FindIndex(b => b.BindingSourceType == found.BindingSourceType));
                }
                else if (options.MaxAllowedBindings > 0)
                {
                    while (regularBindings.Count >= options.MaxAllowedBindings) regularBindings.RemoveAt(0);
                }
                AddBinding(found);
            }
            if (options.OnBindingAdded != null) options.OnBindingAdded(this, found);
        }

        // InControl's PlayerAction.Save: the name, the number of regular bindings, then each one's type and data.
        internal void Save(BinaryWriter writer)
        {
            writer.Write(Name);
            writer.Write(regularBindings.Count);
            foreach (BindingSource binding in regularBindings)
            {
                writer.Write((int)binding.BindingSourceType);
                binding.Save(writer);
            }
        }

        // A saved action's bindings (SavedBindings.Parse) replace the regular ones.
        internal void SetBindings(List<BindingSource> loaded)
        {
            ClearBindings();
            foreach (BindingSource binding in loaded) AddBinding(binding);
        }
    }

    // InControl's saved bindings (PlayerActionSet.SaveData and LoadData, PlayerAction.Save and Load), read whole before
    // any action changes: base64 of "BIND", the format version (1 or 2), the number of actions, then each action's
    // name, its number of bindings and each binding's type and data. Anything else throws (InvalidDataException,
    // EndOfStreamException, FormatException): a count below 0 or larger than the bytes left could hold, an unknown
    // binding type, a key combination of more than 8 keys (KeyCombo.Load). Nothing here touches Unity, so
    // tools/recovered/tests/test_incontrol.py runs it on the .NET Framework.
    internal static class SavedBindings
    {
        internal const uint Magic = 0x444E4942;  // "BIND"

        internal static List<KeyValuePair<string, List<BindingSource>>> Parse(string data)
        {
            byte[] bytes = Convert.FromBase64String(data);
            var actions = new List<KeyValuePair<string, List<BindingSource>>>();
            using (var stream = new MemoryStream(bytes))
            using (var reader = new BinaryReader(stream, Encoding.UTF8))
            {
                if (reader.ReadUInt32() != Magic) throw new InvalidDataException("Unknown data format.");
                ushort version = reader.ReadUInt16();
                if (version < 1 || version > 2) throw new InvalidDataException("Unknown data format version: " + version);
                // An action is at least its name's length byte and its binding count.
                int count = Count(reader.ReadInt32(), stream, 5, "action");
                for (int i = 0; i < count; i++)
                {
                    string name = reader.ReadString();
                    // A binding is at least its type and an int of data.
                    int bindings = Count(reader.ReadInt32(), stream, 8, "binding");
                    var list = new List<BindingSource>(bindings);
                    for (int b = 0; b < bindings; b++)
                    {
                        var type = (BindingSourceType)reader.ReadInt32();
                        BindingSource binding;
                        switch (type)
                        {
                            case BindingSourceType.DeviceBindingSource: binding = new DeviceBindingSource(); break;
                            case BindingSourceType.KeyBindingSource: binding = new KeyBindingSource(); break;
                            case BindingSourceType.MouseBindingSource:
                            case BindingSourceType.UnknownDeviceBindingSource: binding = new UnreadBindingSource(type); break;
                            default: throw new InvalidDataException("Don't know how to load BindingSourceType: " + type);
                        }
                        binding.Load(reader, version);
                        list.Add(binding);
                    }
                    actions.Add(new KeyValuePair<string, List<BindingSource>>(name, list));
                }
            }
            return actions;
        }

        static int Count(int count, Stream stream, int leastBytes, string what)
        {
            long left = stream.Length - stream.Position;
            if (count < 0 || count > left / leastBytes)
                throw new InvalidDataException("The " + what + " count is " + count + ", more than the " + left + " bytes left hold.");
            return count;
        }
    }

    public abstract class PlayerActionSet
    {
        readonly List<PlayerAction> actions = new List<PlayerAction>();
        PlayerAction[] actionsNow = new PlayerAction[0];
        internal PlayerAction listenWithAction;

        public InputDevice Device { get; set; }
        public BindingListenOptions ListenOptions { get; set; }
        public bool Enabled { get; set; }
        public ulong UpdateTick { get; private set; }
        public bool IsListeningForBinding { get { return listenWithAction != null; } }
        public ReadOnlyCollection<PlayerAction> Actions { get { return actions.AsReadOnly(); } }

        protected PlayerActionSet()
        {
            Enabled = true;
            ListenOptions = new BindingListenOptions();
            InputManager.Attach(this);
        }

        protected PlayerAction CreatePlayerAction(string name)
        {
            return new PlayerAction(name, this);
        }

        internal void AddPlayerAction(PlayerAction action)
        {
            if (actions.Exists(a => a.Name == action.Name))
                throw new InvalidOperationException("The action set already has an action named " + action.Name);
            actions.Add(action);
        }

        public PlayerAction this[string name]
        {
            get { return actions.Find(a => a.Name == name); }
        }

        public void Destroy()
        {
            InputManager.Detach(this);
        }

        public void Reset()
        {
            listenWithAction = null;
            foreach (PlayerAction action in actions) action.ResetBindings();
        }

        public void ClearInputState()
        {
            foreach (PlayerAction action in actions) action.ClearInputState();
        }

        public bool HasBinding(BindingSource binding)
        {
            return actions.Exists(a => a.HasBinding(binding));
        }

        public void RemoveBinding(BindingSource binding)
        {
            foreach (PlayerAction action in actions) action.RemoveBinding(binding);
        }

        // InControl's format (PlayerActionSet.Save and SaveData): base64 of "BIND", the format version (2), the number
        // of actions, then each action (PlayerAction.Save).
        public string Save()
        {
            using (var stream = new MemoryStream())
            {
                using (var writer = new BinaryWriter(stream, Encoding.UTF8))
                {
                    writer.Write((byte)'B');
                    writer.Write((byte)'I');
                    writer.Write((byte)'N');
                    writer.Write((byte)'D');
                    writer.Write((ushort)2);
                    writer.Write(actions.Count);
                    foreach (PlayerAction action in actions) action.Save(writer);
                }
                return Convert.ToBase64String(stream.ToArray());
            }
        }

        // InControl's PlayerActionSet.Load and LoadData: each saved action, by name, gets its saved bindings; an action
        // the data doesn't name keeps its own. The whole of the data is read first (SavedBindings.Parse): data it can't
        // read (not base64, not "BIND" version 1 or 2, cut short, a bad count or key combination) changes no action
        // from it; it is logged, and the set gets its default bindings.
        public void Load(string data)
        {
            if (data == null) return;
            List<KeyValuePair<string, List<BindingSource>>> saved;
            try
            {
                saved = SavedBindings.Parse(data);
            }
            catch (Exception e)
            {
                Debug.LogError("[InControl] Provided state could not be loaded: " + e.Message);
                Reset();
                return;
            }
            foreach (KeyValuePair<string, List<BindingSource>> entry in saved)
            {
                PlayerAction action = this[entry.Key];
                if (action != null) action.SetBindings(entry.Value);
            }
        }

        internal void Update(ulong tick)
        {
            InputDevice device = Device ?? InputManager.ActiveDevice;
            // A copy, as before (an action's update may add or remove actions), into a buffer kept from tick to tick:
            // a new array every FixedUpdate was garbage the GC collected every few minutes, at 110 to 310 ms a time.
            int count = actions.Count;
            if (actionsNow.Length < count) actionsNow = new PlayerAction[count];
            actions.CopyTo(actionsNow);
            for (int i = 0; i < count; i++)
            {
                PlayerAction action = actionsNow[i];
                actionsNow[i] = null;
                action.ownerEnabled = Enabled;
                action.Update(tick, device);
                if (action.UpdateTick > UpdateTick) UpdateTick = action.UpdateTick;
            }
        }
    }

    // ---- the manager ----

    public static class InputManager
    {
        // Fields, not events: the game adds its handlers with Delegate.Combine and an interlocked exchange on them.
        public static Action<InputDevice> OnDeviceAttached;
        public static Action<InputDevice> OnDeviceDetached;
        // With Rewind's patch 0027 the inlined accessors are folded back, and the game calls these instead.
        public static void add_OnDeviceAttached(Action<InputDevice> value) { OnDeviceAttached += value; }
        public static void remove_OnDeviceAttached(Action<InputDevice> value) { OnDeviceAttached -= value; }
        public static void add_OnDeviceDetached(Action<InputDevice> value) { OnDeviceDetached += value; }
        public static void remove_OnDeviceDetached(Action<InputDevice> value) { OnDeviceDetached -= value; }
        public static Action<InputDevice> OnActiveDeviceChanged;

        static readonly List<PlayerActionSet> sets = new List<PlayerActionSet>();
        static readonly List<InputDevice> devices = new List<InputDevice>();
        // One device per pad slot (Pad.Reader), made once and attached again when the pad comes back, as InControl's
        // XInput manager keeps one device per slot: the game finds a player by its device object
        // (UnityMain.FindPlayerUsingJoystick), so a reconnected pad must be the same object.
        static readonly Dictionary<Pad.Reader, InputDevice> slotDevices = new Dictionary<Pad.Reader, InputDevice>();
        static InputDevice active = InputDevice.Null;
        static ulong tick;
        static bool setUp;
        static float nextScan;

        internal static ulong CurrentTick { get { return tick; } }

        // InControl's options, which the game sets in UnityMain.OnEnable; Pad.cs reads Unity's Input either way.
        public static bool InvertYAxis { get; set; }
        public static bool SuspendInBackground { get; set; }
        public static bool EnableICade { get; set; }
        public static bool EnableXInput { get; set; }
        public static uint XInputUpdateRate { get; set; }
        public static uint XInputBufferSize { get; set; }
        public static bool EnableNativeInput { get; set; }
        public static bool NativeInputEnableXInput { get; set; }
        public static bool NativeInputEnableMFi { get; set; }
        public static uint NativeInputUpdateRate { get; set; }
        public static bool NativeInputPreventSleep { get; set; }

        public static InputDevice ActiveDevice { get { return active; } }
        public static ReadOnlyCollection<InputDevice> Devices { get { return devices.AsReadOnly(); } }

        public static bool SetupInternal()
        {
            if (setUp) return true;
            setUp = true;
            tick = 0;
            ScanDevices();
            return true;
        }

        public static void ResetInternal()
        {
            foreach (InputDevice device in devices.ToArray()) Detach(device);
            active = InputDevice.Null;
            setUp = false;
        }

        public static void UpdateInternal()
        {
            if (!setUp) SetupInternal();
            if (Time.realtimeSinceStartup >= nextScan) ScanDevices();
            tick++;
            foreach (InputDevice device in devices) device.Update(tick);
            // InControl's UpdateActiveDevice: a device becomes the active one only with input later than the active
            // one's (InputDevice.LastInputTick, from HasInput); on equal ticks the active one stays, and among the
            // others the first in order wins. Before any input the first pad is active (the PS Vita's own, for its
            // binding names), as the T2D port has it; InControl leaves the Null device active until then.
            InputDevice was = active;
            foreach (InputDevice device in devices)
                if (device.LastInputTick > active.LastInputTick) active = device;
            if (active.IsNull && devices.Count > 0) active = devices[0];
            if (active != was && OnActiveDeviceChanged != null) OnActiveDeviceChanged(active);
            // A copy, as before, into a buffer kept from tick to tick (see PlayerActionSet.Update).
            int count = sets.Count;
            if (setsNow.Length < count) setsNow = new PlayerActionSet[count];
            sets.CopyTo(setsNow);
            for (int i = 0; i < count; i++)
            {
                PlayerActionSet set = setsNow[i];
                setsNow[i] = null;
                set.Update(tick);
            }
        }

        static PlayerActionSet[] setsNow = new PlayerActionSet[0];

        public static void OnApplicationFocus(bool focus)
        {
            if (focus) return;
            foreach (PlayerActionSet set in sets) set.ClearInputState();
        }

        public static void OnLevelWasLoaded()
        {
            foreach (PlayerActionSet set in sets) set.ClearInputState();
        }

        internal static void Attach(PlayerActionSet set)
        {
            if (!sets.Contains(set)) sets.Add(set);
        }

        internal static void Detach(PlayerActionSet set)
        {
            sets.Remove(set);
        }

        // Once a second: a pad that comes or goes (a test player's; the PS Vita's is always there).
        static void ScanDevices()
        {
            nextScan = Time.realtimeSinceStartup + 1f;
            List<Pad.Reader> found = Pad.Scan();
            foreach (InputDevice device in devices.ToArray())
                if (!found.Contains(device.Reader)) Detach(device);
            foreach (Pad.Reader reader in found)
            {
                if (devices.Exists(d => d.Reader == reader)) continue;
                InputDevice device;
                if (!slotDevices.TryGetValue(reader, out device))
                {
                    device = new InputDevice(reader.Name, reader.Style, reader);
                    slotDevices[reader] = device;
                }
                device.Name = reader.Name;
                device.IsAttached = true;
                devices.Add(device);
                Debug.Log("T2D_INPUT attached " + reader.Name + " (" + reader.Style + ")");
                if (OnDeviceAttached != null) OnDeviceAttached(device);
            }
        }

        // The device keeps no input from before it went (InputDevice.ClearInputState): it isn't updated while detached,
        // and an action set that still names it reads it as neutral.
        static void Detach(InputDevice device)
        {
            devices.Remove(device);
            device.IsAttached = false;
            device.ClearInputState();
            Debug.Log("T2D_INPUT detached " + device.Name);
            if (active == device) active = InputDevice.Null;
            if (OnDeviceDetached != null) OnDeviceDetached(device);
        }
    }
}
