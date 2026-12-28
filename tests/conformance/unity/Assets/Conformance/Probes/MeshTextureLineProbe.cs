// Mesh, Texture2D, and LineRenderer conformity probe.
using System.Text;
using UnityEngine;
using UnityEngine.Rendering;

namespace RadicalConformance
{
    [ConformanceProbe("mesh-texture-line")]
    public class MeshTextureLineProbe : Probe
    {
        GameObject goBNext;
        LineRenderer lbNext;
        GameObject goBNext2;
        LineRenderer lbNext2;

        static string C(Color c)
        {
            return Conf.F(c.r) + "," + Conf.F(c.g) + "," + Conf.F(c.b) + "," + Conf.F(c.a);
        }

        static string C32(Color32 c)
        {
            return c.r + "," + c.g + "," + c.b + "," + c.a;
        }

        static string Bnd(Bounds b)
        {
            return Conf.V(b.center) + "," + Conf.V(b.extents);
        }

        static string IntArr(int[] a)
        {
            if (a == null) return "null";
            var sb = new StringBuilder();
            sb.Append("len=").Append(a.Length).Append('[');
            for (int i = 0; i < a.Length; i++)
            {
                if (i > 0) sb.Append(',');
                sb.Append(a[i]);
            }
            sb.Append(']');
            return sb.ToString();
        }

        static string CurveKeys(AnimationCurve c)
        {
            if (c == null) return "null";
            var keys = c.keys;
            var sb = new StringBuilder();
            sb.Append("n=").Append(keys.Length).Append('[');
            for (int i = 0; i < keys.Length; i++)
            {
                if (i > 0) sb.Append(';');
                sb.Append(Conf.F(keys[i].time)).Append(':').Append(Conf.F(keys[i].value));
            }
            sb.Append(']');
            return sb.ToString();
        }

        static string GradKeys(Gradient g)
        {
            if (g == null) return "null";
            var ck = g.colorKeys;
            var ak = g.alphaKeys;
            var sb = new StringBuilder();
            sb.Append("m=").Append((int)g.mode).Append(",c=").Append(ck.Length).Append('[');
            for (int i = 0; i < ck.Length; i++)
            {
                if (i > 0) sb.Append(';');
                sb.Append(Conf.F(ck[i].time)).Append(':')
                  .Append(Conf.F(ck[i].color.r)).Append(',')
                  .Append(Conf.F(ck[i].color.g)).Append(',')
                  .Append(Conf.F(ck[i].color.b));
            }
            sb.Append("],a=").Append(ak.Length).Append('[');
            for (int i = 0; i < ak.Length; i++)
            {
                if (i > 0) sb.Append(';');
                sb.Append(Conf.F(ak[i].time)).Append(':').Append(Conf.F(ak[i].alpha));
            }
            sb.Append(']');
            return sb.ToString();
        }

