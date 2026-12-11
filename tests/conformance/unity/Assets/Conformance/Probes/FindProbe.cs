// GameObject.Find: active objects only, a name or a '/' path of names (a leading '/' from a root), which of several
// same-named objects it returns (scene objects, objects made at run time, one deactivated and activated again), and
// renamed and destroyed objects, and siblings activated together and reordered after. The scene part is made by ConformanceBuild (FindTag marks each candidate).
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("find")]
    public class FindProbe : Probe
    {
        public GameObject enemy1, enemy2, dup1;
        GameObject m_runtimeDup, m_runtimeEnemy, m_twin2;
        public override int Frames { get { return 10; } }

        static string Id(GameObject go)
        {
            if (go == null) return "null";
            FindTag t = go.GetComponent<FindTag>();
            return t != null ? t.id : go.name;
        }

        void Log(string query)
        {
            Conf.Begin("find");
            Conf.Add("frame", Frame);
            Conf.Add("query", "'" + query + "'");
            Conf.Add("found", Id(GameObject.Find(query)));
            Conf.End();
        }

        GameObject Made(string name, string id)
        {
            var go = new GameObject(name);
            go.AddComponent<FindTag>().id = id;
            return go;
        }

        protected override void Step()
        {
            switch (Frame)
            {
                case 0:
                    foreach (string q in new[]
                             {
                                 "Enemy", "Level/Enemies/Enemy", "Enemies/Enemy", "/Probes/find/Level/Enemies/Enemy",
                                 "/Level/Enemies/Enemy", "Level/Enemy", "Ghost", "Deep", "Off/Deep", "Nobody", "Dup",
                                 "Boss", "/Probes", "Probes", "find/HUD", "/HUD"
                             })
                        Log(q);
                    break;
                case 1:
                    m_runtimeDup = Made("Dup", "runtimeDup");
                    m_runtimeEnemy = Made("Enemy", "runtimeEnemy");
                    Log("Dup");
                    Log("Enemy");
                    break;
                case 2:
                    dup1.SetActive(false);
                    enemy1.SetActive(false);
                    Log("Dup");
                    Log("Enemy");
                    break;
                case 3:
                    dup1.SetActive(true);
                    enemy1.SetActive(true);
                    Log("Dup");
                    Log("Enemy");
                    break;
                case 4:
                    enemy2.name = "Renamed";
                    Log("Renamed");
                    Log("Enemy");
                    break;
                case 5:
                    Destroy(enemy1);
                    Destroy(m_runtimeDup);
                    Log("Enemy");
                    Log("Dup");
                    break;
                case 6:
                    Log("Enemy");
                    Log("Dup");
                    Destroy(m_runtimeEnemy);
                    break;
                case 7:
                {
                    // Two same-named siblings activated together, then the second moved before the first.
                    var twins = new GameObject("Twins");
                    twins.SetActive(false);
                    Made("Twin", "twin1").transform.SetParent(twins.transform, false);
                    m_twin2 = Made("Twin", "twin2");
                    m_twin2.transform.SetParent(twins.transform, false);
                    twins.SetActive(true);
                    Log("Twin");
                    m_twin2.transform.SetSiblingIndex(0);
                    Log("Twin");
                    break;
                }
                case 8:
                    Log("Twin");
                    Finish();
                    break;
            }
        }
    }
}
