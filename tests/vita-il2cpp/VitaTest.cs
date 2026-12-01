// Radical Vita gate 1: a stripped IL2CPP test program for the PS Vita.
//
// It exercises the runtime features a Unity game leans on (allocation, strings, generics, interfaces, delegates,
// exceptions, boxing, collections, static constructors, P/Invoke, threads and monitors, finalizers, the GC under
// load) and measures what they cost. The host (il2cpp-vita/host/main.c) boots IL2CPP and calls Program.Main.
// Every line goes through the native rt_log, which writes ux0:data/radical-il2cpp-test/log.txt.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace AOT
{
    // IL2CPP looks for an attribute with this name on a static method before it will marshal a delegate to it.
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class MonoPInvokeCallbackAttribute : Attribute
    {
        public MonoPInvokeCallbackAttribute(Type type) { }
    }
}

namespace Unity.IL2CPP.CompilerServices
{
    // The IL2CPP converter reads this attribute by name (our own declaration, the shape Unity documents).
    public enum Option
    {
        NullChecks = 1,
        ArrayBoundsChecks = 2,
        DivideByZeroChecks = 3,
    }

    [AttributeUsage(AttributeTargets.Class | AttributeTargets.Method, Inherited = false, AllowMultiple = true)]
    public class Il2CppSetOptionAttribute : Attribute
    {
        public Option Option { get; private set; }
        public object Value { get; private set; }
        public Il2CppSetOptionAttribute(Option option, object value) { Option = option; Value = value; }
    }
}

namespace VitaTest
{
    [StructLayout(LayoutKind.Sequential)]
    public struct Vec3
    {
        public float X, Y, Z;
    }

    // Returned through a hidden pointer under the ARM AAPCS (larger than 4 bytes and not a homogeneous float aggregate).
    [StructLayout(LayoutKind.Sequential)]
    public struct Mixed
    {
        public int A;
        public double B;
        public long C;
        public byte D;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MemStats
    {
        public long GcHeap;       // il2cpp_gc_get_heap_size
        public long GcUsed;       // il2cpp_gc_get_used_size
        public long MallocArena;  // newlib's heap in use (mallinfo uordblks)
        public long MallocTotal;  // newlib's heap reserved (mallinfo arena)
        public long FreeUser;     // sceKernelGetFreeMemorySize: user main memory free
        public long FreeCdram;
        public long FreePhycont;
    }

    // Stop-the-world pauses measured by the GC's platform layer (il2cpp-vita/gc/vita_platform.inc).
    [StructLayout(LayoutKind.Sequential)]
    public struct GcPauses
    {
        public long Pauses;
        public long WorldUsTotal;  // world stopped: suspend, mark, resume
        public long WorldUsMax;
        public long SuspendUsMax;  // suspending the other threads and reading their registers
        public long ThreadsSuspended;
        public long ArenaBytes;    // the GC heap's kernel memory blocks
    }

    public delegate int IntCallback(int value);

    static class Native
    {
        [DllImport("__Internal")] public static extern void rt_log([MarshalAs(UnmanagedType.LPStr)] string line);
        [DllImport("__Internal")] public static extern Vec3 rt_make_vec3(float x, float y, float z);
        [DllImport("__Internal")] public static extern Mixed rt_make_mixed(int a, double b, long c);
        [DllImport("__Internal")] public static extern int rt_strlen([MarshalAs(UnmanagedType.LPStr)] string s);
        [DllImport("__Internal")] public static extern void rt_mem_stats(out MemStats stats);
        [DllImport("__Internal")] public static extern int rt_call_callback(IntCallback callback, int value);
        [DllImport("__Internal")] public static extern long rt_ticks_us();
        [DllImport("__Internal")] public static extern long rt_bench_native(int kind, int n);
        [DllImport("__Internal")] public static extern void rt_gc_inject_context_faults(int n);
        [DllImport("__Internal")] public static extern long rt_gc_stop_retries();
        [DllImport("__Internal")] public static extern int rt_gc_enter_reused_rep_gap(int uidOnly);
        [DllImport("__Internal")] public static extern int rt_gc_finish_reused_rep_gap();
        [DllImport("__Internal")] public static extern int rt_scenario();
        [DllImport("__Internal")] public static extern int rt_baselib_selftest();
        [DllImport("__Internal")] public static extern void rt_baselib_invalid_semaphore();
        [DllImport("__Internal")] public static extern void rt_gc_pauses(out GcPauses pauses, int reset);
        [DllImport("__Internal")] public static extern int rt_rename([MarshalAs(UnmanagedType.LPStr)] string from, [MarshalAs(UnmanagedType.LPStr)] string to);
        [DllImport("__Internal")] public static extern int rt_write_raw_file([MarshalAs(UnmanagedType.LPStr)] string path, [MarshalAs(UnmanagedType.LPStr)] string text);
        [DllImport("__Internal")] public static extern int rt_remove_raw_file([MarshalAs(UnmanagedType.LPStr)] string path);
    }

    // ---- Types for the tests ----

    public interface IShape
    {
        double Area();
        string Name { get; }
    }

    public sealed class Circle : IShape
    {
        readonly double r;
        public Circle(double r) { this.r = r; }
        public double Area() => Math.PI * r * r;
        public string Name => "circle";
    }

    public sealed class Rect : IShape
    {
        readonly double w, h;
        public Rect(double w, double h) { this.w = w; this.h = h; }
        public double Area() => w * h;
        public string Name => "rect";
    }

    public abstract class Visitor
    {
        public abstract string Visit<T>(T value);
    }

    public class TypeNameVisitor : Visitor
    {
        public override string Visit<T>(T value) => typeof(T).Name + ":" + value;
    }

    public class LoudVisitor : TypeNameVisitor
    {
        public override string Visit<T>(T value) => base.Visit(value).ToUpperInvariant();
    }

    public interface ICounter { int Next(); }

    public sealed class Counter : ICounter
    {
        int n;
        public int Next() => ++n;
    }

    public struct Pair<TA, TB>
    {
        public TA A;
        public TB B;
        public Pair(TA a, TB b) { A = a; B = b; }
        public override string ToString() => "(" + A + ", " + B + ")";
    }

    public static class StaticInit
    {
        public static readonly List<string> Order = new List<string>();
    }

    public class WithCctor
    {
        public static int Value;
        static WithCctor()
        {
            StaticInit.Order.Add("WithCctor");
            Value = 42;
        }
        public static int Get() => Value;
    }

    public class Lazy2
    {
        public static readonly int Value = Compute();
        static int Compute()
        {
            StaticInit.Order.Add("Lazy2");
            return WithCctor.Get() + 1;
        }
    }

    public class TestException : Exception
    {
        public readonly int Code;
        public TestException(string message, int code) : base(message) { Code = code; }
    }

    public class Finalizable
    {
        public static int Finalized;
        public readonly byte[] Payload = new byte[64];
        ~Finalizable() { Interlocked.Increment(ref Finalized); }
    }

    // A node of the large live graph. Each one carries a payload so the checksum catches a freed and reused node.
    public sealed class Node
    {
        public Node Left, Right;
        public int Value;
        public string Label;
        public int[] Data;
    }

    // ---- The program ----

    public static class Program
    {
        static int passed, failed;
        static readonly Stopwatch clock = Stopwatch.StartNew();

        public static void Log(string line) => Native.rt_log(line);

        static void Check(string name, bool ok, string detail = null)
        {
            if (ok)
                passed++;
            else
                failed++;
            Log((ok ? "PASS " : "FAIL ") + name + (detail != null ? " (" + detail + ")" : ""));
        }

        static string PauseReport(GcPauses before, GcPauses after)
        {
            return (after.Pauses - before.Pauses) + " collections, world stopped " +
                ((after.WorldUsTotal - before.WorldUsTotal) / 1000.0).ToString("F1") + " ms in all, longest " +
                (after.WorldUsMax / 1000.0).ToString("F2") + " ms (suspending threads at most " + (after.SuspendUsMax / 1000.0).ToString("F3") + " ms)";
        }

        static void Run(string name, Action test)
        {
            Native.rt_gc_pauses(out var pausesBefore, 1);
            long start = clock.ElapsedTicks;
            try
            {
                test();
            }
            catch (Exception e)
            {
                failed++;
                Log("FAIL " + name + " threw " + e.GetType().FullName + ": " + e.Message);
                Log(e.StackTrace ?? "(no stack trace)");
            }
            long elapsed = clock.ElapsedTicks - start;
            Native.rt_gc_pauses(out var pausesAfter, 0);
            Log("TIME " + name + " " + Ms(elapsed) + " ms; GC: " + PauseReport(pausesBefore, pausesAfter));
        }

        static string Ms(long ticks) => (ticks * 1000.0 / Stopwatch.Frequency).ToString("F3");
        static double Ns(long ticks, long count) => ticks * 1e9 / Stopwatch.Frequency / count;

