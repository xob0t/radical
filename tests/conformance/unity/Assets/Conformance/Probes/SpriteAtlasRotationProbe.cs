using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("sprite-atlas-rotation")]
    public class SpriteAtlasRotationProbe : Probe
    {
        public Sprite[] sprites;
        public int[] spriteIds;
        public Vector4[] opaqueBoxes; // xMin, yMin, xMax, yMax of guaranteed opaque interior in sprite pixel space

        static bool SampleMatches(Texture2D tex, Vector2 uv, Vector2 expectedPx, int id)
        {
            if (uv.x < 0f || uv.x > 1f || uv.y < 0f || uv.y > 1f) return false;
            int px = Mathf.Clamp(Mathf.FloorToInt(uv.x * tex.width), 0, tex.width - 1);
            int py = Mathf.Clamp(Mathf.FloorToInt(uv.y * tex.height), 0, tex.height - 1);
            Color32 c = tex.GetPixel(px, py);
            if (c.a < 250) return false;
            if (Mathf.Abs(c.b - id) > 2) return false;
            return Mathf.Abs(c.r - expectedPx.x) <= 2.5f && Mathf.Abs(c.g - expectedPx.y) <= 2.5f;
        }

        static bool SampleMeshAtPixel(Sprite sp, Vector2 targetPx, int id)
        {
            Texture2D tex = sp.texture;
            Vector2[] verts = sp.vertices;
            Vector2[] uvs = sp.uv;
            ushort[] tris = sp.triangles;
            for (int t = 0; t + 2 < tris.Length; t += 3)
            {
                int ia = tris[t], ib = tris[t + 1], ic = tris[t + 2];
                Vector2 a = verts[ia] * sp.pixelsPerUnit + sp.pivot;
                Vector2 b = verts[ib] * sp.pixelsPerUnit + sp.pivot;
                Vector2 c = verts[ic] * sp.pixelsPerUnit + sp.pivot;
                float denom = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (Mathf.Abs(denom) < 1e-6f) continue;
                float w0 = ((b.y - c.y) * (targetPx.x - c.x) + (c.x - b.x) * (targetPx.y - c.y)) / denom;
                float w1 = ((c.y - a.y) * (targetPx.x - c.x) + (a.x - c.x) * (targetPx.y - c.y)) / denom;
                float w2 = 1f - w0 - w1;
                if (w0 >= -1e-4f && w1 >= -1e-4f && w2 >= -1e-4f)
                {
                    Vector2 uv = w0 * uvs[ia] + w1 * uvs[ib] + w2 * uvs[ic];
                    return SampleMatches(tex, uv, targetPx, id);
                }
            }
            return false;
        }

        static bool CheckMesh(Sprite sp, int id, Vector4 box)
        {
            Texture2D tex = sp.texture;
            if (!tex) return false;
            Vector2[] verts = sp.vertices;
            Vector2[] uvs = sp.uv;
            ushort[] tris = sp.triangles;
            if (verts.Length < 3 || uvs.Length != verts.Length || tris.Length < 3) return false;
            // Sample two asymmetric points inside the guaranteed opaque interior via mesh barycentric interpolation.
            Vector2 p0 = new Vector2(Mathf.Lerp(box.x + 2f, box.z - 2f, 0.25f), Mathf.Lerp(box.y + 2f, box.w - 2f, 0.3f));
            Vector2 p1 = new Vector2(Mathf.Lerp(box.x + 2f, box.z - 2f, 0.75f), Mathf.Lerp(box.y + 2f, box.w - 2f, 0.7f));
            return SampleMeshAtPixel(sp, p0, id) && SampleMeshAtPixel(sp, p1, id);
        }

        static bool CheckOverride(Sprite sp, int id, Vector4 box)
        {
            Texture2D tex = sp.texture;
            if (!tex) return false;
            // Asymmetric triangle strictly inside the sprite's opaque interior.
            Vector2[] ov = new Vector2[] {
                new Vector2(box.x + 2.5f, box.y + 2.5f),
                new Vector2(box.x + 3.5f, Mathf.Lerp(box.y + 2.5f, box.w - 2.5f, 0.75f)),
                new Vector2(Mathf.Lerp(box.x + 2.5f, box.z - 2.5f, 0.8f), box.y + 4.5f),
            };
            sp.OverrideGeometry(ov, new ushort[] { 0, 1, 2 });
            Vector2[] verts = sp.vertices;
            Vector2[] uvs = sp.uv;
            if (verts.Length != 3 || uvs.Length != 3) return false;
            for (int i = 0; i < 3; i++)
            {
                Vector2 px = verts[i] * sp.pixelsPerUnit + sp.pivot;
                if (!SampleMatches(tex, uvs[i], px, id)) return false;
            }
            return true;
        }

        protected override void Step()
        {
            bool allPacked = sprites != null && sprites.Length > 0;
            bool meshOk = true;
            bool overrideOk = true;
            int rotMask = 0;
            int rotatedCount = 0;

            for (int i = 0; i < sprites.Length; i++)
            {
                Sprite sp = sprites[i];
                if (!sp || !sp.packed || !sp.texture)
                {
                    allPacked = false;
                    meshOk = false;
                    overrideOk = false;
                    continue;
                }
                int rot = (int)sp.packingRotation;
                rotMask |= 1 << rot;
                if (rot != 0) rotatedCount++;
                if (!CheckMesh(sp, spriteIds[i], opaqueBoxes[i])) meshOk = false;
                if (!CheckOverride(sp, spriteIds[i], opaqueBoxes[i])) overrideOk = false;
            }

            Conf.Begin("atlas_rot");
            Conf.Add("packed", Conf.B(allPacked));
            Conf.Add("has_rotated", Conf.B(rotatedCount > 0));
            Conf.Add("has_flip_h_or_v", Conf.B((rotMask & ((1 << 1) | (1 << 2))) != 0));
            Conf.Add("has_rot180", Conf.B((rotMask & (1 << 3)) != 0));
            Conf.Add("mesh_ok", Conf.B(meshOk));
            Conf.Add("override_ok", Conf.B(overrideOk));
            Conf.End();
            Finish();
        }
    }
}
