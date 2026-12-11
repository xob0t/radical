// The find probe (FindProbe.cs): Level/Enemies/Enemy twice, Level/Boss, HUD, an inactive Ghost, Deep under an inactive
// Off, and Dup twice (one under Level), each candidate marked with a FindTag.
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class FindSetup
    {
        static GameObject Tagged(Transform parent, string name, string id)
        {
            GameObject go = Child(parent, name);
            go.AddComponent<FindTag>().id = id;
            return go;
        }

        [ProbeSetup]
        static void Setup(FindProbe fp)
        {
            Transform find = fp.transform;
            GameObject level = Child(find, "Level");
            GameObject enemies = Child(level.transform, "Enemies");
            fp.enemy1 = Tagged(enemies.transform, "Enemy", "enemy1");
            fp.enemy2 = Tagged(enemies.transform, "Enemy", "enemy2");
            Tagged(level.transform, "Boss", "boss");
            Tagged(find, "HUD", "hud");
            Tagged(find, "Ghost", "ghost").SetActive(false);
            GameObject off = Child(level.transform, "Off");
            Tagged(off.transform, "Deep", "deep");
            off.SetActive(false);
            fp.dup1 = Tagged(find, "Dup", "dup1");
            Tagged(level.transform, "Dup", "dup2");
        }
    }
}