        static string Mem(string when)
        {
            Native.rt_mem_stats(out var m);
            return string.Format("MEM {0}: gc_heap={1:F2}MB gc_used={2:F2}MB total_memory={3:F2}MB malloc_used={4:F2}MB malloc_arena={5:F2}MB free_user={6:F2}MB free_cdram={7:F2}MB free_phycont={8:F2}MB collections={9}",
                when, m.GcHeap / 1048576.0, m.GcUsed / 1048576.0, GC.GetTotalMemory(false) / 1048576.0,
                m.MallocArena / 1048576.0, m.MallocTotal / 1048576.0, m.FreeUser / 1048576.0, m.FreeCdram / 1048576.0,
                m.FreePhycont / 1048576.0, GC.CollectionCount(0));
        }

        static long peakGcHeap;

        static void NotePeak()
        {
            Native.rt_mem_stats(out var m);
            if (m.GcHeap > peakGcHeap)
                peakGcHeap = m.GcHeap;
        }

        public static int Main()
        {
            Log("radical vita-il2cpp test: start, Stopwatch.Frequency=" + Stopwatch.Frequency + ", IntPtr.Size=" + IntPtr.Size);
            Log(Mem("start"));
            int scenario = Native.rt_scenario();
            if (scenario != 0)
                return RunScenario(scenario);

            Run("strings", TestStrings);
            Run("double-parse-diag", TestDoubleParseDiag);
            Run("generics", TestGenerics);
            Run("interfaces-delegates", TestInterfacesAndDelegates);
            Run("exceptions", TestExceptions);
            Run("boxing", TestBoxing);
            Run("collections", TestCollections);
            Run("linq", TestLinq);
            Run("static-ctors", TestStaticConstructors);
            Run("arithmetic", TestArithmetic);
            Run("baselib-contracts", TestBaselib);
#if !NO_PLATFORM_TEST
            Run("platform", TestPlatform);
#endif
            Run("pinvoke", TestPInvoke);
            Run("exception-across-native", TestExceptionAcrossNative);
            Run("threads-monitor", TestThreads);
            Run("gc-stress-threads", TestGcStressThreads);
            Run("gc-reused-rep-stale-bounds", TestGcReusedThreadRepStaleBounds);
            Run("gc-stop-retry", TestGcStopRetry);
            Run("finalizers", TestFinalizers);
            Run("gc-pause-scaling", TestGcPauseScaling);
            Run("gc-under-load", TestGcUnderLoad);
            Run("gc-with-second-mutator", TestGcWithSecondMutator);

            Log("---- benchmarks (emulator numbers if run on Vita3K) ----");
            Run("bench-interface-call", BenchInterfaceCall);
            Run("bench-virtual-call", BenchVirtualCall);
            Run("bench-alloc", BenchAlloc);
            Run("bench-exception", BenchException);
            Run("bench-string-format", BenchStringFormat);
            Run("bench-dictionary", BenchDictionary);
            Run("bench-native", BenchNative);

            Log(Mem("end"));
            Native.rt_mem_stats(out var endStats);
            Native.rt_gc_pauses(out var endPauses, 0);
            Log("MEM peak gc_heap=" + (Math.Max(peakGcHeap, endStats.GcHeap) / 1048576.0).ToString("F2") + "MB (Boehm doesn't return heap here, so the final heap is the peak), " +
                "GC heap memory blocks=" + (endPauses.ArenaBytes / 1048576.0).ToString("F1") + "MB, collections=" + endPauses.Pauses +
                ", world stopped " + (endPauses.WorldUsTotal / 1000.0).ToString("F1") + " ms in all");
            Log("RESULT passed=" + passed + " failed=" + failed + " total_ms=" + Ms(clock.ElapsedTicks));
            return failed;
        }

        // ---- Fault scenarios (emu.sh --scenario NAME): each must end the process with a clear abort ----

        static int RunScenario(int scenario)
        {
            if (scenario == 1)
            {
                var spinner = new Thread(() =>
                {
                    for (;;)
                    {
                        var junk = new int[32];
                        junk[0] = 1;
                    }
                });
                spinner.IsBackground = true;
                spinner.Start();
                Thread.Sleep(50);
                Log("SCENARIO gc-context-abort: every thread-context read now fails; expecting an abort after the retries");
                Native.rt_gc_inject_context_faults(1000000);
                GC.Collect();
                Log("SCENARIO gc-context-abort: FAIL, the collection returned");
                return 1;
            }
            if (scenario == 2)
            {
                Native.rt_baselib_invalid_semaphore();
                return 1;
            }
            if (scenario == 3)
            {
                var vals = new List<int>();
                for (int i = 0; i < 4; i++)
                {
                    var rng = new Random();
                    vals.Add(rng.Next());
                    vals.Add(rng.Next());
                }
                Log("SCENARIO fixed-dt-random: " + string.Join(",", vals));
                return 0;
            }
            Log("SCENARIO unknown name in scenario.txt");
            return 2;
        }

        // ---- Tests ----

        static void TestStrings()
        {
            string s = "Hello" + ", " + "Vita";
            Check("concat", s == "Hello, Vita", s);
            Check("format-int", string.Format("{0:D5}|{1,6}|{2:X}", 42, "ab", 255) == "00042|    ab|FF", string.Format("{0:D5}|{1,6}|{2:X}", 42, "ab", 255));
            string f = (3.25).ToString("F2", System.Globalization.CultureInfo.InvariantCulture);
            Check("format-double", f == "3.25", f);
            string interp = $"{1 + 2} and {"x".PadLeft(3, '-')} and {12.5:0.0}";
            Check("interpolation", interp == "3 and --x and 12.5", interp);
            var sb = new StringBuilder();
            for (int i = 0; i < 1000; i++)
                sb.Append(i % 10);
            Check("stringbuilder", sb.Length == 1000 && sb[999] == '9');
            Check("split-join", string.Join("+", "a,b,,c".Split(',')) == "a+b++c");
            var inv = System.Globalization.CultureInfo.InvariantCulture;
            int parsedInt = int.Parse("-12345");
            Check("parse-int", parsedInt == -12345, parsedInt.ToString());
            double parsedDouble = double.Parse("2.5", inv);
            Check("parse-double", parsedDouble == 2.5, parsedDouble.ToString("R", inv));
            double parsedExp = double.Parse("-1.25e3", inv);
            Check("parse-double-exponent", parsedExp == -1250.0, parsedExp.ToString("R", inv));
            float parsedFloat = float.Parse("0.1", inv);
            Check("parse-float", parsedFloat == 0.1f, parsedFloat.ToString("R", inv));
            Check("unicode", "été".ToUpperInvariant() == "ÉTÉ" && Encoding.UTF8.GetByteCount("é") == 2);
            Check("compare", string.CompareOrdinal("abc", "abd") < 0 && "ABC".Equals("abc", StringComparison.OrdinalIgnoreCase));
            Check("substring-indexof", "the quick brown fox".Substring(4, 5) == "quick" && "the quick brown fox".IndexOf("fox") == 16);
            Check("long-tostring", long.MinValue.ToString() == "-9223372036854775808");
            Check("float-roundtrip", float.Parse((1.0f / 3).ToString("R", System.Globalization.CultureInfo.InvariantCulture), System.Globalization.CultureInfo.InvariantCulture) == 1.0f / 3);
        }

        static volatile int shiftBy = 3;

        // Diagnostics for double parsing: the values it gets wrong, and the 64-bit primitives NumberToDouble uses.
        static void TestDoubleParseDiag()
        {
            var inv = System.Globalization.CultureInfo.InvariantCulture;
            foreach (var text in new[] { "1", "2", "2.5", "10", "25", "100", "1000", "0.5", "0.25", "1e1", "1250", "123456789", "1234567890123" })
            {
                double d = double.Parse(text, inv);
                float f = float.Parse(text, inv);
                Log("DIAG parse " + text + " -> double bits 0x" + BitConverter.DoubleToInt64Bits(d).ToString("X16") + " (" + d.ToString("R", inv) + "), float " + f.ToString("R", inv));
            }
            ulong a = 0xA000000000000000UL;
            int n = shiftBy;
            Log("DIAG shifts: a>>n=0x" + (a >> n).ToString("X16") + " a<<n=0x" + (a << n).ToString("X16") + " a>>(n+32)=0x" + (a >> (n + 32)).ToString("X16") +
                " a<<(n+32)=0x" + (a << (n + 32)).ToString("X16") + " (long)a>>n=0x" + ((long)a >> n).ToString("X16"));
            uint x = 0xFFFFFFFBu, y = 0xDEADBEEFu;
            ulong prod = (ulong)x * (ulong)y;
            ulong m1 = 0x123456789ABCDEF0UL + (ulong)(n - 3), m2 = 0x0FEDCBA987654321UL;
            ulong big = unchecked(m1 * m2);
            Log("DIAG mul: 32x32=0x" + prod.ToString("X16") + " (want 0xDEADBEEAA69B4555) 64x64=0x" + big.ToString("X16") + " (want 0x2236D88FE5618CF0)");
            Log("DIAG bits->double 0x4004000000000000 = " + BitConverter.Int64BitsToDouble(0x4004000000000000L).ToString("R", inv) +
                ", (double)25UL=" + ((double)(ulong)(25 + n - 3)).ToString("R", inv) + ", 2.5*10=" + (2.5 * (10 + n - 3)).ToString("R", inv));
            Check("diag-mul", prod == 0xDEADBEEAA69B4555UL && big == 0x2236D88FE5618CF0UL);
            Check("diag-shift", (a >> n) == 0x1400000000000000UL && (a << n) == 0 && (a >> (n + 32)) == 0x14000000UL);
        }

