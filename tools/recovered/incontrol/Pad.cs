using System;
using System.Collections.Generic;
using UnityEngine;

// The pads behind InControl's InputDevice (InControl.cs), read through Unity's Input: buttons as KeyCode
// Joystick<n>Button<b>, axes by the names InControl reads, "joystick <n> analog <a>". Radical's legacy Input gives
// both of these from its own devices (runtime/input: xinput_win32.cpp on PC, input_vita.cpp on the Vita), in the two
// layouts below. Adapted from the T2D port's tools/downgrade/compat/Pad.cs (t2d-no-fate-vita, MIT; see InControl.cs).
//
// Two layouts:
// - The PS Vita (Radical's joystick 1 "PS Vita", or Unity's PSP2 player), joystick 1, always attached: Cross, Circle,
//   Square, Triangle on buttons 0-3, L and R on 4 and 5, Select 6, Start 7; the left stick on axes 0 and 1, the
//   right on 3 and 4 (up negative), the d-pad on axes 5 and 6 (right and up positive). InControl's own PS Vita
//   profile reads the pad the same way, and butcher-vita's port read it so on the console. The pad has no triggers
//   and no bumpers: L and R are the triggers, which the game's Aim action (PlayerActions.LeftTrig) is bound to, so
//   they aim as the triggers do on PC. The bumpers, which the game binds to Interact besides Circle, aren't
//   reported, and the default bindings to them are left out (PlayerAction.AddDefaultBinding asks Offers), so the
//   controls menu doesn't show them. Joysticks 2-4 are read too when they have a name (a PS TV's pads).
// - Elsewhere (PC), each joystick that has a name, in the layout Unity's Windows player gives an XInput pad, which
//   Radical's XInput pads have ("Controller (Xbox One For Windows)"): A, B, X, Y on buttons 0-3, the bumpers 4 and
//   5, View 6, Menu 7, the stick clicks 8 and 9, the sticks and d-pad on the same axes as the PS Vita, the triggers
//   on axes 8 and 9 and together on axis 2 (left positive, right negative). Each trigger reads its own axis, 8 or 9:
//   T2D's InputManager names axes 0-7 only, and Radical answers "joystick <n> analog <a>" from the device when the
//   InputManager doesn't name it (runtime/input: input::get_axis). The shared axis 2, on which the two cancel, is read
//   only where 8 and 9 can't be (Unity throws for an axis its InputManager doesn't name). The device style is
//   XboxOne, as InControl's native XInput profiles give an Xbox One pad on Windows.
//
// The names are InControl's (its profiles' control names), which the game turns into glyphs
// (MainMenu.parseBindingButtonsForAction): on the PS Vita, L and R are "L1" and "R1", the PlayStation glyphs
// closest to the PS Vita's L and R; the device style is PlayStationVita, which the game shows with its PS4 glyphs.
//   RADICAL_INCONTROL_LOG=1   log each button and axis change of every pad (T2D_INPUT), for checking a layout
namespace InControl
{
    internal static class Pad
    {
        // Axes, as InControl's "analog" numbers.
        public const int LeftX = 0, LeftY = 1, Triggers = 2, RightX = 3, RightY = 4, DPadX = 5, DPadY = 6, LeftTriggerAxis = 8, RightTriggerAxis = 9;

        // The controls every device has (InputDevice's controls).
        public static readonly InputControlType[] Controls =
        {
            InputControlType.LeftStickUp, InputControlType.LeftStickDown, InputControlType.LeftStickLeft,
            InputControlType.LeftStickRight, InputControlType.LeftStickX, InputControlType.LeftStickY,
            InputControlType.RightStickUp, InputControlType.RightStickDown, InputControlType.RightStickLeft,
            InputControlType.RightStickRight, InputControlType.RightStickX, InputControlType.RightStickY,
            InputControlType.LeftStickButton, InputControlType.RightStickButton,
            InputControlType.DPadUp, InputControlType.DPadDown, InputControlType.DPadLeft, InputControlType.DPadRight,
            InputControlType.LeftTrigger, InputControlType.RightTrigger,
            InputControlType.LeftBumper, InputControlType.RightBumper,
            InputControlType.Action1, InputControlType.Action2, InputControlType.Action3, InputControlType.Action4,
            InputControlType.Back, InputControlType.Start, InputControlType.Select,
            InputControlType.View, InputControlType.Menu,
        };

        // Unity's PSP2 player (RuntimePlatform 26, gone from Unity 6's enum), or Radical's Vita, which names joystick 1
        // "PS Vita" before the game's first Awake (runtime/input: input::init publishes the pads there at start-up).
        // The answer is kept once joystick 1 has a name, or the platform says PSP2: it can't change then. While
        // joystick 1 has no name (no pad yet, or a runtime that names it late) the answer is "not the PS Vita" for now
        // and is asked again, so an early empty list can't fix the PC layout for good.
        static bool? vita;

