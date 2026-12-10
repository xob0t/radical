// The conformance runner: picks one probe from the command line, activates its root in the scene and writes what the
// probe logs, one line at a time, to the output file. The same build runs in Unity's player (which records the golden)
// and in Radical (which is compared with it): docs/conformance.md.
//
// Arguments (Unity's player reads them from its own command line; radical.exe passes everything after `--`):
//   -conf-probe <name>   the probe root to activate (a child of "Probes" in the scene)
//   -conf-case <name>    which of the probe's cases to run (Conf.Case; default "default")
//   -conf-out <path>     the output file
//   -conf-fps <n>        Unity only: Time.captureFramerate = n (Radical takes RADICAL_FIXED_DT=<n> instead)
//
// Values are written exactly: a float as its IEEE bits (f:3F800000), a double as d:<16 hex digits>, so no runtime's
// number formatting is involved. tools/conformance/conformance.py decodes them when it shows a difference.
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using UnityEngine;

namespace RadicalConformance
{
    public static class Conf
    {
        static StreamWriter s_out;
        static readonly StringBuilder s_line = new StringBuilder();
        // The frame (Time.frameCount) the probe finished on: lines of later frames are dropped, so the output doesn't
        // depend on which script's LateUpdate runs first on the last frame.
        public static int DoneFrame = -1;
        public static bool Done { get { return DoneFrame >= 0; } }
        public static string Case = "default";

        public static string Arg(string name)
        {
            string[] args = Environment.GetCommandLineArgs();
            for (int i = 0; i + 1 < args.Length; i++)
                if (args[i] == name) return args[i + 1];
            return null;
        }

        public static void Open(string path)
        {
            if (s_out != null || string.IsNullOrEmpty(path)) return;
            s_out = new StreamWriter(path, false, new UTF8Encoding(false));
            s_out.NewLine = "\n";
            s_out.AutoFlush = true;
        }

        public static void Line(string text)
        {
            if (s_out != null && (DoneFrame < 0 || Time.frameCount <= DoneFrame)) s_out.WriteLine(text);
        }

        public static void Close()
        {
            if (s_out == null) return;
            s_out.Flush();
            s_out.Dispose();
            s_out = null;
        }

        public static string F(float f) { return "f:" + BitConverter.ToInt32(BitConverter.GetBytes(f), 0).ToString("X8"); }
        public static string D(double d) { return "d:" + BitConverter.DoubleToInt64Bits(d).ToString("X16"); }
        public static string B(bool b) { return b ? "1" : "0"; }
        public static string V(Vector2 v) { return F(v.x) + "," + F(v.y); }
        public static string V(Vector3 v) { return F(v.x) + "," + F(v.y) + "," + F(v.z); }
        public static string Q(Quaternion q) { return F(q.x) + "," + F(q.y) + "," + F(q.z) + "," + F(q.w); }
        // Physics results to 1e-4 units: Box2D builds may differ in the last bits of a solved position.
        public static string P(float f) { return "p:" + Mathf.RoundToInt(f * 10000f).ToString(); }

        // A line under construction: Begin("tag"), then Add("key", value)..., then End().
        public static void Begin(string tag) { s_line.Length = 0; s_line.Append(tag); }
        public static void Add(string key, string value) { s_line.Append(' ').Append(key).Append('=').Append(value); }
        public static void Add(string key, int value) { Add(key, value.ToString()); }
        public static void End() { Line(s_line.ToString()); s_line.Length = 0; }
    }
}
