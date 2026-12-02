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
    public class GameBehaviour : UnityEngine.MonoBehaviour
    {
        [UnityEngine.SerializeField]
        public int hp;

        public string label;

        private int _ticks;

        public void Awake()
        {
            _ticks = 10;
            UnityEngine.Debug.NativeReport("Awake:" + hp);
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