        public static bool Vita
        {
            get
            {
                if (vita != null) return vita.Value;
                if ((int)Application.platform == 26)
                {
                    vita = true;
                    return true;
                }
                string[] names = Input.GetJoystickNames();
                if (names.Length == 0 || string.IsNullOrEmpty(names[0])) return false;
                vita = names[0] == "PS Vita";
                return vita.Value;
            }
        }

        // Buttons by layout: control -> Unity button number.
        static readonly Dictionary<int, int> VitaButtons = new Dictionary<int, int>
        {
            { (int)InputControlType.Action1, 0 }, { (int)InputControlType.Action2, 1 },
            { (int)InputControlType.Action3, 2 }, { (int)InputControlType.Action4, 3 },
            { (int)InputControlType.LeftTrigger, 4 }, { (int)InputControlType.RightTrigger, 5 },
            { (int)InputControlType.Select, 6 }, { (int)InputControlType.Start, 7 },
        };

        static readonly Dictionary<int, int> XInputButtons = new Dictionary<int, int>
        {
            { (int)InputControlType.Action1, 0 }, { (int)InputControlType.Action2, 1 },
            { (int)InputControlType.Action3, 2 }, { (int)InputControlType.Action4, 3 },
            { (int)InputControlType.LeftBumper, 4 }, { (int)InputControlType.RightBumper, 5 },
            { (int)InputControlType.View, 6 }, { (int)InputControlType.Menu, 7 },
            { (int)InputControlType.LeftStickButton, 8 }, { (int)InputControlType.RightStickButton, 9 },
        };

        static readonly Dictionary<int, string> VitaNames = new Dictionary<int, string>
        {
            { (int)InputControlType.Action1, "Cross" }, { (int)InputControlType.Action2, "Circle" },
            { (int)InputControlType.Action3, "Square" }, { (int)InputControlType.Action4, "Triangle" },
            { (int)InputControlType.LeftTrigger, "L1" }, { (int)InputControlType.RightTrigger, "R1" },
            { (int)InputControlType.Select, "Select" }, { (int)InputControlType.Start, "Start" },
        };

        static readonly Dictionary<int, string> XInputNames = new Dictionary<int, string>
        {
            { (int)InputControlType.Action1, "A" }, { (int)InputControlType.Action2, "B" },
            { (int)InputControlType.Action3, "X" }, { (int)InputControlType.Action4, "Y" },
            { (int)InputControlType.LeftBumper, "Left Bumper" }, { (int)InputControlType.RightBumper, "Right Bumper" },
            { (int)InputControlType.LeftTrigger, "Left Trigger" }, { (int)InputControlType.RightTrigger, "Right Trigger" },
            { (int)InputControlType.View, "View" }, { (int)InputControlType.Menu, "Menu" },
            { (int)InputControlType.LeftStickButton, "Left Stick Button" }, { (int)InputControlType.RightStickButton, "Right Stick Button" },
        };

        // Stick and d-pad names, as InControl's profiles give them (InputDeviceProfile's mappings).
        static readonly Dictionary<int, string> AxisNames = new Dictionary<int, string>
        {
            { (int)InputControlType.LeftStickUp, "Left Stick Up" }, { (int)InputControlType.LeftStickDown, "Left Stick Down" },
            { (int)InputControlType.LeftStickLeft, "Left Stick Left" }, { (int)InputControlType.LeftStickRight, "Left Stick Right" },
            { (int)InputControlType.RightStickUp, "Right Stick Up" }, { (int)InputControlType.RightStickDown, "Right Stick Down" },
            { (int)InputControlType.RightStickLeft, "Right Stick Left" }, { (int)InputControlType.RightStickRight, "Right Stick Right" },
            { (int)InputControlType.DPadUp, "DPad Up" }, { (int)InputControlType.DPadDown, "DPad Down" },
            { (int)InputControlType.DPadLeft, "DPad Left" }, { (int)InputControlType.DPadRight, "DPad Right" },
        };

        static Dictionary<int, int> Buttons { get { return Vita ? VitaButtons : XInputButtons; } }

        // Whether the platform's layout reports a control: the game's default bindings to others are left out.
        public static bool Offers(InputControlType control)
        {
            if (AxisNames.ContainsKey((int)control)) return true;
            if (!Vita && (control == InputControlType.LeftTrigger || control == InputControlType.RightTrigger)) return true;
            return Buttons.ContainsKey((int)control);
        }

        public static string ControlName(InputControlType control)
        {
            string name;
            if (AxisNames.TryGetValue((int)control, out name)) return name;
            if ((Vita ? VitaNames : XInputNames).TryGetValue((int)control, out name)) return name;
            return control.ToString();
        }

        public static bool IsStickDirection(InputControlType control)
        {
            return (control >= InputControlType.LeftStickUp && control <= InputControlType.LeftStickRight) ||
                   (control >= InputControlType.RightStickUp && control <= InputControlType.RightStickRight) ||
                   IsAxisPair(control);
        }

        // The signed axes (LeftStickX ...), which a rebinding never offers.
        public static bool IsAxisPair(InputControlType control)
        {
            return control >= InputControlType.LeftStickX && control <= InputControlType.DPadY;
        }

