// The merge probe's ticker (MergeProbe.cs), the root of the scene ConformanceExtra: a coroutine started in Start
// counts WaitForSeconds(0.1) steps, so the probe sees it keep running after its scene is merged.
using System.Collections;
using UnityEngine;

namespace RadicalConformance
{
    public class MergeTicker : MonoBehaviour
    {
        public static int Ticks;

        IEnumerator Start()
        {
            while (true)
            {
                yield return new WaitForSeconds(0.1f);
                Ticks++;
            }
        }
    }
}
