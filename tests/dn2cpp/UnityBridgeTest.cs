using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.CompilerServices;

namespace UnityEngine
{
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class SerializeField : Attribute { }

    public class Object
    {
        public IntPtr m_CachedPtr;
    }

    public class Component : Object { }
    public class Behaviour : Component { }
    public class MonoBehaviour : Behaviour { }

    public static class Debug
    {
        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern int NativeAdd(int a, int b);

        [MethodImpl(MethodImplOptions.InternalCall)]
        public static extern void NativeReport(string message);
    }
}

namespace RadicalBridgeTest
{
    public enum DamageKind : int
    {
        None = 0,
        Fire = 1,
        Plasma = 7,
    }

    public enum SmallFlag : byte
    {
        Off = 0,
        On = 42,
    }

    [Serializable]
    public abstract class BaseSerializedData
    {
        public List<long> inheritedValues;
    }

    [Serializable]
    public sealed class DerivedSerializedData : BaseSerializedData
    {
        public int extra;
    }

    [Serializable]
    public class SerializedStats
    {
        public int maxHp;
        public DamageKind kind;
        public SmallFlag flag;
    }

    public class GameBehaviour : UnityEngine.MonoBehaviour
    {
        public static int StaticSeed = 777;
        public static string StaticTag = "dn2cpp-static";
        [ThreadStatic]
        public static int ThreadCounter;
        [ThreadStatic]
        public static string ThreadLabel;

        [UnityEngine.SerializeField]
        public int hp;

        public string label;
        public DamageKind damageKind;
        public SmallFlag smallFlag;
        public SerializedStats stats;
        public List<int> scores;
        public DerivedSerializedData derivedData;

        public int CountInheritedViaInterface()
        {
            if (derivedData == null || derivedData.inheritedValues == null) return -1;
            ICollection<long> col = derivedData.inheritedValues;
            col.Add(99L);
            return col.Count;
        }

        private int _ticks;

        public void Awake()
        {
            _ticks = 10;
            UnityEngine.Debug.NativeReport("Awake:" + hp);
        }

        public int MultiBoxedSum(int a, int b, long c, int d, DamageKind k, SmallFlag f)
        {
            GC.Collect();
            return a + b + (int)c + d + (int)k + (int)f;
        }

        public void SetThreadStatics(int counter, string lbl)
        {
            ThreadCounter = counter;
            ThreadLabel = lbl;
        }

        public int FixedUpdateTick(int step)
        {
            var dict = new Dictionary<string, int>();
            dict["a"] = hp;
            dict["b"] = step;
            var nums = new List<int> { 1, 2, 3, 4, 5 };
            int linqSum = nums.Where(x => (x & 1) == 1).Select(x => x * step).Sum();

            Func<int, int> closure = v => v + _ticks;
            int icallSum = UnityEngine.Debug.NativeAdd(dict["a"], dict["b"]);

            int finallyHit = 0;
            try
            {
                if (step < 0) throw new InvalidOperationException("negative");
            }
            catch (InvalidOperationException)
            {
                finallyHit = -1;
            }
            finally
            {
                finallyHit += 100;
            }

            _ticks++;
            return closure(icallSum + linqSum + finallyHit);
        }

        public void ThrowBoom()
        {
            throw new InvalidOperationException("boom-from-managed");
        }
    }
}