        static bool? inputLog;

        static bool InputLog
        {
            get
            {
                if (inputLog == null) inputLog = Environment.GetEnvironmentVariable("RADICAL_INCONTROL_LOG") == "1";
                return inputLog.Value;
            }
        }

        public sealed class Reader
        {
            public readonly int Joystick;
            public string Name { get; internal set; }
            public readonly InputDeviceStyle Style;
            public readonly float StickDeadZone;
            readonly bool vita;
            readonly float[] axes = new float[10];
            readonly string[] axisNames = new string[10];
            readonly bool[] axisDefined = new bool[10];
            readonly int firstButton;
            readonly bool separateTriggers;
            int polledFrame = -1;
            int[] logged;

            internal Reader(int joystick, string name, bool vita)
            {
                Joystick = joystick;
                Name = name;
                this.vita = vita;
                Style = vita ? InputDeviceStyle.PlayStationVita : InputDeviceStyle.XboxOne;
                // InControl's profiles: 0.25 for the PS Vita's sticks, 0.2 for the others.
                StickDeadZone = vita ? 0.25f : 0.2f;
                firstButton = (int)KeyCode.Joystick1Button0 + (joystick - 1) * 20;
                for (int a = 0; a < axes.Length; a++)
                {
                    axisNames[a] = "joystick " + joystick + " analog " + a;
                    axisDefined[a] = Defined(axisNames[a]);
                }
                separateTriggers = axisDefined[LeftTriggerAxis] && axisDefined[RightTriggerAxis];
            }

            static bool Defined(string axis)
            {
                try
                {
                    Input.GetAxisRaw(axis);
                    return true;
                }
                catch (ArgumentException)
                {
                    return false;
                }
            }

            // Reads the axes once a frame (the game updates its input from FixedUpdate, which can run more than once).
            internal void Poll()
            {
                if (polledFrame == Time.frameCount) return;
                polledFrame = Time.frameCount;
                for (int a = 0; a < axes.Length; a++)
                    axes[a] = axisDefined[a] ? Input.GetAxisRaw(axisNames[a]) : 0f;
                if (InputLog) Log();
            }

            // A stick's axis, up positive.
            internal float Axis(int axis)
            {
                float value = axes[axis];
                return axis == LeftY || axis == RightY ? -value : value;
            }

            internal float Control(InputControlType control)
            {
                switch (control)
                {
                    case InputControlType.DPadUp: return Math.Max(0f, axes[DPadY]);
                    case InputControlType.DPadDown: return Math.Max(0f, -axes[DPadY]);
                    case InputControlType.DPadLeft: return Math.Max(0f, -axes[DPadX]);
                    case InputControlType.DPadRight: return Math.Max(0f, axes[DPadX]);
                }
                if (!vita && (control == InputControlType.LeftTrigger || control == InputControlType.RightTrigger))
                {
                    // Each trigger's own axis when there is one: on the shared axis the two cancel (both held reads 0)
                    // and one hides the other (a full LT reads as RT released). Only without them, the shared axis.
                    bool left = control == InputControlType.LeftTrigger;
                    if (separateTriggers) return Mathf.Clamp01(axes[left ? LeftTriggerAxis : RightTriggerAxis]);
                    return left ? Math.Max(0f, axes[Triggers]) : Math.Max(0f, -axes[Triggers]);
                }
                int button;
                if (!(vita ? VitaButtons : XInputButtons).TryGetValue((int)control, out button)) return 0f;
                return Input.GetKey((KeyCode)(firstButton + button)) ? 1f : 0f;
            }

            void Log()
            {
                var now = new int[30];
                for (int b = 0; b < 20; b++) now[b] = Input.GetKey((KeyCode)(firstButton + b)) ? 1 : 0;
                for (int a = 0; a < axes.Length; a++) now[20 + a] = (int)Math.Round(axes[a] * 10f);
                if (logged != null)
                    for (int i = 0; i < now.Length; i++)
                        if (now[i] != logged[i])
                            Debug.Log("T2D_INPUT joystick " + Joystick + (i < 20 ? " button " + i + (now[i] == 1 ? " down" : " up")
                                                                                  : " analog " + (i - 20) + " " + (now[i] / 10f).ToString("0.0")));
                logged = now;
            }
        }

        static readonly Reader[] readers = new Reader[4];

        // The pads there are now. The PS Vita's own pad is always there: Unity names it only some seconds after the start.
        public static List<Reader> Scan()
        {
            var found = new List<Reader>();
            string[] names = Input.GetJoystickNames();
            for (int i = 0; i < readers.Length; i++)
            {
                string name = i < names.Length ? names[i] : null;
                bool present = !string.IsNullOrEmpty(name) || (Vita && i == 0);
                if (!present) continue;
                if (readers[i] == null) readers[i] = new Reader(i + 1, string.IsNullOrEmpty(name) ? "PS Vita" : name, Vita);
                else if (!string.IsNullOrEmpty(name)) readers[i].Name = name;
                found.Add(readers[i]);
            }
            return found;
        }
    }
}