        static volatile int vInt;
        static volatile float vFloat;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static double D(double x) => x;  // keeps the compiler from folding the conversions below

        [MethodImpl(MethodImplOptions.NoInlining)]
        static int Div(int a, int b) => a / b;

        [MethodImpl(MethodImplOptions.NoInlining)]
        static int Rem(int a, int b) => a % b;

        [Unity.IL2CPP.CompilerServices.Il2CppSetOption(Unity.IL2CPP.CompilerServices.Option.DivideByZeroChecks, true)]
        [MethodImpl(MethodImplOptions.NoInlining)]
        static int DivChecked(int a, int b) => a / b;

        // C# semantics the emitted C++ has to keep under our compiler flags: shift counts masked to the operand
        // width, arithmetic right shifts of signed values, truncating division and remainder, and in-range
        // floating-point conversions truncating toward zero. Out-of-range conversions are unspecified in C#
        // (unchecked) and are logged; checked ones must throw.
        static void TestArithmetic()
        {
            int n = shiftBy + 30;  // 33, at run time
            Check("shl-int-masks-count", (1 << n) == 2 && (1 << -1) == int.MinValue, (1 << n).ToString());
            Check("shr-int-arithmetic", (int.MinValue >> (n - 2)) == -1 && (-8 >> (n - 32)) == -4);
            Check("shr-uint-logical", (0x80000000u >> (n - 2)) == 1u && (0xFFFFFFFFu >> n) == 0x7FFFFFFFu);
            Check("shl-long-masks-count", (1L << (n + 32)) == 2L && (1L << (n + 30)) == 1L << 63, (1L << (n + 32)).ToString());
            Check("shr-long-arithmetic", (long.MinValue >> (n + 30)) == -1L && (-1L >> (n + 37)) == -1L);
            Check("shr-ulong-logical", (0x8000000000000000UL >> (n + 30)) == 1UL);
            Check("div-truncates", Div(-7, 2) == -3 && Rem(-7, 2) == -1 && Div(7, -2) == -3 && Rem(7, -2) == 1);
            long big = long.MaxValue - n;
            Check("div-long", big / 3 == 3074457345618258591L && big % 1000 == 774L && -big / 7 == -1317624576693539396L, (big / 3).ToString());
            ulong ubig = ulong.MaxValue - (ulong)n;
            Check("div-ulong", ubig / 7 == 2635249153387078797UL && ubig % 10 == 2UL, (ubig / 7).ToString());
            uint ux = 0xFFFFFFF0u + (uint)(n - 33);
            Check("div-uint", ux / 3 == 1431655760u && ux % 7 == 2u, (ux / 3).ToString());

            // int.MinValue / -1: ECMA-335 requires an ArithmeticException. IL2CPP emits a plain C++ division (its
            // DivideByZeroChecks option only checks for zero), so on ARM it gives libgcc's __aeabi_idiv result.
            string minDiv;
            try { minDiv = Div(int.MinValue, -1).ToString(); }
            catch (Exception e) { minDiv = e.GetType().Name; }
            string minDivChecked;
            try { minDivChecked = DivChecked(int.MinValue, -1).ToString(); }
            catch (Exception e) { minDivChecked = e.GetType().Name; }
            Log("INFO int.MinValue / -1 (ECMA: ArithmeticException): IL2CPP unchecked " + minDiv + ", with DivideByZeroChecks " + minDivChecked);
            Check("div-min-by-minus-one-pinned", minDiv == "-2147483648" && minDivChecked == "-2147483648", minDiv + "/" + minDivChecked);

            Check("conv-in-range", (int)D(2.9) == 2 && (int)D(-2.9) == -2 && (long)D(-1.5) == -1L && (uint)D(3e9) == 3000000000u &&
                (ulong)D(1e19) == 10000000000000000000UL && (long)D(-9.0e18) == -9000000000000000000L && (int)(vFloat + 7.75f) == 7,
                ((uint)D(3e9)).ToString() + " " + ((ulong)D(1e19)).ToString());

            // Unchecked out-of-range conversions are unspecified in C#. These are the values IL2CPP's cast helpers give
            // on this build (ARM VCVT saturation; libgcc's __aeabi_d2lz for 64-bit; IL2CPP maps +inf to int.MinValue),
            // pinned so a compiler or flag change shows up. x64 builds give 0x80000000/0x8000000000000000 instead.
            string uncheckedOut = (int)D(double.NaN) + " " + (int)D(double.PositiveInfinity) + " " + (int)D(double.NegativeInfinity) + " " +
                (int)D(1e20) + " " + (int)D(-1e20) + " " + (long)D(1e30) + " " + (long)D(double.NaN) + " " + (uint)D(-1.5) + " " + (uint)D(5e9);
            Log("INFO out-of-range double->int, NaN +inf -inf 1e20 -1e20 ->int, 1e30 NaN ->long, -1.5 5e9 ->uint: " + uncheckedOut);
            Check("conv-out-of-range-pinned", uncheckedOut == "0 -2147483648 -2147483648 2147483647 -2147483648 -1 0 4294967295 4294967295", uncheckedOut);

            // Checked conversions: for conv.ovf.i4 from a double, il2cpp.exe 6000.0.60f1 emits only
            // `if (v > 2147483647.0) throw OverflowException`, then the unchecked cast. So there is no lower-bound check
            // (-1e20 gives int.MinValue), NaN never throws, and 2147483647.9 does, where ECMA truncates first. This is
            // the converter's output, the same on every IL2CPP platform, pinned here.
            var outcomes = new StringBuilder();
            foreach (double v in new[] { 1e20, -1e20, double.NaN, double.PositiveInfinity, 2147483648.0, 2147483647.9, -2147483648.9, 2147483647.0, -5.5 })
            {
                try { outcomes.Append(checked((int)D(v))); }
                catch (OverflowException) { outcomes.Append("ovf"); }
                outcomes.Append(' ');
            }
            string checkedOut = outcomes.ToString().Trim();
            Log("INFO checked double->int of 1e20 -1e20 NaN +inf 2147483648 2147483647.9 -2147483648.9 2147483647 -5.5 (ECMA: ovf ovf ovf ovf ovf 2147483647 -2147483648 2147483647 -5): " + checkedOut);
            Check("conv-checked-pinned", checkedOut == "ovf -2147483648 0 ovf ovf ovf -2147483648 2147483647 -5", checkedOut);
        }

        static void TestBaselib()
        {
            int failures = Native.rt_baselib_selftest();
            Check("baselib-selftest", failures == 0, failures + " failures");
        }

        static T Max<T>(T a, T b) where T : IComparable<T> => a.CompareTo(b) >= 0 ? a : b;

        static void TestGenerics()
        {
            Check("generic-method-int", Max(3, 7) == 7);
            Check("generic-method-string", Max("pear", "apple") == "pear");
            Visitor v = new TypeNameVisitor();
            Check("gvm-int", v.Visit(5) == "Int32:5", v.Visit(5));
            Check("gvm-string", v.Visit("x") == "String:x");
            Visitor loud = new LoudVisitor();
            Check("gvm-override-chain", loud.Visit(2.5) == "DOUBLE:2.5", loud.Visit(2.5));
            Check("gvm-struct", v.Visit(new Pair<int, string>(1, "a")) == "Pair`2:(1, a)", v.Visit(new Pair<int, string>(1, "a")));
            var p = new Pair<long, double>(1L << 40, 0.5);
            Check("generic-struct", p.A == 1L << 40 && p.B == 0.5);
            var nested = new List<Dictionary<string, List<int>>> { new Dictionary<string, List<int>> { ["k"] = new List<int> { 1, 2, 3 } } };
            Check("nested-generics", nested[0]["k"].Sum() == 6);
            Check("default-of-t", Default<int>() == 0 && Default<string>() == null);
        }

