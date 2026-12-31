using System.Collections;
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("integration-resource-churn")]
    public class ResourceChurnProbe : Probe
    {
        GameObject m_sentinel;
        Texture2D m_sentinelTex;

        public override int Frames { get { return 120; } }

        protected override void Step()
        {
            if (Frame == 0) StartCoroutine(RunChurn());
        }

        IEnumerator RunChurn()
        {
            ChurnMarker.ResetCounts();
            Shader shader = Shader.Find("Sprites/Default");

            var retained = new List<Object>();
            const int waves = 5;
            const int perWave = 4;

            for (int w = 0; w < waves; w++)
            {
                retained.Clear();
                for (int i = 0; i < perWave; i++)
                {
                    var go = new GameObject("Churn_" + w + "_" + i);
                    go.AddComponent<ChurnMarker>();
                    var child = new GameObject("Child");
                    child.transform.SetParent(go.transform, false);

                    var tex = new Texture2D(8, 8, TextureFormat.RGBA32, false);
                    tex.SetPixel(0, 0, Color.white);
                    tex.Apply();
                    var sprite = Sprite.Create(tex, new Rect(0, 0, 8, 8), new Vector2(0.5f, 0.5f));
                    var sr = go.AddComponent<SpriteRenderer>();
                    sr.sprite = sprite;

                    var mat = new Material(shader);
                    sr.sharedMaterial = mat;

                    var mesh = new Mesh();
                    mesh.vertices = new[] { Vector3.zero, Vector3.right, Vector3.up };
                    mesh.triangles = new[] { 0, 1, 2 };
                    var mf = child.AddComponent<MeshFilter>();
                    mf.sharedMesh = mesh;

                    retained.Add(go);
                    retained.Add(child);
                    retained.Add(tex);
                    retained.Add(sprite);
                    retained.Add(mat);
                    retained.Add(mesh);

                    if ((i & 1) == 0)
                    {
                        Destroy(go);
                        Destroy(sprite);
                        Destroy(tex);
                        Destroy(mat);
                        Destroy(mesh);
                    }
                    else
                    {
                        DestroyImmediate(go);
                        DestroyImmediate(sprite);
                        DestroyImmediate(tex);
                        DestroyImmediate(mat);
                        DestroyImmediate(mesh);
                    }
                }

                // Wait one frame so deferred Destroy() finishes cleanly.
                yield return null;

                int stillAliveRefs = 0;
                for (int r = 0; r < retained.Count; r++)
                    if (retained[r] != null) stillAliveRefs++;

                int found = FindObjectsByType<ChurnMarker>(FindObjectsInactive.Include, FindObjectsSortMode.None).Length;
                Conf.Begin("wave");
                Conf.Add("w", w);
                Conf.Add("alive", ChurnMarker.Alive);
                Conf.Add("destroyed", ChurnMarker.Destroyed);
                Conf.Add("found", found);
                Conf.Add("liveRefs", stillAliveRefs);
                Conf.End();
            }

            // Create a surviving sentinel plus unreferenced textures, then sweep with UnloadUnusedAssets.
            m_sentinel = new GameObject("ChurnSentinel");
            m_sentinel.AddComponent<ChurnMarker>();
            m_sentinelTex = new Texture2D(4, 4, TextureFormat.RGBA32, false);
            m_sentinelTex.Apply();

            for (int i = 0; i < 4; i++)
            {
                var orphan = new Texture2D(16, 16, TextureFormat.RGBA32, false);
                orphan.Apply();
            }

            AsyncOperation sweep = Resources.UnloadUnusedAssets();
            yield return sweep;

            int foundAfter = FindObjectsByType<ChurnMarker>(FindObjectsInactive.Include, FindObjectsSortMode.None).Length;
            Conf.Begin("afterSweep");
            Conf.Add("done", Conf.B(sweep.isDone));
            Conf.Add("alive", ChurnMarker.Alive);
            Conf.Add("destroyed", ChurnMarker.Destroyed);
            Conf.Add("found", foundAfter);
            Conf.Add("sentinel", Conf.B(m_sentinel != null && m_sentinelTex != null));
            Conf.Add("dims", m_sentinelTex.width + "x" + m_sentinelTex.height);
            Conf.End();

            DestroyImmediate(m_sentinel);
            DestroyImmediate(m_sentinelTex);
            Conf.Line("final alive=" + ChurnMarker.Alive + " destroyed=" + ChurnMarker.Destroyed);
            Finish();
        }
    }
}
