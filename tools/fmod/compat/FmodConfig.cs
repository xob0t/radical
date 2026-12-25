// Per-port configuration hooks and environment helpers for Radical's shared FMOD Studio runtime (C# 5).
// Copyright (c) 2026 xob0t (MIT License).

using System;
using System.Globalization;
using System.Runtime.CompilerServices;

namespace Radical.Fmod
{
    public enum FmodAbiVersion
    {
        // FMOD Studio 2.01 (e.g. 2.01.09): PARAMETER_DESCRIPTION has no trailing guid;
        // EventDescription_GetMinimumDistance / GetMaximumDistance / HasCue; EventInstance_TriggerCue.
        V201 = 201,
        // FMOD Studio 2.03 (e.g. 2.03.08): PARAMETER_DESCRIPTION ends with 16-byte guid;
        // EventDescription_GetMinMaxDistance / HasSustainPoint; EventInstance_KeyOff.
        V203 = 203,
    }

    [Flags]
    public enum FmodBusCategory
    {
        None = 0,
        Music = 1,
        Environment = 2,
        PlayerFeedback = 4,
    }

    public static class FmodConfig
    {
        // Native struct ABI version (controls PARAMETER_DESCRIPTION layout in FmodNative).
        public static FmodAbiVersion AbiVersion = FmodAbiVersion.V203;

        // Default output makeup gain on PC and PS Vita (1.0f = unity gain).
        public static float PcDefaultMakeupGain = 1f;
        public static float VitaDefaultMakeupGain = 1f;

        // Optional game-specific environment variable prefix (e.g. "RUBINITE_FMOD_" or "SIGNALIS_FMOD_"),
        // checked before "RADICAL_GAME_FMOD_".
        public static string EnvPrefix;

        // Log tag prefix used in diagnostic messages.
        public static string LogTag = "RADICAL_FMOD";

        // Name of the persistent DontDestroyOnLoad host GameObject.
        public static string HostObjectName = "RadicalFmod";

        // Optional custom loader returning the raw events.json text (overrides default StreamingAssets/dataPath/Resources lookup).
        public static Func<string> LoadEventsJson;

        // Optional bus classification callback: given (busPath, parentCategory), returns category flags for voice stealing/caps.
        public static Func<string, FmodBusCategory, FmodBusCategory> ClassifyBus;

        // Optional hot-cut predicate: when non-null and returning true, Update()/LateTick() skip redundant UpdateBuses()
        // calls when !BusesDirty and (Snapshots.Count == 0 || Lean).
        public static Func<bool> SkipCleanBusUpdates;

        // Optional runtime FSB5 encryption key provider. Called during FmodRuntime.Initialize() and passed to
        // Radical.Audio.SetFsb5Key without ever printing or logging the key.
        public static Func<string> GetFsb5Key;

        // Optional scene-name filter for ignoring transient transition scenes in sceneLoaded/sceneUnloaded hooks.
        public static Func<string, bool> IgnoreSceneName;

        // Default lean-mixer and Vita-reverb settings (overridable via RADICAL_GAME_FMOD_LEAN / RADICAL_AUDIO_REVERB).
        public static bool DefaultLean = true;
        public static bool DefaultReverbsOffOnVita = true;

        internal static string EnvGet(string suffix)
        {
            if (!string.IsNullOrEmpty(EnvPrefix))
            {
                string v = Environment.GetEnvironmentVariable(EnvPrefix + suffix);
                if (!string.IsNullOrEmpty(v)) return v.Trim();
            }
            string rad = Environment.GetEnvironmentVariable("RADICAL_GAME_FMOD_" + suffix);
            return !string.IsNullOrEmpty(rad) ? rad.Trim() : null;
        }

        internal static bool ParseBool(string raw, bool fallback)
        {
            if (string.IsNullOrEmpty(raw)) return fallback;
            string s = raw.Trim().ToLowerInvariant();
            if (s == "1" || s == "on" || s == "true" || s == "yes") return true;
            if (s == "0" || s == "off" || s == "false" || s == "no") return false;
            return fallback;
        }

        internal static int ParseInt(string raw, int fallback, int minVal, int maxVal)
        {
            if (string.IsNullOrEmpty(raw)) return fallback;
            int n;
            if (!int.TryParse(raw.Trim(), NumberStyles.Integer, CultureInfo.InvariantCulture, out n))
                return fallback;
            if (n < minVal) return minVal;
            if (n > maxVal) return maxVal;
            return n;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static string QueryRuntimeTarget()
        {
            return Radical.Runtime.Target();
        }

        internal static bool IsVita()
        {
            try
            {
                string target = QueryRuntimeTarget();
                return string.Equals(target, "vita", StringComparison.OrdinalIgnoreCase);
            }
            catch
            {
                return false;
            }
        }

        internal static bool IsBusPath(string path, string prefix)
        {
            if (string.IsNullOrEmpty(path) || string.IsNullOrEmpty(prefix)) return false;
            if (string.Equals(path, prefix, StringComparison.OrdinalIgnoreCase)) return true;
            return path.Length > prefix.Length &&
                   path[prefix.Length] == '/' &&
                   path.StartsWith(prefix, StringComparison.OrdinalIgnoreCase);
        }

        internal static FmodBusCategory DefaultClassifyBus(string path, FmodBusCategory parentCategory)
        {
            bool isMusic = ((parentCategory & FmodBusCategory.Music) != 0) || IsBusPath(path, "bus:/Music");
            if (isMusic) return FmodBusCategory.Music;
            bool isEnv = ((parentCategory & FmodBusCategory.Environment) != 0) ||
                         IsBusPath(path, "bus:/Ambience") ||
                         IsBusPath(path, "bus:/SFX/SFX_Environment");
            if (isEnv) return FmodBusCategory.Environment;
            bool isUi = ((parentCategory & FmodBusCategory.PlayerFeedback) != 0) ||
                        IsBusPath(path, "bus:/UI");
            return isUi ? FmodBusCategory.PlayerFeedback : FmodBusCategory.None;
        }
    }
}