        static T Default<T>() => default(T);

        static void TestInterfacesAndDelegates()
        {
            IShape[] shapes = { new Circle(1), new Rect(2, 3), new Circle(2) };
            double total = 0;
            foreach (var shape in shapes)
                total += shape.Area();
            Check("interface-dispatch", Math.Abs(total - (Math.PI * 5 + 6)) < 1e-9, total.ToString());
            Func<int, int> square = x => x * x;
            Func<int, int> composed = x => square(x) + 1;
            Check("lambda", composed(5) == 26);
            int captured = 10;
            Action add = () => captured += 5;
            add();
            add();
            Check("closure", captured == 20);
            Action multi = null;
            int calls = 0;
            multi += () => calls++;
            multi += () => calls += 10;
            multi();
            Check("multicast", calls == 11);
            Func<string, int> method = int.Parse;
            Check("method-group", method("77") == 77);
            Predicate<IShape> isRect = s => s is Rect;
            Check("predicate", Array.FindAll(shapes, isRect).Length == 1);
            EventHandler<EventArgs> handler = null;
            bool fired = false;
            handler += (o, e) => fired = true;
            handler(null, EventArgs.Empty);
            Check("event-handler", fired);
        }

        static int depth;

        static void Thrower(int level)
        {
            if (level == 0)
                throw new TestException("deep", 7);
            depth++;
            try
            {
                Thrower(level - 1);
            }
            finally
            {
                depth--;
            }
        }

