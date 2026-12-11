// CanvasRenderer's UIVertex streams, which uGUI's VertexHelper uses for every mesh effect (Shadow,
// Outline): SplitUIVertexStreams turns a triangle list of UIVertex into one list per channel plus indices, and
// CreateUIVertexStream turns channels and indices back into a triangle list. Output lists that already hold elements
// show whether they are replaced or appended to.
using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("uivertex")]
    public class UIVertexStreamProbe : Probe
    {
        static UIVertex Vertex(int i)
        {
            UIVertex v = new UIVertex();
            v.position = new Vector3(i, i * 0.5f, -i);
            v.normal = new Vector3(0f, i * 0.25f, -1f);
            v.tangent = new Vector4(1f, 0f, i, -1f);
            v.color = new Color32((byte)(i * 10), (byte)(255 - i), (byte)(i * 3), 200);
            v.uv0 = new Vector4(i * 0.1f, i * 0.2f, 0f, 1f);
            v.uv1 = new Vector4(i * 2f, 0f, 0f, 0f);
            v.uv2 = new Vector4(0f, i * 3f, 0f, 0f);
            v.uv3 = new Vector4(0f, 0f, i * 4f, 0f);
            return v;
        }

        static string Show(UIVertex v)
        {
            return Conf.V(v.position) + " n=" + Conf.V(v.normal) + " t=" + Conf.F(v.tangent.x) + "," +
                   Conf.F(v.tangent.y) + "," + Conf.F(v.tangent.z) + "," + Conf.F(v.tangent.w) + " c=" + v.color.r +
                   "," + v.color.g + "," + v.color.b + "," + v.color.a + " uv0=" + V4(v.uv0) + " uv1=" + V4(v.uv1) +
                   " uv2=" + V4(v.uv2) + " uv3=" + V4(v.uv3);
        }

        static string V4(Vector4 v) { return Conf.F(v.x) + "," + Conf.F(v.y) + "," + Conf.F(v.z) + "," + Conf.F(v.w); }

        protected override void Step()
        {
            if (Frame != 0) return;
            var verts = new List<UIVertex>();
            for (int i = 0; i < 6; i++) verts.Add(Vertex(i));
            var positions = new List<Vector3> { new Vector3(9f, 9f, 9f), new Vector3(8f, 8f, 8f) };
            var colors = new List<Color32>();
            var uv0 = new List<Vector4>();
            var uv1 = new List<Vector4>();
            var uv2 = new List<Vector4>();
            var uv3 = new List<Vector4>();
            var normals = new List<Vector3>();
            var tangents = new List<Vector4>();
            var indices = new List<int> { 7, 7, 7 };
            CanvasRenderer.SplitUIVertexStreams(verts, positions, colors, uv0, uv1, uv2, uv3, normals, tangents, indices);
            Conf.Begin("split");
            Conf.Add("positions", positions.Count);
            Conf.Add("colors", colors.Count);
            Conf.Add("uv0", uv0.Count);
            Conf.Add("uv3", uv3.Count);
            Conf.Add("normals", normals.Count);
            Conf.Add("tangents", tangents.Count);
            Conf.Add("indices", indices.Count);
            Conf.End();
            for (int i = 0; i < positions.Count; i++) Conf.Line("position " + i + " " + Conf.V(positions[i]));
            var idx = new List<string>();
            foreach (int k in indices) idx.Add(k.ToString());
            Conf.Line("indices " + string.Join(",", idx.ToArray()));

            // Back to a triangle list, through a quad's indices (shared vertices repeated), into a list holding one
            // element already.
            indices.Clear();
            indices.AddRange(new[] { 0, 1, 2, 2, 3, 0 });
            var back = new List<UIVertex> { Vertex(9) };
            CanvasRenderer.CreateUIVertexStream(back, positions, colors, uv0, uv1, uv2, uv3, normals, tangents, indices);
            Conf.Begin("create");
            Conf.Add("count", back.Count);
            Conf.End();
            for (int i = 0; i < back.Count; i++) Conf.Line("vertex " + i + " " + Show(back[i]));
            Finish();
        }
    }
}