        void ProbeMesh()
        {
            // 1. Fresh Mesh defaults.
            var mesh = new Mesh();
            Conf.Begin("mesh-init");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("subs", mesh.subMeshCount);
            Conf.Add("read", Conf.B(mesh.isReadable));
            Conf.Add("bnd", Bnd(mesh.bounds));
            Conf.Add("vLen", mesh.vertices.Length);
            Conf.Add("nLen", mesh.normals.Length);
            Conf.Add("tLen", mesh.triangles.Length);
            Conf.Add("hasPos", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Position)));
            Conf.Add("hasNrm", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Normal)));
            Conf.End();

            // 2. Channels: vertices, normals, tangents, uv, uv2, colors, colors32 + cross conversion.
            mesh.vertices = new[] {
                new Vector3(0, 0, 0),
                new Vector3(2, 0, 0),
                new Vector3(0, 3, 0),
                new Vector3(2, 3, 4)
            };
            mesh.normals = new[] { Vector3.up, Vector3.up, Vector3.up, Vector3.up };
            mesh.tangents = new[] {
                new Vector4(1, 0, 0, 1), new Vector4(1, 0, 0, 1),
                new Vector4(1, 0, 0, 1), new Vector4(1, 0, 0, -1)
            };
            mesh.uv = new[] { new Vector2(0, 0), new Vector2(1, 0), new Vector2(0, 1), new Vector2(1, 1) };
            mesh.uv2 = new[] { new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f), new Vector2(0.5f, 0.5f) };
            mesh.colors = new[] { Color.red, Color.green, Color.blue, new Color(0.5f, 0.25f, 0.75f, 0.5f) };

            Conf.Begin("mesh-channels");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("subs", mesh.subMeshCount);
            Conf.Add("nLen", mesh.normals.Length);
            Conf.Add("tanLen", mesh.tangents.Length);
            Conf.Add("uvLen", mesh.uv.Length);
            Conf.Add("uv2Len", mesh.uv2.Length);
            Conf.Add("cLen", mesh.colors.Length);
            Conf.Add("c32Len", mesh.colors32.Length);
            Conf.Add("c32_3", C32(mesh.colors32[3]));
            Conf.Add("bndAuto", Bnd(mesh.bounds));
            // Set colors32 and read back as colors.
            mesh.colors32 = new[] {
                new Color32(255, 0, 0, 255),
                new Color32(0, 128, 255, 64),
                new Color32(10, 20, 30, 40),
                new Color32(200, 100, 50, 25)
            };
            Conf.Add("cFrom32_1", C(mesh.colors[1]));
            Conf.End();

            // 3. Vertex count change (grow & shrink) and null/empty channel resets.
            mesh.triangles = new[] { 0, 1, 2 };
            mesh.vertices = new[] {
                new Vector3(0, 0, 0),
                new Vector3(1, 0, 0),
                new Vector3(0, 1, 0),
                new Vector3(1, 1, 0),
                new Vector3(2, 2, 0)
            };
            Conf.Begin("mesh-resize-grow");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("nLen", mesh.normals.Length);
            Conf.Add("n0", mesh.normals.Length > 0 ? Conf.V(mesh.normals[0]) : "none");
            Conf.Add("n4", mesh.normals.Length > 4 ? Conf.V(mesh.normals[4]) : "none");
            Conf.Add("uvLen", mesh.uv.Length);
            Conf.Add("c32Len", mesh.colors32.Length);
            Conf.Add("tris", IntArr(mesh.triangles));
            Conf.End();

            mesh.vertices = new[] {
                new Vector3(0, 0, 0),
                new Vector3(1, 0, 0),
                new Vector3(0, 1, 0)
            };
            Conf.Begin("mesh-resize-shrink");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("nLen", mesh.normals.Length);
            Conf.Add("uvLen", mesh.uv.Length);
            Conf.Add("uv2Len", mesh.uv2.Length);
            Conf.Add("c32Len", mesh.colors32.Length);
            Conf.Add("tris", IntArr(mesh.triangles));
            // Null/empty reset of individual channels.
            mesh.normals = null;
            mesh.uv = new Vector2[0];
            Conf.Add("afterNullN", mesh.normals.Length);
            Conf.Add("hasN", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Normal)));
            Conf.Add("afterEmptyUV", mesh.uv.Length);
            Conf.Add("hasUV", Conf.B(mesh.HasVertexAttribute(VertexAttribute.TexCoord0)));
            Conf.End();

            // 4. Clear(true) vs Clear(false).
            mesh.Clear(true);
            Conf.Begin("mesh-clear-keep");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("subs", mesh.subMeshCount);
            Conf.Add("bnd", Bnd(mesh.bounds));
            Conf.Add("hasPos", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Position)));
            Conf.Add("hasTan", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Tangent)));
            Conf.Add("hasUV2", Conf.B(mesh.HasVertexAttribute(VertexAttribute.TexCoord1)));
            Conf.Add("posDim", mesh.GetVertexAttributeDimension(VertexAttribute.Position));
            Conf.Add("posFmt", (int)mesh.GetVertexAttributeFormat(VertexAttribute.Position));
            Conf.Add("tris", IntArr(mesh.triangles));
            Conf.End();

            mesh.Clear(false);
            Conf.Begin("mesh-clear-drop");
            Conf.Add("vc", mesh.vertexCount);
            Conf.Add("subs", mesh.subMeshCount);
            Conf.Add("bnd", Bnd(mesh.bounds));
            Conf.Add("hasPos", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Position)));
            Conf.Add("hasTan", Conf.B(mesh.HasVertexAttribute(VertexAttribute.Tangent)));
            Conf.Add("posDim", mesh.GetVertexAttributeDimension(VertexAttribute.Position));
            Conf.End();

            // 5. Submeshes, SetIndices, GetIndices, GetTriangles, GetTopology, GetIndexStart, GetIndexCount, GetBaseVertex.
            // The first mesh read on an empty filter supplies writable geometry.
            var owner = new GameObject("Empty mesh filter");
            var filter = owner.AddComponent<MeshFilter>();
            var sm = filter.mesh;
            sm.vertices = new[] {
                new Vector3(0, 0, 0), new Vector3(1, 0, 0), new Vector3(0, 1, 0),
                new Vector3(10, 0, 0), new Vector3(11, 0, 0), new Vector3(11, 1, 0), new Vector3(10, 1, 0),
                new Vector3(20, 0, 0), new Vector3(21, 0, 0)
            };
            sm.subMeshCount = 3;
            sm.SetIndices(new[] { 0, 1, 2 }, MeshTopology.Triangles, 0, false, 0);
            sm.SetIndices(new[] { 0, 1, 2, 3 }, MeshTopology.Quads, 1, false, 3);
            sm.SetIndices(new[] { 0, 1 }, MeshTopology.Lines, 2, false, 7);

            Conf.Begin("mesh-submeshes");
            Conf.Add("subs", filter.sharedMesh.subMeshCount);
            for (int i = 0; i < 3; i++)
            {
                Conf.Add("topo" + i, (int)sm.GetTopology(i));
                Conf.Add("start" + i, (int)sm.GetIndexStart(i));
                Conf.Add("cnt" + i, (int)sm.GetIndexCount(i));
                Conf.Add("base" + i, (int)sm.GetBaseVertex(i));
            }
            Conf.Add("idx1Raw", IntArr(sm.GetIndices(1, false)));
            Conf.Add("idx1App", IntArr(sm.GetIndices(1, true)));
            Conf.Add("tri1Raw", IntArr(sm.GetTriangles(1, false)));
            Conf.Add("tri1App", IntArr(sm.GetTriangles(1, true)));
            // Assigning mesh.triangles collapses subMeshCount?
            sm.triangles = new[] { 0, 1, 2 };
            Conf.Add("afterTrisSubs", sm.subMeshCount);
            Conf.Add("afterTrisCnt0", (int)sm.GetIndexCount(0));
            Conf.End();

            // 6. Bounds manual override vs RecalculateBounds (including unreferenced vertex).
            var bm = new Mesh();
            bm.vertices = new[] {
                new Vector3(0, 0, 0),
                new Vector3(2, 0, 0),
                new Vector3(0, 2, 0),
                new Vector3(100, 100, 100) // unreferenced by triangles
            };
            bm.SetIndices(new[] { 0, 1, 2 }, MeshTopology.Triangles, 0, false, 0);
            Conf.Begin("mesh-bounds");
            Conf.Add("afterVerts", Bnd(bm.bounds));
            bm.bounds = new Bounds(new Vector3(5, 6, 7), new Vector3(10, 20, 30));
            Conf.Add("manual", Bnd(bm.bounds));
            bm.SetIndices(new[] { 0, 1, 2 }, MeshTopology.Triangles, 0, false, 0);
            Conf.Add("afterNoCalc", Bnd(bm.bounds));
            bm.RecalculateBounds();
            Conf.Add("afterRecalc", Bnd(bm.bounds));
            // Also check vertices = empty reset after clearing triangles.
            bm.triangles = new int[0];
            bm.vertices = new Vector3[0];
            Conf.Add("afterEmptyVertsVC", bm.vertexCount);
            Conf.Add("afterEmptyVertsSubs", bm.subMeshCount);
            Conf.Add("afterEmptyVertsBnd", Bnd(bm.bounds));
            Conf.End();

            // 7. RecalculateNormals: unequal-area triangles sharing a vertex + unreferenced vertex.
            // Tri A: (0,0,0)-(1,0,0)-(0,1,0) -> normal (0,0,-1), area = 0.5 (cross = (0,0,-1) or (0,0,+1)?)
            // Tri B: (0,0,0)-(0,0,4)-(0,4,0) -> normal (-1,0,0), area = 8.0
            var nm = new Mesh();
            nm.vertices = new[] {
                new Vector3(0, 0, 0),
                new Vector3(1, 0, 0),
                new Vector3(0, 1, 0),
                new Vector3(0, 0, 4),
                new Vector3(0, 4, 0),
                new Vector3(9, 9, 9) // unreferenced
            };
            nm.triangles = new[] { 0, 1, 2, 0, 3, 4 };
            nm.RecalculateNormals();
            var ns = nm.normals;
            Conf.Begin("mesh-normals");
            Conf.Add("len", ns.Length);
            Conf.Add("n0", Conf.V(ns[0])); // shared between small and large tri
            Conf.Add("n1", Conf.V(ns[1]));
            Conf.Add("n3", Conf.V(ns[3]));
            Conf.Add("n5", Conf.V(ns[5])); // unreferenced
            Conf.End();

            // 8. UploadMeshData(false) vs UploadMeshData(true).
            var um = new Mesh();
            um.vertices = new[] { Vector3.zero, Vector3.right, Vector3.up };
            um.triangles = new[] { 0, 1, 2 };
            um.UploadMeshData(false);
            bool readAfterFalse = um.isReadable;
            um.UploadMeshData(true);
            bool readAfterTrue = um.isReadable;
            Conf.Begin("mesh-upload");
            Conf.Add("afterFalse", Conf.B(readAfterFalse));
            Conf.Add("afterTrue", Conf.B(readAfterTrue));
            Conf.End();

            Destroy(mesh);
            Destroy(owner);
            Destroy(sm);
            Destroy(bm);
            Destroy(nm);
            Destroy(um);
        }

        void ProbeTexture2D()
        {
            // 1. Creation defaults, mipmapCount, format, filterMode, wrapMode.
            var tNoMip = new Texture2D(4, 3, TextureFormat.RGBA32, false);
            var tMip = new Texture2D(4, 3, TextureFormat.RGBA32, true);
            var tMip2 = new Texture2D(8, 8, TextureFormat.RGBA32, 2, false);
            var tMip3 = new Texture2D(4, 4, TextureFormat.RGBA32, 3, false);

            Conf.Begin("tex-init");
            Conf.Add("w", tNoMip.width);
            Conf.Add("h", tNoMip.height);
            Conf.Add("mipsNo", tNoMip.mipmapCount);
            Conf.Add("mipsYes", tMip.mipmapCount);
            Conf.Add("mips2", tMip2.mipmapCount);
            Conf.Add("mips3", tMip3.mipmapCount);
            Conf.Add("fmt", (int)tNoMip.format);
            Conf.Add("read", Conf.B(tNoMip.isReadable));
            Conf.Add("filt", (int)tNoMip.filterMode);
            Conf.Add("wrap", (int)tNoMip.wrapMode);
            Conf.Add("wrapU", (int)tNoMip.wrapModeU);
            Conf.Add("wrapV", (int)tNoMip.wrapModeV);
            Conf.Add("texel", Conf.V(tNoMip.texelSize));
            Conf.Add("initPx", C(tNoMip.GetPixel(0, 0)));
            Conf.End();

            // 2. SetPixel/GetPixel, SetPixels/GetPixels, SetPixels32/GetPixels32.
            var tex = new Texture2D(4, 2, TextureFormat.RGBA32, false);
            var src32 = new Color32[8];
            for (int y = 0; y < 2; y++)
                for (int x = 0; x < 4; x++)
                    src32[y * 4 + x] = new Color32((byte)(x * 64 + 16), (byte)(y * 128 + 32), (byte)((x + y) * 30), 255);
            tex.SetPixels32(src32);
            tex.SetPixel(2, 1, new Color(0.5f, 0.25f, 0.75f, 0.5f));
            var got32 = tex.GetPixels32();
            var subC = tex.GetPixels(1, 0, 2, 2);

            Conf.Begin("tex-pixels");
            Conf.Add("len32", got32.Length);
            Conf.Add("p00", C32(got32[0]));
            Conf.Add("p21", C32(got32[6]));
            Conf.Add("subLen", subC.Length);
            Conf.Add("sub0", C(subC[0]));
            Conf.Add("sub3", C(subC[3]));
            // Sub-rect SetPixels32.
            tex.SetPixels32(0, 1, 2, 1, new[] { new Color32(11, 22, 33, 44), new Color32(55, 66, 77, 88) });
            Conf.Add("afterSub01", C32(tex.GetPixels32()[4]));
            Conf.Add("afterSub11", C32(tex.GetPixels32()[5]));
            Conf.End();

            // 3. Out-of-bounds GetPixel & GetPixelBilinear across Repeat, Clamp, Mirror, MirrorOnce (with negative coords!).
            var wtex = new Texture2D(4, 2, TextureFormat.RGBA32, false);
            wtex.SetPixels32(new[] {
                new Color32(10, 0, 0, 255), new Color32(60, 0, 0, 255), new Color32(120, 0, 0, 255), new Color32(240, 0, 0, 255),
                new Color32(10, 200, 0, 255), new Color32(60, 200, 0, 255), new Color32(120, 200, 0, 255), new Color32(240, 200, 0, 255)
            });

            var modes = new[] { TextureWrapMode.Repeat, TextureWrapMode.Clamp, TextureWrapMode.Mirror, TextureWrapMode.MirrorOnce };
            string[] modeNames = { "repeat", "clamp", "mirror", "mirroronce" };
            int[] xs = { -5, -4, -2, -1, 0, 3, 4, 5, 7, 8 };
            float[] us = { -0.75f, -0.25f, 0f, 0.25f, 1.0f, 1.25f, 1.75f, 2.25f };
            for (int mi = 0; mi < modes.Length; mi++)
            {
                wtex.wrapMode = modes[mi];
                Conf.Begin("tex-wrap-px-" + modeNames[mi]);
                for (int i = 0; i < xs.Length; i++)
                    Conf.Add("x" + xs[i], C(wtex.GetPixel(xs[i], -1)));
                Conf.End();

                Conf.Begin("tex-wrap-bi-" + modeNames[mi]);
                for (int i = 0; i < us.Length; i++)
                    Conf.Add("u" + i, C(wtex.GetPixelBilinear(us[i], 0.25f)));
                Conf.End();
            }

            // Separate wrapModeU / wrapModeV + filterMode effect on GetPixelBilinear.
            wtex.wrapModeU = TextureWrapMode.Repeat;
            wtex.wrapModeV = TextureWrapMode.Clamp;
            wtex.filterMode = FilterMode.Point;
            Color biPoint = wtex.GetPixelBilinear(0.25f, 0.5f);
            wtex.filterMode = FilterMode.Bilinear;
            Color biBilinear = wtex.GetPixelBilinear(0.25f, 0.5f);
            Conf.Begin("tex-wrap-uv-filter");
            Conf.Add("wrapU", (int)wtex.wrapModeU);
            Conf.Add("wrapV", (int)wtex.wrapModeV);
            Conf.Add("pxNeg", C(wtex.GetPixel(-1, -1)));
            Conf.Add("pxHi", C(wtex.GetPixel(4, 5)));
            Conf.Add("biPoint", C(biPoint));
            Conf.Add("biBilin", C(biBilinear));
            Conf.Add("same", Conf.B(biPoint == biBilinear));
            Conf.End();

            // 4. Out-of-bounds SetPixel behavior (Repeat vs Clamp).
            var stex = new Texture2D(4, 2, TextureFormat.RGBA32, false);
            stex.SetPixels32(new Color32[8]);
            stex.wrapMode = TextureWrapMode.Repeat;
            stex.SetPixel(-1, 0, Color.red);
            stex.SetPixel(4, 1, Color.green);
            var stexClamp = new Texture2D(4, 2, TextureFormat.RGBA32, false);
            stexClamp.SetPixels32(new Color32[8]);
            stexClamp.wrapMode = TextureWrapMode.Clamp;
            stexClamp.SetPixel(-1, 0, Color.red);
            stexClamp.SetPixel(4, 1, Color.green);
            Conf.Begin("tex-setpixel-oob");
            Conf.Add("p30", C(stex.GetPixel(3, 0)));
            Conf.Add("p01", C(stex.GetPixel(0, 1)));
            Conf.Add("p00", C(stex.GetPixel(0, 0)));
            Conf.Add("c30", C(stexClamp.GetPixel(3, 0)));
            Conf.Add("c01", C(stexClamp.GetPixel(0, 1)));
            Conf.Add("c00", C(stexClamp.GetPixel(0, 0)));
            Conf.End();
            Destroy(stexClamp);

            // 5. Formats: RGB24, Alpha8, R8.
            var tRgb = new Texture2D(2, 2, TextureFormat.RGB24, false);
            tRgb.SetPixel(0, 0, new Color(0.2f, 0.4f, 0.6f, 0.25f));
            var tA8 = new Texture2D(2, 2, TextureFormat.Alpha8, false);
            tA8.SetPixel(0, 0, new Color(0.2f, 0.4f, 0.6f, 0.5f));
            var tR8 = new Texture2D(2, 2, TextureFormat.R8, false);
            tR8.SetPixel(0, 0, new Color(0.5f, 0.4f, 0.6f, 0.25f));
            Conf.Begin("tex-formats");
            Conf.Add("rgbFmt", (int)tRgb.format);
            Conf.Add("rgbPx", C(tRgb.GetPixel(0, 0)));
            Conf.Add("a8Fmt", (int)tA8.format);
            Conf.Add("a8Px", C(tA8.GetPixel(0, 0)));
            Conf.Add("r8Fmt", (int)tR8.format);
            Conf.Add("r8Px", C(tR8.GetPixel(0, 0)));
            Conf.End();

            // 6. Reinitialize & Apply(updateMipmaps, makeNoLongerReadable).
            var rtex = new Texture2D(4, 4, TextureFormat.RGBA32, true);
            rtex.SetPixels32(new Color32[16]);
            bool re1 = rtex.Reinitialize(8, 4);
            int w1 = rtex.width, h1 = rtex.height, m1 = rtex.mipmapCount, f1 = (int)rtex.format;
            bool re2 = rtex.Reinitialize(2, 2, TextureFormat.RGB24, false);
            int w2 = rtex.width, h2 = rtex.height, m2 = rtex.mipmapCount, f2 = (int)rtex.format;
            rtex.Apply(false, true);
            bool readAfter = rtex.isReadable;
            bool reAfter = false;
            bool reAfterThrew = false;
            try { reAfter = rtex.Reinitialize(4, 4); }
            catch (UnityException) { reAfterThrew = true; }
            Conf.Begin("tex-reinit-apply");
            Conf.Add("re1", Conf.B(re1));
            Conf.Add("w1", w1); Conf.Add("h1", h1); Conf.Add("m1", m1); Conf.Add("f1", f1);
            Conf.Add("re2", Conf.B(re2));
            Conf.Add("w2", w2); Conf.Add("h2", h2); Conf.Add("m2", m2); Conf.Add("f2", f2);
            Conf.Add("readAfter", Conf.B(readAfter));
            Conf.Add("reAfter", Conf.B(reAfter));
            Conf.Add("reAfterThrew", Conf.B(reAfterThrew));
            Conf.End();

            Destroy(tNoMip); Destroy(tMip); Destroy(tMip2); Destroy(tMip3);
            Destroy(tex); Destroy(wtex); Destroy(stex);
            Destroy(tRgb); Destroy(tA8); Destroy(tR8); Destroy(rtex);
        }

        void ProbeLineRenderer()
        {
            var go = new GameObject("LineObj");
            var lr = go.AddComponent<LineRenderer>();

            // 1. Fresh LineRenderer defaults.
            Conf.Begin("line-init");
            Conf.Add("cnt", lr.positionCount);
            Conf.Add("p0", Conf.V(lr.GetPosition(0)));
            Conf.Add("p1", Conf.V(lr.GetPosition(1)));
            Conf.Add("sw", Conf.F(lr.startWidth));
            Conf.Add("ew", Conf.F(lr.endWidth));
            Conf.Add("wm", Conf.F(lr.widthMultiplier));
            Conf.Add("wc", CurveKeys(lr.widthCurve));
            Conf.Add("sc", C(lr.startColor));
            Conf.Add("ec", C(lr.endColor));
            Conf.Add("cg", GradKeys(lr.colorGradient));
            Conf.Add("loop", Conf.B(lr.loop));
            Conf.Add("world", Conf.B(lr.useWorldSpace));
            Conf.Add("align", (int)lr.alignment);
            Conf.Add("texMode", (int)lr.textureMode);
            Conf.Add("corners", lr.numCornerVertices);
            Conf.Add("caps", lr.numCapVertices);
            Conf.Add("tScale", Conf.V(lr.textureScale));
            Conf.End();

            // 2. Positions: grow, shrink, negative clamp, SetPositions/GetPositions (short & long arrays).
            lr.positionCount = 4;
            lr.SetPosition(0, new Vector3(1, 2, 3));
            lr.SetPosition(1, new Vector3(4, 5, 6));
            lr.SetPosition(2, new Vector3(7, 8, 9));
            lr.SetPosition(3, new Vector3(10, 11, 12));
            lr.positionCount = 2; // shrink: preserves 0 and 1
            Vector3 p0s = lr.GetPosition(0), p1s = lr.GetPosition(1);
            lr.positionCount = 4; // grow: preserves 0 and 1, zero-fills 2 and 3
            Vector3 p2g = lr.GetPosition(2), p3g = lr.GetPosition(3);

            // SetPositions with shorter array (2 < 4) and longer array (5 > 4).
            lr.SetPositions(new[] { new Vector3(20, 0, 0), new Vector3(30, 0, 0) });
            int cntAfterShortSet = lr.positionCount;
            Vector3 p0AfterShort = lr.GetPosition(0);
            Vector3 p2AfterShort = cntAfterShortSet > 2 ? lr.GetPosition(2) : new Vector3(-99, -99, -99);

            lr.positionCount = 3;
            lr.SetPositions(new[] { new Vector3(1, 0, 0), new Vector3(2, 0, 0), new Vector3(3, 0, 0), new Vector3(4, 0, 0) });
            int cntAfterLongSet = lr.positionCount;

            var exactBuf = new Vector3[3];
            int gotExact = lr.GetPositions(exactBuf);
            var longBuf = new Vector3[5];
            longBuf[3] = new Vector3(99, 99, 99);
            int gotLong = lr.GetPositions(longBuf);

            lr.positionCount = 0;
            int cntZero = lr.positionCount;

            Conf.Begin("line-positions");
            Conf.Add("p0s", Conf.V(p0s));
            Conf.Add("p1s", Conf.V(p1s));
            Conf.Add("p2g", Conf.V(p2g));
            Conf.Add("p3g", Conf.V(p3g));
            Conf.Add("cntShortSet", cntAfterShortSet);
            Conf.Add("p0Short", Conf.V(p0AfterShort));
            Conf.Add("p2Short", Conf.V(p2AfterShort));
            Conf.Add("cntLongSet", cntAfterLongSet);
            Conf.Add("gotExact", gotExact);
            Conf.Add("exact1", Conf.V(exactBuf[1]));
            Conf.Add("gotLong", gotLong);
            Conf.Add("long2", Conf.V(longBuf[2]));
            Conf.Add("long3", Conf.V(longBuf[3]));
            Conf.Add("cntZero", cntZero);
            Conf.End();

            // 3. Width interactions: startWidth / endWidth / widthMultiplier / widthCurve.
            var goW = new GameObject("LineW");
            var lw = goW.AddComponent<LineRenderer>();
            lw.startWidth = 2f;
            Conf.Begin("line-width-1");
            Conf.Add("sw", Conf.F(lw.startWidth));
            Conf.Add("ew", Conf.F(lw.endWidth));
            Conf.Add("wm", Conf.F(lw.widthMultiplier));
            Conf.Add("wc", CurveKeys(lw.widthCurve));
            lw.endWidth = 4f;
            Conf.Add("sw2", Conf.F(lw.startWidth));
            Conf.Add("ew2", Conf.F(lw.endWidth));
            Conf.Add("wm2", Conf.F(lw.widthMultiplier));
            Conf.Add("wc2", CurveKeys(lw.widthCurve));
            lw.widthMultiplier = 0.5f;
            Conf.Add("sw3", Conf.F(lw.startWidth));
            Conf.Add("ew3", Conf.F(lw.endWidth));
            Conf.Add("wm3", Conf.F(lw.widthMultiplier));
            Conf.End();

            lw.widthMultiplier = 0f;
            lw.startWidth = 3f;
            Conf.Begin("line-width-zero");
            Conf.Add("sw", Conf.F(lw.startWidth));
            Conf.Add("ew", Conf.F(lw.endWidth));
            Conf.Add("wm", Conf.F(lw.widthMultiplier));
            Conf.Add("wc", CurveKeys(lw.widthCurve));
            // Custom 3-key curve + negative width clamping.
            var curve = new AnimationCurve(new Keyframe(0f, 0.25f), new Keyframe(0.5f, 1f), new Keyframe(1f, 0.75f));
            lw.widthMultiplier = 2f;
            lw.widthCurve = curve;
            Conf.Add("cSw", Conf.F(lw.startWidth));
            Conf.Add("cEw", Conf.F(lw.endWidth));
            lw.startWidth = 4f;
            Conf.Add("cWcAfter", CurveKeys(lw.widthCurve));
            lw.widthMultiplier = -2f;
            Conf.Add("negWm", Conf.F(lw.widthMultiplier));
            lw.startWidth = -1f;
            Conf.Add("negSw", Conf.F(lw.startWidth));
            Conf.End();

            // 4. Color interactions: startColor / endColor / colorGradient.
            var goC = new GameObject("LineC");
            var lc = goC.AddComponent<LineRenderer>();
            lc.startColor = new Color(1f, 0f, 0f, 0.5f);
            Conf.Begin("line-color-1");
            Conf.Add("sc", C(lc.startColor));
            Conf.Add("ec", C(lc.endColor));
            Conf.Add("cg", GradKeys(lc.colorGradient));
            lc.endColor = new Color(0f, 0f, 1f, 0.25f);
            Conf.Add("sc2", C(lc.startColor));
            Conf.Add("ec2", C(lc.endColor));
            Conf.Add("cg2", GradKeys(lc.colorGradient));
            Conf.End();

            var grad = new Gradient();
            grad.mode = GradientMode.Fixed;
            grad.SetKeys(
                new[] {
                    new GradientColorKey(new Color(0.25f, 0.5f, 0.75f), 0f),
                    new GradientColorKey(new Color(0.5f, 0.5f, 0.5f), 0.5f),
                    new GradientColorKey(new Color(1f, 0.5f, 0f), 1f)
                },
                new[] {
                    new GradientAlphaKey(0.25f, 0f),
                    new GradientAlphaKey(0.75f, 1f)
                });
            lc.colorGradient = grad;
            var gotGrad = lc.colorGradient;
            Conf.Begin("line-color-2");
            Conf.Add("sc", C(lc.startColor));
            Conf.Add("ec", C(lc.endColor));
            Conf.Add("cg", GradKeys(gotGrad));
            // Modifying gotGrad copy must not mutate lc.colorGradient.
            gotGrad.mode = GradientMode.Blend;
            Conf.Add("copyIsolated", Conf.B(lc.colorGradient.mode == GradientMode.Fixed));
            lc.startColor = new Color(0f, 1f, 0f, 1f);
            Conf.Add("cgAfterSc", GradKeys(lc.colorGradient));
            Conf.End();

            // 5. Settings round-trip & clamping.
            lr.loop = true;
            lr.useWorldSpace = false;
            lr.alignment = LineAlignment.TransformZ;
            lr.textureMode = LineTextureMode.Tile;
            lr.numCornerVertices = 5;
            lr.numCapVertices = 7;
            lr.textureScale = new Vector2(2f, 0.5f);
            Conf.Begin("line-settings");
            Conf.Add("loop", Conf.B(lr.loop));
            Conf.Add("world", Conf.B(lr.useWorldSpace));
            Conf.Add("align", (int)lr.alignment);
            Conf.Add("texMode", (int)lr.textureMode);
            Conf.Add("corners", lr.numCornerVertices);
            Conf.Add("caps", lr.numCapVertices);
            Conf.Add("tScale", Conf.V(lr.textureScale));
            lr.numCornerVertices = -3;
            lr.numCapVertices = -4;
            Conf.Add("negCorners", lr.numCornerVertices);
            Conf.Add("negCaps", lr.numCapVertices);
            Conf.End();

            // 6. Bounds & localBounds (world space vs local space, transform offset/scale, width).
            var goB = new GameObject("LineB");
            goB.transform.position = new Vector3(10f, 20f, 30f);
            goB.transform.localScale = new Vector3(2f, 4f, 8f);
            var lb = goB.AddComponent<LineRenderer>();
            lb.widthMultiplier = 2f;
            lb.positionCount = 2;
            lb.SetPosition(0, new Vector3(0f, 0f, 0f));
            lb.SetPosition(1, new Vector3(4f, 0f, 0f));
            lb.useWorldSpace = true;
            Conf.Begin("line-bounds");
            Conf.Add("wBnd", Bnd(lb.bounds));
            Conf.Add("wLoc", Bnd(lb.localBounds));
            lb.useWorldSpace = false;
            Conf.Add("lBnd", Bnd(lb.bounds));
            Conf.Add("lLoc", Bnd(lb.localBounds));
            lb.widthMultiplier = 0f;
            Conf.Add("lBndW0", Bnd(lb.bounds));
            Conf.Add("lLocW0", Bnd(lb.localBounds));
            lb.positionCount = 0;
            Conf.Add("emptyBnd", Bnd(lb.bounds));
            Conf.Add("emptyLoc", Bnd(lb.localBounds));
            Conf.End();

            Destroy(go);
            Destroy(goW);
            Destroy(goC);
            Destroy(goB);

            // 7. Width-only changes across frames (Frame 0 -> Frame 1) without touching positions.
            goBNext = new GameObject("LineBNext");
            lbNext = goBNext.AddComponent<LineRenderer>();
            lbNext.useWorldSpace = false;
            lbNext.widthMultiplier = 2f;
            lbNext.positionCount = 2;
            lbNext.SetPosition(0, new Vector3(0f, 0f, 0f));
            lbNext.SetPosition(1, new Vector3(4f, 0f, 0f));
            Bounds f0Init = lbNext.bounds;
            lbNext.widthMultiplier = 6f;
            Bounds f0AfterWm = lbNext.bounds;
            Bounds f0AfterWmLoc = lbNext.localBounds;

            goBNext2 = new GameObject("LineBNext2");
            lbNext2 = goBNext2.AddComponent<LineRenderer>();
            lbNext2.useWorldSpace = false;
            lbNext2.widthMultiplier = 1f;
            lbNext2.positionCount = 2;
            lbNext2.SetPosition(0, new Vector3(0f, 0f, 0f));
            lbNext2.SetPosition(1, new Vector3(4f, 0f, 0f));
            Bounds f0SwInit = lbNext2.bounds;
            lbNext2.startWidth = 6f;
            Bounds f0AfterSw = lbNext2.bounds;

            Conf.Begin("line-bounds-width-f0");
            Conf.Add("init", Bnd(f0Init));
            Conf.Add("afterWm", Bnd(f0AfterWm));
            Conf.Add("afterWmLoc", Bnd(f0AfterWmLoc));
            Conf.Add("swInit", Bnd(f0SwInit));
            Conf.Add("afterSw", Bnd(f0AfterSw));
            Conf.End();
        }

        protected override void Step()
        {
            if (Frame == 0)
            {
                ProbeMesh();
                ProbeTexture2D();
                ProbeLineRenderer();
                return;
            }
            if (Frame == 1)
            {
                Conf.Begin("line-bounds-width-f1");
                Conf.Add("wm", Bnd(lbNext.bounds));
                Conf.Add("wmLoc", Bnd(lbNext.localBounds));
                Conf.Add("sw", Bnd(lbNext2.bounds));
                Conf.Add("swLoc", Bnd(lbNext2.localBounds));
                Conf.End();
                Destroy(goBNext);
                Destroy(goBNext2);
                Finish();
            }
        }
    }
}
