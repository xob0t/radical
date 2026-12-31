using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("integration-composition")]
    public class CompositionProbe : Probe
    {
        RenderTexture target;
        Texture2D atlas, readback;
        SpriteRenderer front;
        Camera overlay;
        ParticleSystem burst;

        public override int Frames { get { return 6; } }

        Camera View(int layer, int depth)
        {
            var c = new GameObject("view").AddComponent<Camera>();
            c.transform.position = new Vector3(0, 0, -10);
            c.orthographic = true;
            c.orthographicSize = 2;
            c.backgroundColor = Color.black;
            c.clearFlags = depth == 0 ? CameraClearFlags.SolidColor : CameraClearFlags.Depth;
            c.cullingMask = 1 << layer;
            c.targetTexture = target;
            c.depth = depth;
            c.allowHDR = false;
            return c;
        }

        SpriteRenderer Tile(int layer, float x, int cell, int order)
        {
            var go = new GameObject("tile");
            go.layer = layer;
            go.transform.position = new Vector3(x, 0, 0);
            var r = go.AddComponent<SpriteRenderer>();
            r.sprite = Sprite.Create(atlas, new Rect(cell * 16, 0, 16, 16), new Vector2(.5f, .5f),
                                     8, 0, SpriteMeshType.FullRect);
            r.sortingOrder = order;
            return r;
        }

        void Start()
        {
            target = new RenderTexture(64, 32, 24, RenderTextureFormat.ARGB32);
            target.Create();
            readback = new Texture2D(64, 32, TextureFormat.RGBA32, false);
            atlas = new Texture2D(32, 16, TextureFormat.RGBA32, false);
            atlas.filterMode = FilterMode.Point;
            var colors = new Color32[32 * 16];
            for (int i = 0; i < colors.Length; i++) colors[i] = i % 32 < 16 ? Color.red : Color.green;
            atlas.SetPixels32(colors);
            atlas.Apply();
            View(8, 0);
            overlay = View(9, 1);
            overlay.enabled = false;
            Tile(8, -1.5f, 0, 0);
            front = Tile(8, -.5f, 1, 1);
            front.color = new Color(1, 1, 1, .5f);
            Tile(9, 1, 1, 0);
            var go = new GameObject("burst");
            go.layer = 9;
            go.transform.position = new Vector3(3, 0, 0);
            burst = go.AddComponent<ParticleSystem>();
            burst.Stop(true, ParticleSystemStopBehavior.StopEmittingAndClear);
            var emission = burst.emission;
            emission.enabled = false;
            var shape = burst.shape;
            shape.enabled = false;
            go.GetComponent<ParticleSystemRenderer>().sharedMaterial = new Material(Shader.Find("Sprites/Default"));
        }

        static string RGB(Color32 c)
        {
            return Mathf.RoundToInt(c.r / 64f) + "," + Mathf.RoundToInt(c.g / 64f) + "," + Mathf.RoundToInt(c.b / 64f);
        }

        protected override void Step()
        {
            if (Frame == 0) return;
            var old = RenderTexture.active;
            RenderTexture.active = target;
            readback.ReadPixels(new Rect(0, 0, 64, 32), 0, 0);
            RenderTexture.active = old;
            var row = readback.GetPixels32();
            Conf.Begin("frame");
            Conf.Add("tick", Frame);
            foreach (int x in new[] { 16, 24, 31, 40, 56 }) Conf.Add("x" + x, RGB(row[16 * 64 + x]));
            Conf.End();
            if (Frame == 1) front.sortingOrder = -1;
            if (Frame == 2) overlay.enabled = true;
            if (Frame == 3)
            {
                burst.Play();
                burst.Emit(new ParticleSystem.EmitParams { position = Vector3.zero, velocity = Vector3.zero,
                    startColor = Color.blue, startLifetime = 2, startSize = 1 }, 1);
            }
            if (Frame == 4) burst.Clear();
            if (Frame == 5) Finish();
        }
    }
}