        static void TestExceptions()
        {
            bool caught = false;
            try
            {
                throw new InvalidOperationException("simple");
            }
            catch (InvalidOperationException e)
            {
                caught = e.Message == "simple";
            }
            Check("throw-catch", caught);

            int code = 0;
            depth = 0;
            try
            {
                Thrower(20);
            }
            catch (TestException e)
            {
                code = e.Code;
            }
            Check("deep-unwind-finally", code == 7 && depth == 0, "code=" + code + " depth=" + depth);

            var order = new StringBuilder();
            try
            {
                try
                {
                    try
                    {
                        order.Append('a');
                        throw new ArgumentException("inner");
                    }
                    finally
                    {
                        order.Append('b');
                    }
                }
                catch (ArgumentException e)
                {
                    order.Append('c');
                    throw new InvalidOperationException("outer", e);
                }
                finally
                {
                    order.Append('d');
                }
            }
            catch (InvalidOperationException e)
            {
                order.Append(e.InnerException is ArgumentException ? 'e' : 'x');
            }
            Check("nested-rethrow-order", order.ToString() == "abcde", order.ToString());

            bool filtered = false;
            try
            {
                throw new TestException("filter", 3);
            }
            catch (TestException e) when (e.Code == 3)
            {
                filtered = true;
            }
            Check("exception-filter", filtered);

            bool rethrown = false;
            try
            {
                try
                {
                    throw new FormatException("re");
                }
                catch (FormatException)
                {
                    throw;
                }
            }
            catch (FormatException e)
            {
                rethrown = e.Message == "re";
            }
            Check("rethrow", rethrown);

            object nothing = null;
            bool nre = false;
            try
            {
                nothing.GetHashCode();
            }
            catch (NullReferenceException)
            {
                nre = true;
            }
            Check("null-reference", nre);

            int[] small = new int[2];
            bool ioor = false;
            try
            {
                small[Environment.TickCount > 0 ? 5 : 5] = 1;
            }
            catch (IndexOutOfRangeException)
            {
                ioor = true;
            }
            Check("index-out-of-range", ioor);

            // IL2CPP emits no divide-by-zero check unless asked (Il2CppSetOption DivideByZeroChecks), as in Unity's
            // own builds; integer division by zero then gives whatever the CPU or libgcc returns.
            int unchecked10 = DivideUnchecked(10, small[0]);
            Log("INFO divide-by-zero without IL2CPP's check: 10 / 0 = " + unchecked10);
            bool div = false;
            try
            {
                Log("unreachable " + DivideChecked(10, small[0]));
            }
            catch (DivideByZeroException)
            {
                div = true;
            }
            Check("divide-by-zero-checked", div);

            bool cast = false;
            try
            {
                object o = Environment.TickCount != 0 ? "str" : (object)new Circle(1);
                Log("unreachable " + ((IShape)o).Name);
            }
            catch (InvalidCastException)
            {
                cast = true;
            }
            Check("invalid-cast", cast);

            string trace = null;
            try
            {
                Thrower(2);
            }
            catch (Exception e)
            {
                trace = e.StackTrace;
            }
            Check("stack-trace", trace != null, trace == null ? "null" : trace.Replace("\n", " | "));
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static int DivideUnchecked(int a, int b) => a / b;

        [Unity.IL2CPP.CompilerServices.Il2CppSetOption(Unity.IL2CPP.CompilerServices.Option.DivideByZeroChecks, true)]
        [MethodImpl(MethodImplOptions.NoInlining)]
        static int DivideChecked(int a, int b) => a / b;

        static void TestBoxing()
        {
            object boxed = 42;
            Check("box-unbox", (int)boxed == 42 && boxed is int && boxed.GetType() == typeof(int));
            object boxedStruct = new Pair<int, int>(1, 2);
            var unboxed = (Pair<int, int>)boxedStruct;
            Check("box-struct", unboxed.A == 1 && unboxed.B == 2);
            IComparable cmp = 5;
            Check("box-interface", cmp.CompareTo(4) > 0);
            int? nullable = 5;
            object boxedNullable = nullable;
            int? empty = null;
            Check("box-nullable", boxedNullable is int && (object)empty == null);
            var list = new System.Collections.ArrayList { 1, "two", 3.0 };
            Check("arraylist", (int)list[0] + (int)(double)list[2] == 4);
            Check("enum-box", ((object)DayOfWeek.Friday).ToString() == "Friday" && Enum.Parse(typeof(DayOfWeek), "Monday").Equals(DayOfWeek.Monday));
        }

        static void TestCollections()
        {
            var arr = new int[1000];
            for (int i = 0; i < arr.Length; i++)
                arr[i] = (i * 7919) % 1000;
            Array.Sort(arr);
            bool sorted = true;
            for (int i = 1; i < arr.Length; i++)
                sorted &= arr[i - 1] <= arr[i];
            Check("array-sort", sorted);
            var multi = new int[3, 4];
            multi[2, 3] = 9;
            Check("multidim-array", multi[2, 3] == 9 && multi.GetLength(1) == 4);
            var jag = new string[3][];
            jag[1] = new[] { "a", "b" };
            Check("jagged-array", jag[1][1] == "b" && jag[0] == null);

            var list = new List<int>();
            for (int i = 0; i < 10000; i++)
                list.Add(i);
            list.RemoveAll(x => x % 2 == 1);
            Check("list", list.Count == 5000 && list[4999] == 9998);
            var dict = new Dictionary<string, int>();
            for (int i = 0; i < 5000; i++)
                dict["key" + i] = i;
            int got;
            Check("dictionary", dict.Count == 5000 && dict.TryGetValue("key4321", out got) && got == 4321 && !dict.ContainsKey("nope"));
            var set = new HashSet<long>();
            for (long i = 0; i < 1000; i++)
                set.Add(i * i % 97);
            Check("hashset", set.Count == 49, set.Count.ToString());
            var queue = new Queue<string>();
            queue.Enqueue("x");
            queue.Enqueue("y");
            var stack = new Stack<int>(new[] { 1, 2, 3 });
            Check("queue-stack", queue.Dequeue() == "x" && stack.Pop() == 3);
            var sortedDict = new SortedDictionary<int, string> { [3] = "c", [1] = "a", [2] = "b" };
            Check("sorted-dictionary", string.Concat(sortedDict.Values) == "abc");
            var keyStruct = new Dictionary<Pair<int, int>, string> { [new Pair<int, int>(1, 2)] = "p" };
            Check("struct-key", keyStruct[new Pair<int, int>(1, 2)] == "p");
        }

        static void TestLinq()
        {
            var numbers = Enumerable.Range(1, 100).ToList();
            Check("linq-where-sum", numbers.Where(n => n % 3 == 0).Sum() == 1683);
            var groups = numbers.GroupBy(n => n % 4).OrderBy(g => g.Key).Select(g => g.Count()).ToArray();
            Check("linq-group", groups.Length == 4 && groups.All(c => c == 25));
            var words = new[] { "delta", "alpha", "charlie", "bravo" };
            Check("linq-orderby", string.Join(",", words.OrderBy(w => w)) == "alpha,bravo,charlie,delta");
            Check("linq-any-first", words.Any(w => w.StartsWith("c")) && words.First(w => w.Length == 5) == "delta");
            IEnumerable<int> Yield()
            {
                for (int i = 0; i < 5; i++)
                    yield return i * i;
            }
            Check("iterator", string.Join(" ", Yield()) == "0 1 4 9 16");
        }

        static void TestStaticConstructors()
        {
            int lazy = Lazy2.Value;
            Check("static-ctor-value", lazy == 43 && WithCctor.Value == 42);
            Check("static-ctor-order", string.Join(",", StaticInit.Order) == "Lazy2,WithCctor", string.Join(",", StaticInit.Order));
        }

        // What the OS layer backs: exception texts (Data/Resources), random numbers, the clock, files.
        static void TestPlatform()
        {
            string message = null;
            try
            {
                "abc".Substring(5);
            }
            catch (ArgumentOutOfRangeException e)
            {
                message = e.Message;
            }
            Check("exception-message-text", message != null && message.Contains("length") && !message.Contains("ArgumentOutOfRange_"), message);
            var g1 = Guid.NewGuid();
            var g2 = Guid.NewGuid();
            Check("guid-random", g1 != g2 && g1 != Guid.Empty, g1.ToString());
            var now = DateTime.UtcNow;
            Check("datetime-utcnow", now.Year >= 2024 && now.Year < 2100, now.ToString("o"));
            Check("datetime-local", DateTime.Now.Year >= 2024, TimeZoneInfo.Local.Id);
            int tick1 = Environment.TickCount;
            Thread.Sleep(20);
            int dt = Environment.TickCount - tick1;
            Check("sleep-and-tickcount", dt >= 15 && dt < 500, dt + " ms");

            string dir = "ux0:data/radical-il2cpp-test/io";
            Directory.CreateDirectory(dir);
            string path = dir + "/hello.txt";
            File.WriteAllText(path, "Hello from IL2CPP on the Vita\nline 2");
            string back = File.ReadAllText(path);
            Check("file-write-read", back == "Hello from IL2CPP on the Vita\nline 2", back.Length + " chars");
            using (var fs = new FileStream(dir + "/bin.dat", FileMode.Create, FileAccess.ReadWrite))
            {
                var bytes = new byte[100000];
                for (int i = 0; i < bytes.Length; i++)
                    bytes[i] = (byte)(i * 31);
                fs.Write(bytes, 0, bytes.Length);
                fs.Seek(54321, SeekOrigin.Begin);
                Check("filestream-seek-read", fs.ReadByte() == unchecked((byte)(54321 * 31)) && fs.Length == 100000);
            }
            var files = Directory.GetFiles(dir);
            Check("directory-list", files.Length == 2, string.Join(",", files));
            Check("file-exists", File.Exists(path) && !File.Exists(dir + "/nope"));
            File.Delete(path);
            Check("file-delete", !File.Exists(path));
            Check("path-combine", Path.Combine("ux0:data", "a", "b.txt") == "ux0:data/a/b.txt", Path.Combine("ux0:data", "a", "b.txt"));

            // Device paths: the class libraries join the current directory onto them (GetFullPath), and the platform
            // layer's file calls give them their own device back (il2cpp-vita/os/Vita/FilePaths.cpp).
            Log("INFO Path.GetFullPath(\"ux0:data/x\") = " + Path.GetFullPath("ux0:data/x") + "; current directory " +
                Directory.GetCurrentDirectory());
            string saves = "ux0:data/radical-il2cpp-test/saves";
            if (Directory.Exists(saves))
                Directory.Delete(saves, true);
            Directory.CreateDirectory(saves + "/sub");
            Check("device-path-directory", Directory.Exists(saves + "/sub") && Directory.GetDirectories(saves).Length == 1);
            string save = saves + "/save.dat";
            File.WriteAllText(save, "old");
            File.WriteAllText(save + ".new", "new");
            // File.Replace without a backup renames the new file onto the old one (MonoIO.ReplaceFile, rename()).
            File.Replace(save + ".new", save, null);
            Check("rename-replaces", File.ReadAllText(save) == "new" && !File.Exists(save + ".new") &&
                  !File.Exists(save + ".radical-replace"), File.Exists(save) ? File.ReadAllText(save) : "missing");
            // Not checked, only reported: the class libraries' file copy (File.Copy, and File.Replace with a backup
            // name, which copies the old file first) is a gap of its own on the Vita (docs/vita-game.md, "Open").
            try
            {
                File.Copy(save, save + ".copy");
                Log("INFO File.Copy: " + (File.Exists(save + ".copy") ? File.ReadAllText(save + ".copy") : "no copy"));
            }
            catch (Exception e)
            {
                Log("INFO File.Copy threw " + e.GetType().Name + ": " + e.Message);
            }
            finally
            {
                File.Delete(save + ".copy");  // a failed copy leaves the empty file it created
            }
            // A replacement cut off after it moved the old file aside: the next look at the file puts it back.
            File.Delete(save);
            Check("stage-raw-backup", Native.rt_write_raw_file(save + ".radical-replace", "kept") == 0);
            Check("rename-recovers-old-copy", File.Exists(save) && File.ReadAllText(save) == "kept" &&
                  !File.Exists(save + ".radical-replace"));
            File.WriteAllText(save + ".old", "old");
            File.Move(save + ".old", saves + "/moved.dat");
            Check("move-both-device-paths", File.Exists(saves + "/moved.dat") && !File.Exists(save + ".old") &&
                  File.ReadAllText(saves + "/moved.dat") == "old");

            // Case-variant rename: on case-sensitive Vita3K Linux ux0:, CaseSave.dat and casesave.dat are
            // distinct files and File.Replace must actually replace casesave.dat; on case-insensitive exFAT
            // they are the same entry and the file must survive intact.
            string caseUpper = saves + "/CaseSave.dat";
            string caseLower = saves + "/casesave.dat";
            File.WriteAllText(caseUpper, "upper-v2");
            bool caseSensitive = !File.Exists(caseLower);
            if (caseSensitive)
            {
                File.WriteAllText(caseLower, "lower-v1");
                File.Replace(caseUpper, caseLower, null);
                Check("rename-case-variant",
                      File.Exists(caseLower) && File.ReadAllText(caseLower) == "upper-v2" &&
                      !File.Exists(caseUpper) && !File.Exists(caseLower + ".radical-replace"),
                      "case-sensitive");
            }
            else
            {
                File.Replace(caseUpper, caseLower, null);
                Check("rename-case-variant",
                      File.Exists(caseLower) && File.ReadAllText(caseLower) == "upper-v2" &&
                      !File.Exists(caseLower + ".radical-replace"),
                      "case-insensitive");
            }
            File.Delete(caseLower);

            // Directory case-variant rename (including `from` traversing `to/..`):
            // Directory renames are passed straight to the filesystem with no probe or marker.
            // On case-sensitive Vita3K Linux ux0:, CaseDir and casedir are distinct directories, so
            // rename(CaseDir, casedir) and rename(casedir/../CaseDir, casedir) fail and keep both intact.
            // On case-insensitive exFAT, the filesystem's own result is returned and the directory stays intact.
            string dirUpper = saves + "/CaseDir";
            string dirLower = saves + "/casedir";
            if (Directory.Exists(dirUpper)) Directory.Delete(dirUpper, true);
            if (Directory.Exists(dirLower)) Directory.Delete(dirLower, true);
            Directory.CreateDirectory(dirUpper);
            File.WriteAllText(dirUpper + "/u.txt", "U");
            if (caseSensitive)
            {
                Directory.CreateDirectory(dirLower);
                File.WriteAllText(dirLower + "/l.txt", "L");
                int r1 = Native.rt_rename(dirUpper, dirLower);
                int r2 = Native.rt_rename(dirLower + "/../CaseDir", dirLower);
                Check("rename-dir-case-variant",
                      r1 < 0 && r2 < 0 &&
                      File.ReadAllText(dirUpper + "/u.txt") == "U" &&
                      File.ReadAllText(dirLower + "/l.txt") == "L" &&
                      Directory.GetFiles(dirUpper).Length == 1 &&
                      Directory.GetFiles(dirLower).Length == 1,
                      "cs r1=" + r1 + " r2=" + r2);
                Directory.Delete(dirUpper, true);
                Directory.Delete(dirLower, true);
            }
            else
            {
                int r1 = Native.rt_rename(dirUpper, dirLower);
                int r2 = Native.rt_rename(dirLower + "/../CaseDir", dirLower);
                Check("rename-dir-case-variant",
                      File.ReadAllText(dirUpper + "/u.txt") == "U" &&
                      Directory.GetFiles(dirUpper).Length == 1,
                      "ci r1=" + r1 + " r2=" + r2);
                Directory.Delete(dirUpper, true);
            }

            // Reserved internal backup names (.radical-replace and .radical-replace.prev) are refused
            // with EINVAL, and an external `.radical-replace.prev` file is never deleted by save ops.
            {
                string prevFile = save + ".radical-replace.prev";
                bool createRefused = false;
                try
                {
                    File.WriteAllText(save + ".radical-replace", "no");
                }
                catch (IOException)
                {
                    createRefused = true;
                }
                catch (ArgumentException)
                {
                    createRefused = true;
                }
                int rr1 = Native.rt_rename(save, save + ".radical-replace");
                int rr2 = Native.rt_rename(save + ".radical-replace", save);
                int rr3 = Native.rt_rename(save, prevFile);
                bool stagedPrev = Native.rt_write_raw_file(prevFile, "untouched-prev") == 0;
                File.WriteAllText(save + ".v2", "v2");
                File.Replace(save + ".v2", save, null);
                bool prevSurvived = File.Exists(prevFile) && File.ReadAllText(prevFile) == "untouched-prev";
                Native.rt_remove_raw_file(prevFile);
                Check("reserved-replace-names",
                      createRefused && rr1 < 0 && rr2 < 0 && rr3 < 0 && stagedPrev && prevSurvived,
                      "createRefused=" + createRefused + " rr=" + rr1 + "/" + rr2 + "/" + rr3 + " prev=" + prevSurvived);
            }

            // Stale backup cleanup on File.Delete (unlink) + O_CREAT and on File.Move (rename-away) + stat.
            string delTarget = saves + "/del.dat";
            File.WriteAllText(delTarget, "fresh");
            Native.rt_write_raw_file(delTarget + ".radical-replace", "old-stale");
            File.Delete(delTarget);
            string afterCreate;
            using (var fs = new FileStream(delTarget, FileMode.OpenOrCreate, FileAccess.ReadWrite))
            using (var sr = new StreamReader(fs))
                afterCreate = sr.ReadToEnd();
            Check("unlink-clears-stale-backup",
                  afterCreate.Length == 0 && !File.Exists(delTarget + ".radical-replace"),
                  "len=" + afterCreate.Length);
            File.Delete(delTarget);

            string awaySrc = saves + "/away.dat";
            string awayDst = saves + "/away-moved.dat";
            File.WriteAllText(awaySrc, "moved-cur");
            Native.rt_write_raw_file(awaySrc + ".radical-replace", "away-stale");
            File.Move(awaySrc, awayDst);
            Check("rename-away-clears-stale-backup",
                  !File.Exists(awaySrc) && !File.Exists(awaySrc + ".radical-replace") &&
                  File.ReadAllText(awayDst) == "moved-cur");
            File.Delete(awayDst);

            Check("directory-files", Directory.GetFiles(saves).Length == 2, string.Join(",", Directory.GetFiles(saves)));
        }

        static void TestPInvoke()
        {
            var v = Native.rt_make_vec3(1.5f, -2f, 3.25f);
            Check("pinvoke-struct-hfa", v.X == 1.5f && v.Y == -2f && v.Z == 3.25f, v.X + "," + v.Y + "," + v.Z);
            var m = Native.rt_make_mixed(-5, 0.125, 1L << 50);
            Check("pinvoke-struct-sret", m.A == -5 && m.B == 0.125 && m.C == 1L << 50 && m.D == 0xAB, m.A + "," + m.B + "," + m.C + "," + m.D);
            Check("pinvoke-string", Native.rt_strlen("héllo") == 6);
            Check("pinvoke-callback", Native.rt_call_callback(Triple, 14) == 42 + 1);
        }

        [AOT.MonoPInvokeCallback(typeof(IntCallback))]
        static int Triple(int value) => value * 3;

        [AOT.MonoPInvokeCallback(typeof(IntCallback))]
        static int PlusOne(int value) => value + 1;

        [AOT.MonoPInvokeCallback(typeof(IntCallback))]
        static int ThrowingCallback(int value)
        {
            if (value > 0)
                throw new TestException("from callback", value);
            return 0;
        }

        static void TestExceptionAcrossNative()
        {
            int code = 0;
            try
            {
                Native.rt_call_callback(ThrowingCallback, 9);
            }
            catch (TestException e)
            {
                code = e.Code;
            }
            Check("exception-through-native-frame", code == 9, "code=" + code);
            // The runtime still works after the unwind through the C frame.
            Check("after-native-unwind", Native.rt_call_callback(PlusOne, 1) == 3);
        }

        static void TestThreads()
        {
            object gate = new object();
            long counter = 0;
            const int perThread = 20000;
            var threads = new Thread[3];
            for (int t = 0; t < threads.Length; t++)
            {
                threads[t] = new Thread(() =>
                {
                    for (int i = 0; i < perThread; i++)
                    {
                        lock (gate)
                            counter++;
                    }
                });
                threads[t].Start();
            }
            for (int i = 0; i < perThread; i++)
            {
                lock (gate)
                    counter++;
            }
            foreach (var t in threads)
                t.Join();
            Check("monitor-counter", counter == perThread * 4, counter.ToString());

            // Wait/Pulse ping-pong between two threads.
            int turn = 0, rounds = 0;
            var pong = new Thread(() =>
            {
                lock (gate)
                {
                    for (int i = 0; i < 100; i++)
                    {
                        while (turn != 1)
                            Monitor.Wait(gate);
                        rounds++;
                        turn = 0;
                        Monitor.Pulse(gate);
                    }
                }
            });
            pong.Start();
            lock (gate)
            {
                for (int i = 0; i < 100; i++)
                {
                    while (turn != 0)
                        Monitor.Wait(gate);
                    turn = 1;
                    Monitor.Pulse(gate);
                }
                while (turn != 0)
                    Monitor.Wait(gate);
            }
            pong.Join();
            Check("monitor-wait-pulse", rounds == 100, rounds.ToString());

            int interlocked = 0;
            var workers = Enumerable.Range(0, 2).Select(_ => new Thread(() =>
            {
                for (int i = 0; i < 10000; i++)
                    Interlocked.Increment(ref interlocked);
            })).ToList();
            workers.ForEach(w => w.Start());
            workers.ForEach(w => w.Join());
            Check("interlocked", interlocked == 20000);

            var evt = new ManualResetEvent(false);
            bool set = false;
            var setter = new Thread(() => { Thread.Sleep(5); set = true; evt.Set(); });
            setter.Start();
            Check("manual-reset-event", evt.WaitOne(2000) && set);
            setter.Join();

            int tlsSeen = -1;
            var tls = new ThreadLocal<int>(() => Thread.CurrentThread.ManagedThreadId);
            var tlsThread = new Thread(() => tlsSeen = tls.Value);
            tlsThread.Start();
            tlsThread.Join();
            Check("thread-local", tlsSeen != tls.Value && tlsSeen > 0);
        }

        static void MakeFinalizables(int count)
        {
            for (int i = 0; i < count; i++)
                new Finalizable();
        }

        static void TestFinalizers()
        {
            Finalizable.Finalized = 0;
            MakeFinalizables(1000);
            long start = clock.ElapsedTicks;
            for (int i = 0; i < 3 && Finalizable.Finalized < 900; i++)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            Check("finalizers-ran", Finalizable.Finalized >= 900, Finalizable.Finalized + " of 1000 in " + Ms(clock.ElapsedTicks - start) + " ms");
            // Boehm scans stacks conservatively, so a dead object whose address is still in a stale stack slot or a
            // register survives. The weak target is made in a frame that has returned, and the stack is overwritten.
            var weak = MakeWeak();
            ScrubStack(0);
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            Check("weak-reference", !weak.IsAlive);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        static WeakReference MakeWeak() => new WeakReference(new byte[256]);

        [MethodImpl(MethodImplOptions.NoInlining)]
        static long ScrubStack(int depthLeft)
        {
            long a = depthLeft, b = depthLeft * 3, c = depthLeft * 7, d = depthLeft * 11;
            if (depthLeft < 64)
                a += ScrubStack(depthLeft + 1);
            return a + b + c + d;
        }

        static Node BuildTree(int depthLeft, ref int next)
        {
            var node = new Node { Value = next++ };
            if (node.Value % 16 == 0)
                node.Label = "n" + node.Value;
            if (node.Value % 4 == 0)
                node.Data = new int[] { node.Value, ~node.Value, node.Value * 3 };
            if (depthLeft > 0)
            {
                node.Left = BuildTree(depthLeft - 1, ref next);
                node.Right = BuildTree(depthLeft - 1, ref next);
            }
            return node;
        }

        static long Checksum(Node root, ref int count, ref bool ok)
        {
            long sum = 0;
            var stack = new Stack<Node>();
            stack.Push(root);
            while (stack.Count > 0)
            {
                var n = stack.Pop();
                count++;
                sum += n.Value;
                if (n.Value % 16 == 0 && n.Label != "n" + n.Value)
                    ok = false;
                if (n.Value % 4 == 0 && (n.Data == null || n.Data[0] != n.Value || n.Data[1] != ~n.Value || n.Data[2] != n.Value * 3))
                    ok = false;
                if (n.Left != null)
                    stack.Push(n.Left);
                if (n.Right != null)
                    stack.Push(n.Right);
            }
            return sum;
        }

        // Full-collection pauses against the size of the live heap (trees of Node, as in gc-under-load).
        static void TestGcPauseScaling()
        {
            foreach (int depth in new[] { 12, 14, 16, 18 })
            {
                int next = 0;
                Node root = BuildTree(depth, ref next);
                GC.Collect();
                Native.rt_mem_stats(out var m);
                Native.rt_gc_pauses(out var before, 1);
                var times = new List<double>();
                for (int i = 0; i < 3; i++)
                {
                    long t0 = clock.ElapsedTicks;
                    GC.Collect();
                    times.Add((clock.ElapsedTicks - t0) * 1000.0 / Stopwatch.Frequency);
                }
                Native.rt_gc_pauses(out var after, 0);
                double liveMb = m.GcUsed / 1048576.0;
                Log("GCSCALE nodes=" + next + " live=" + liveMb.ToString("F2") + "MB heap=" + (m.GcHeap / 1048576.0).ToString("F2") +
                    "MB full collect avg=" + times.Average().ToString("F2") + " ms (world stopped max " + (after.WorldUsMax / 1000.0).ToString("F2") +
                    " ms), " + (times.Average() / Math.Max(liveMb, 0.01)).ToString("F2") + " ms/MB live");
                NotePeak();
                GC.KeepAlive(root);
            }
            GC.Collect();
            Check("gc-pause-scaling-done", true);
        }

        static void TestGcUnderLoad()
        {
            int next = 0;
            long buildStart = clock.ElapsedTicks;
            Node root = BuildTree(17, ref next);  // 262,143 nodes
            var keep = new List<byte[]>();
            for (int i = 0; i < 64; i++)
                keep.Add(new byte[64 * 1024]);    // plus 4 MB of arrays
            for (int i = 0; i < keep.Count; i++)
                keep[i][i] = (byte)i;
            int count = 0;
            bool ok = true;
            long expected = Checksum(root, ref count, ref ok);
            Log("graph: " + count + " nodes built in " + Ms(clock.ElapsedTicks - buildStart) + " ms");
            NotePeak();
            Log(Mem("live graph"));

            // Full collections with the graph live: the pause time.
            var pauses = new List<double>();
            for (int i = 0; i < 5; i++)
            {
                long t0 = clock.ElapsedTicks;
                GC.Collect();
                pauses.Add((clock.ElapsedTicks - t0) * 1000.0 / Stopwatch.Frequency);
            }
            Log("GC full collect with live graph: min=" + pauses.Min().ToString("F2") + " avg=" + pauses.Average().ToString("F2") + " max=" + pauses.Max().ToString("F2") + " ms");

            // Garbage: about 200 MB of short-lived allocations of mixed sizes, with the graph live.
            int collectionsBefore = GC.CollectionCount(0);
            long churnStart = clock.ElapsedTicks;
            long garbageBytes = 0;
            object sink = null;
            double worstStep = 0;
            for (int i = 0; i < 400000; i++)
            {
                long s0 = clock.ElapsedTicks;
                switch (i % 4)
                {
                    case 0: sink = new byte[(i % 1024) + 16]; garbageBytes += (i % 1024) + 16; break;
                    case 1: sink = "garbage" + i; garbageBytes += 40; break;
                    case 2: sink = new Node { Value = i }; garbageBytes += 32; break;
                    case 3: sink = new List<int>(i % 64); garbageBytes += 4 * (i % 64) + 32; break;
                }
                if (i % 5000 == 0)
                {
                    sink = new int[64 * 1024];  // a 256 KB block now and then
                    garbageBytes += 256 * 1024;
                }
                double step = (clock.ElapsedTicks - s0) * 1000.0 / Stopwatch.Frequency;
                if (step > worstStep)
                    worstStep = step;
                if (i % 50000 == 0)
                    NotePeak();
            }
            GC.KeepAlive(sink);
            NotePeak();
            Log("churn: " + (garbageBytes / 1048576.0).ToString("F1") + " MB of garbage in " + Ms(clock.ElapsedTicks - churnStart) + " ms, " +
                (GC.CollectionCount(0) - collectionsBefore) + " collections, worst single allocation (includes any GC it triggered) " + worstStep.ToString("F2") + " ms");
            Log(Mem("after churn"));

            count = 0;
            ok = true;
            long actual = Checksum(root, ref count, ref ok);
            bool arraysOk = true;
            for (int i = 0; i < keep.Count; i++)
                arraysOk &= keep[i].Length == 64 * 1024 && keep[i][i] == (byte)i;
            Check("gc-graph-intact", ok && actual == expected && count == 262143 && arraysOk, "nodes=" + count + " sum=" + actual + "/" + expected);
            GC.KeepAlive(root);
            root = null;
            keep = null;
            GC.Collect();
            Log(Mem("graph dropped"));
        }

        // A second thread keeps a list only in its locals and allocates while this thread forces collections, so the
        // collector has to stop it and scan its stack and registers.
        static void TestGcWithSecondMutator()
        {
            bool stop = false;
            bool workerOk = true;
            int workerRounds = 0;
            var worker = new Thread(() =>
            {
                while (!Volatile.Read(ref stop))
                {
                    Node head = null;
                    for (int i = 0; i < 2000; i++)
                        head = new Node { Value = i, Left = head, Label = (i % 100 == 0) ? "w" + i : null };
                    for (int j = 0; j < 2000; j++)
                    {
                        var g = new byte[100];  // garbage
                        g[0] = 1;
                    }
                    int expect = 1999;
                    for (var n = head; n != null; n = n.Left, expect--)
                    {
                        if (n.Value != expect || (expect % 100 == 0 && n.Label != "w" + expect))
                            workerOk = false;
                    }
                    if (expect != -1)
                        workerOk = false;
                    workerRounds++;
                }
            });
            worker.Start();
            var pauses = new List<double>();
            for (int i = 0; i < 40; i++)
            {
                long t0 = clock.ElapsedTicks;
                GC.Collect();
                pauses.Add((clock.ElapsedTicks - t0) * 1000.0 / Stopwatch.Frequency);
                Thread.Sleep(2);
            }
            Volatile.Write(ref stop, true);
            worker.Join();
            Log("GC collect with a second mutator: min=" + pauses.Min().ToString("F2") + " avg=" + pauses.Average().ToString("F2") + " max=" + pauses.Max().ToString("F2") + " ms over " + pauses.Count);
            Check("gc-second-mutator", workerOk && workerRounds > 0, "rounds=" + workerRounds);
        }

        // Four allocating threads that each keep a checked list only in their locals, short-lived threads started and
        // ended all the while, and no explicit collections: every collection starts on whichever thread runs out of
        // heap and has to stop all the others, the main thread included.
        static void TestGcStressThreads()
        {
            const int workers = 4;
            long deadline = clock.ElapsedTicks + Stopwatch.Frequency * 3;
            int failures = 0, rounds = 0, spawned = 0;
            var threads = new List<Thread>();
            for (int t = 0; t < workers; t++)
            {
                int seed = t;
                var th = new Thread(() =>
                {
                    var rng = new Random(seed);
                    while (clock.ElapsedTicks < deadline)
                    {
                        int length = 500 + rng.Next(1500);
                        Node head = null;
                        for (int i = 0; i < length; i++)
                        {
                            head = new Node { Value = i * 7 + seed, Left = head, Data = (i & 7) == 0 ? new int[i & 63] : null };
                            if ((i & 15) == 0)
                            {
                                var g = new byte[64 + (i & 255)];  // garbage
                                g[0] = 1;
                            }
                        }
                        int expect = length - 1;
                        for (var n = head; n != null; n = n.Left, expect--)
                        {
                            if (n.Value != expect * 7 + seed || ((expect & 7) == 0) != (n.Data != null) || (n.Data != null && n.Data.Length != (expect & 63)))
                                Interlocked.Increment(ref failures);
                        }
                        if (expect != -1)
                            Interlocked.Increment(ref failures);
                        Interlocked.Increment(ref rounds);
                    }
                });
                threads.Add(th);
                th.Start();
            }
            // Thread churn on the main thread, which also allocates.
            var keep = new List<string>();
            while (clock.ElapsedTicks < deadline)
            {
                var shortLived = new Thread(() =>
                {
                    var local = new List<object>();
                    for (int i = 0; i < 200; i++)
                        local.Add(new int[16]);
                    GC.KeepAlive(local);
                });
                shortLived.Start();
                for (int i = 0; i < 200; i++)
                    keep.Add("s" + i);
                if (keep.Count > 20000)
                    keep.Clear();
                shortLived.Join();
                spawned++;
            }
            foreach (var th in threads)
                th.Join();
            Log("stress: " + rounds + " list rounds on " + workers + " threads, " + spawned + " short-lived threads, " + GC.CollectionCount(0) + " collections so far");
            Check("gc-stress-threads", failures == 0 && rounds > workers, "failures=" + failures + " rounds=" + rounds);
        }

        // Targeted tests for a reused FINISHED GC_Thread_Rep during the registration gap:
        //   1. stale out-of-range bounds + stale UID (uidOnly = 0)
        //   2. UID-only mismatch where cached bounds still cover sp (uidOnly = 1)
        static void RunGcReusedRepGapCase(string checkName, int uidOnly)
        {
            const int nodeCount = 500;
            using (var inGap = new ManualResetEvent(false))
            using (var releaseGap = new ManualResetEvent(false))
            {
                WeakReference weakRoot = null;
                bool entered = false;
                bool refreshed = false;
                bool intact = false;

                var worker = new Thread(() =>
                {
                    Node head = null;
                    for (int i = 0; i < nodeCount; i++)
                        head = new Node { Value = i, Left = head, Label = "gap-" + i, Data = new int[] { i, ~i } };
                    Volatile.Write(ref weakRoot, new WeakReference(head));

                    entered = Native.rt_gc_enter_reused_rep_gap(uidOnly) != 0;
                    inGap.Set();
                    releaseGap.WaitOne();

                    if (entered)
                        refreshed = Native.rt_gc_finish_reused_rep_gap() != 0;

                    bool ok = true;
                    int expect = nodeCount - 1;
                    for (var n = head; n != null; n = n.Left, expect--)
                    {
                        if (n.Value != expect || n.Label != "gap-" + expect ||
                            n.Data == null || n.Data.Length != 2 || n.Data[0] != expect || n.Data[1] != ~expect)
                            ok = false;
                    }
                    intact = ok && expect == -1;
                    GC.KeepAlive(head);
                });

                worker.Start();
                inGap.WaitOne();

                long retriesBefore = Native.rt_gc_stop_retries();
                for (int round = 0; round < 6; round++)
                {
                    for (int j = 0; j < 2000; j++)
                    {
                        var junk = new byte[192];
                        junk[0] = (byte)round;
                    }
                    GC.Collect();
                    GC.WaitForPendingFinalizers();
                    GC.Collect();
                }
                long retriesDelta = Native.rt_gc_stop_retries() - retriesBefore;
                var wr = Volatile.Read(ref weakRoot);
                bool aliveDuringGap = wr != null && wr.IsAlive;

                releaseGap.Set();
                worker.Join();

                Check(checkName,
                      entered && refreshed && aliveDuringGap && intact && retriesDelta == 0,
                      "entered=" + entered + " refreshed=" + refreshed + " alive=" + aliveDuringGap +
                      " intact=" + intact + " retries=" + retriesDelta);
            }
        }

        static void TestGcReusedThreadRepStaleBounds()
        {
            RunGcReusedRepGapCase("gc-reused-rep-stale-bounds", 0);
            RunGcReusedRepGapCase("gc-reused-rep-uid-mismatch", 1);
        }

        // Context reads that fail during a stop-the-world must not leave a partial root set: the collector resumes
        // every stopped thread and tries again. Two injected failures with a second thread holding a list only in
        // its locals: two retries, then a normal collection, and the list intact.
        static void TestGcStopRetry()
        {
            bool stop = false, ok = true;
            int rounds = 0;
            var worker = new Thread(() =>
            {
                while (!Volatile.Read(ref stop))
                {
                    Node head = null;
                    for (int i = 0; i < 1000; i++)
                        head = new Node { Value = i, Left = head };
                    int expect = 999;
                    for (var x = head; x != null; x = x.Left, expect--)
                        ok &= x.Value == expect;
                    ok &= expect == -1;
                    rounds++;
                }
            });
            worker.Start();
            Thread.Sleep(20);
            long before = Native.rt_gc_stop_retries();
            Native.rt_gc_inject_context_faults(2);
            GC.Collect();
            long retries = Native.rt_gc_stop_retries() - before;
            for (int i = 0; i < 5; i++)
                GC.Collect();
            Volatile.Write(ref stop, true);
            worker.Join();
            Check("gc-stop-retry", retries == 2 && ok && rounds > 0, "retries=" + retries + " rounds=" + rounds);
        }

        // ---- Benchmarks ----

        static void BenchInterfaceCall()
        {
            ICounter c = new Counter();
            const int n = 2000000;
            int last = 0;
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
                last = c.Next();
            long t = clock.ElapsedTicks - t0;
            Log("BENCH interface-call: " + Ns(t, n).ToString("F1") + " ns/call (" + n + " calls)");
            Check("bench-interface-result", last == n);
        }

        static void BenchVirtualCall()
        {
            Visitor v = new TypeNameVisitor();
            IShape s = new Rect(1, 2);
            const int n = 2000000;
            double acc = 0;
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
                acc += s.Area();
            long t = clock.ElapsedTicks - t0;
            Log("BENCH interface-call-double: " + Ns(t, n).ToString("F1") + " ns/call");
            const int g = 200000;
            t0 = clock.ElapsedTicks;
            int len = 0;
            for (int i = 0; i < g; i++)
                len += v.Visit(i).Length;
            t = clock.ElapsedTicks - t0;
            Log("BENCH generic-virtual-call (with boxing and string concat): " + Ns(t, g).ToString("F1") + " ns/call");
            Check("bench-virtual-result", acc == 2.0 * n && len > 0);
        }

        static void BenchAlloc()
        {
            const int n = 1000000;
            object keep = null;
            int gcBefore = GC.CollectionCount(0);
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
                keep = new Node { Value = i };
            long t = clock.ElapsedTicks - t0;
            Log("BENCH alloc-small-object (32 B): " + Ns(t, n).ToString("F1") + " ns/alloc, " + (GC.CollectionCount(0) - gcBefore) + " collections");
            t0 = clock.ElapsedTicks;
            for (int i = 0; i < n / 10; i++)
                keep = new int[64];
            t = clock.ElapsedTicks - t0;
            Log("BENCH alloc-int[64]: " + Ns(t, n / 10).ToString("F1") + " ns/alloc");
            GC.KeepAlive(keep);
            NotePeak();
            Check("bench-alloc-done", ((Node)null == null));
        }

        static void BenchException()
        {
            const int n = 5000;
            int caught = 0;
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
            {
                try
                {
                    throw new TestException("bench", i);
                }
                catch (TestException)
                {
                    caught++;
                }
            }
            long t = clock.ElapsedTicks - t0;
            Log("BENCH exception-throw-catch (same frame): " + (Ns(t, n) / 1000).ToString("F2") + " us/op");
            t0 = clock.ElapsedTicks;
            for (int i = 0; i < n / 5; i++)
            {
                try
                {
                    Thrower(10);
                }
                catch (TestException)
                {
                    caught++;
                }
            }
            t = clock.ElapsedTicks - t0;
            Log("BENCH exception-throw-catch (10 frames with finally): " + (Ns(t, n / 5) / 1000).ToString("F2") + " us/op");
            Check("bench-exception-count", caught == n + n / 5);
        }

        static void BenchStringFormat()
        {
            const int n = 20000;
            int len = 0;
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
                len += string.Format("frame {0} took {1:F2} ms", i, i * 0.25).Length;
            long t = clock.ElapsedTicks - t0;
            Log("BENCH string-format: " + (Ns(t, n) / 1000).ToString("F2") + " us/op");
            Check("bench-format-len", len > n * 10);
        }

        // The native parts of the managed costs above.
        static void BenchNative()
        {
            string[] names = { "empty loop iteration", "GC_malloc(32)", "newlib malloc+free(32)", "pthread mutex lock+unlock", "pthread_getspecific", "sceKernelGetThreadId" };
            int[] counts = { 10000000, 200000, 200000, 200000, 200000, 200000 };
            for (int k = 0; k < names.Length; k++)
            {
                long us = Native.rt_bench_native(k, counts[k]);
                Log("BENCH native " + names[k] + ": " + (us * 1000.0 / counts[k]).ToString("F1") + " ns/op");
            }
            Check("bench-native-done", true);
        }

        static void BenchDictionary()
        {
            var d = new Dictionary<int, int>();
            const int n = 200000;
            long t0 = clock.ElapsedTicks;
            for (int i = 0; i < n; i++)
                d[i] = i;
            long sum = 0;
            for (int i = 0; i < n; i++)
                sum += d[i];
            long t = clock.ElapsedTicks - t0;
            Log("BENCH dictionary-int insert+lookup: " + Ns(t, 2 * n).ToString("F1") + " ns/op");
            Check("bench-dictionary-sum", sum == (long)n * (n - 1) / 2);
        }
    }
}
