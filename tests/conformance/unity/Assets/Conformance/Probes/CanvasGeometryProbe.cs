using System.Collections.Generic;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("canvas-geometry")]
    public class CanvasGeometryProbe : Probe
    {
        protected override void Step()
        {
            var root = new GameObject("Root", typeof(RectTransform));
            root.transform.SetParent(transform, false);
            var canvas = root.AddComponent<Canvas>();
            canvas.renderMode = RenderMode.ScreenSpaceOverlay;
            canvas.scaleFactor = 2f;
            var child = new GameObject("Graphic", typeof(RectTransform));
            var rt = (RectTransform)child.transform;
            rt.SetParent(root.transform, false);
            rt.sizeDelta = new Vector2(80, 32);
            rt.pivot = new Vector2(0.25f, 0.75f);
            var rect = rt.rect;
            Conf.Begin("canvas");
            Conf.Add("root", Conf.B(canvas.isRootCanvas));
            Conf.Add("mode", (int)canvas.renderMode);
            Conf.Add("scale", Conf.F(canvas.scaleFactor));
            Conf.Add("sorting", Conf.B(canvas.overrideSorting));
            Conf.Add("min", Conf.V(rect.min));
            Conf.Add("size", Conf.V(rect.size));
            Conf.End();

            var renderer = child.AddComponent<CanvasRenderer>();
            var mesh = new Mesh();
            mesh.SetVertices(new List<Vector3>(8) { rect.min, rect.max, new Vector3(rect.xMax, rect.yMin) });
            mesh.SetTriangles(new List<int>(8) { 0, 1, 2 }, 0);
            renderer.SetMesh(mesh);
            renderer.materialCount = 1;
            renderer.SetMaterial(Canvas.GetDefaultCanvasMaterial(), 0);
            renderer.SetTexture(null);
            renderer.SetAlphaTexture(null);
            Conf.Begin("graphic");
            Conf.Add("vertices", mesh.vertexCount);
            Conf.Add("indices", (int)mesh.GetIndexCount(0));
            Conf.Add("cull", Conf.B(renderer.cull));
            Conf.Add("materials", renderer.materialCount);
            var material = renderer.GetMaterial(0);
            Conf.Add("default", Conf.B(material != null && material == Canvas.GetDefaultCanvasMaterial()));
            renderer.Clear();
            Conf.Add("cleared", renderer.materialCount);
            Conf.End();
            Finish();
        }
    }
}
