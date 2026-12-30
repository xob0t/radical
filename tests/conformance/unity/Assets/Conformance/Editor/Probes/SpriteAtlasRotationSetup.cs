using System.Collections.Generic;
using System.IO;
using UnityEditor;
using UnityEditor.U2D;
using UnityEngine;
using UnityEngine.U2D;

namespace RadicalConformance
{
    static class SpriteAtlasRotationSetup
    {
        static Sprite MakeAsymmetricSprite(string name, int w, int h, int kind, Vector2 pivot, int id, out Vector4 opaqueBox)
        {
            var tex = new Texture2D(w, h, TextureFormat.RGBA32, false);
            var clear = new Color32(0, 0, 0, 0);
            int ox0 = 4, oy0 = 6, ox1 = w - 8, oy1 = h - 4;
            if (kind == 0)
            {
                // Right triangle (bottom-left corner dense) -> guaranteed opaque core box in lower-left quadrant
                opaqueBox = new Vector4(ox0, oy0, ox0 + (ox1 - ox0) * 0.45f, oy0 + (oy1 - oy0) * 0.45f);
            }
            else
            {
                // Off-center trimmed rectangle -> entire trimmed box is opaque
                ox0 = 10; oy0 = 5; ox1 = w - 2; oy1 = h - 9;
                opaqueBox = new Vector4(ox0, oy0, ox1, oy1);
            }

            for (int y = 0; y < h; y++)
            {
                for (int x = 0; x < w; x++)
                {
                    bool inside;
                    if (kind == 0)
                    {
                        inside = x >= ox0 && y >= oy0 &&
                                 (x - ox0) * (oy1 - oy0) + (y - oy0) * (ox1 - ox0) <= (ox1 - ox0) * (oy1 - oy0);
                    }
                    else
                    {
                        inside = x >= ox0 && x < ox1 && y >= oy0 && y < oy1;
                    }
                    tex.SetPixel(x, y, inside ? new Color32((byte)x, (byte)y, (byte)id, 255) : clear);
                }
            }
            tex.Apply();
            string path = ConformanceBuild.Gen + "/" + name + ".png";
            File.WriteAllBytes(path, tex.EncodeToPNG());
            Object.DestroyImmediate(tex);
            AssetDatabase.ImportAsset(path);

            var ti = (TextureImporter)AssetImporter.GetAtPath(path);
            ti.textureType = TextureImporterType.Sprite;
            ti.spriteImportMode = SpriteImportMode.Single;
            ti.spritePixelsPerUnit = 100f;
            ti.isReadable = true;
            ti.mipmapEnabled = false;
            ti.filterMode = FilterMode.Point;
            ti.npotScale = TextureImporterNPOTScale.None;
            ti.textureCompression = TextureImporterCompression.Uncompressed;
            var s = new TextureImporterSettings();
            ti.ReadTextureSettings(s);
            s.spriteMeshType = SpriteMeshType.Tight;
            s.spriteAlignment = (int)SpriteAlignment.Custom;
            s.spritePivot = pivot;
            ti.SetTextureSettings(s);
            ti.SaveAndReimport();
            return AssetDatabase.LoadAssetAtPath<Sprite>(path);
        }

        [ProbeSetup]
        static void Setup(SpriteAtlasRotationProbe probe)
        {
            EditorSettings.spritePackerMode = SpritePackerMode.SpriteAtlasV2;
            int[,] sizes = new int[,] {
                {96, 40}, {40, 96}, {88, 36}, {36, 88},
                {112, 48}, {48, 112}, {72, 32}, {32, 72},
                {100, 44}, {44, 100}, {80, 36}, {36, 80},
                {120, 52}, {52, 120}, {64, 30}, {30, 64},
            };
            var sprites = new List<Sprite>();
            var ids = new List<int>();
            var boxes = new List<Vector4>();
            for (int i = 0; i < sizes.GetLength(0); i++)
            {
                int w = sizes[i, 0], h = sizes[i, 1];
                int kind = i % 2;
                var pivot = new Vector2(0.15f + 0.1f * (i % 7), 0.2f + 0.1f * ((i * 3) % 7));
                int id = 40 + i * 12;
                Vector4 box;
                sprites.Add(MakeAsymmetricSprite("AtlasRot_" + i, w, h, kind, pivot, id, out box));
                ids.Add(id);
                boxes.Add(box);
            }

            probe.sprites = sprites.ToArray();
            probe.spriteIds = ids.ToArray();
            probe.opaqueBoxes = boxes.ToArray();

            var atlas = new SpriteAtlasAsset();
            atlas.Add(sprites.ToArray());
            string path = ConformanceBuild.Gen + "/ProbeRotated.spriteatlasv2";
            SpriteAtlasAsset.Save(atlas, path);
            AssetDatabase.ImportAsset(path);

            var imp = (SpriteAtlasImporter)AssetImporter.GetAtPath(path);
            var ps = imp.packingSettings;
            ps.enableRotation = true;
            ps.enableTightPacking = true;
            ps.padding = 2;
            imp.packingSettings = ps;

            var ts = imp.textureSettings;
            ts.readable = true;
            ts.generateMipMaps = false;
            ts.filterMode = FilterMode.Point;
            ts.sRGB = false;
            imp.textureSettings = ts;

            var plat = imp.GetPlatformSettings("DefaultTexturePlatform");
            plat.textureCompression = TextureImporterCompression.Uncompressed;
            plat.format = TextureImporterFormat.RGBA32;
            imp.SetPlatformSettings(plat);

            imp.includeInBuild = true;
            imp.SaveAndReimport();
        }
    }
}
