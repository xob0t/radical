using System;
using System.IO;
using UnityEditor;
using UnityEngine;
using static RadicalConformance.ConformanceBuild;

namespace RadicalConformance
{
    static class ParticleSpriteAlignSetup
    {
        static Sprite MakePngSprite(string fileName, int w, int h, int rx, int ry, int rw, int rh,
            SpriteMeshType meshType, Vector2 pivot)
        {
            var tex = new Texture2D(w, h, TextureFormat.RGBA32, false);
            var pixels = new Color32[w * h];
            for (int y = ry; y < ry + rh; y++)
                for (int x = rx; x < rx + rw; x++)
                    pixels[y * w + x] = new Color32(255, 255, 255, 255);
            tex.SetPixels32(pixels);
            tex.Apply(false, false);

            string assetPath = Gen + "/" + fileName;
            string fullPath = Path.Combine(Directory.GetCurrentDirectory(), assetPath);
            File.WriteAllBytes(fullPath, tex.EncodeToPNG());
            UnityEngine.Object.DestroyImmediate(tex);
            AssetDatabase.ImportAsset(assetPath, ImportAssetOptions.ForceUpdate);

            var imp = (TextureImporter)AssetImporter.GetAtPath(assetPath);
            imp.textureType = TextureImporterType.Sprite;
            imp.spriteImportMode = SpriteImportMode.Single;
            imp.spritePixelsPerUnit = 100f;
            imp.mipmapEnabled = false;
            imp.alphaIsTransparency = true;
            imp.npotScale = TextureImporterNPOTScale.None;
            imp.textureCompression = TextureImporterCompression.Uncompressed;
            var tis = new TextureImporterSettings();
            imp.ReadTextureSettings(tis);
            tis.spriteMeshType = meshType;
            tis.spriteExtrude = 0;
            tis.spriteAlignment = (int)SpriteAlignment.Custom;
            tis.spritePivot = pivot;
            imp.SetTextureSettings(tis);
            imp.SaveAndReimport();

            var sp = AssetDatabase.LoadAssetAtPath<Sprite>(assetPath);
            if (sp == null) throw new Exception("failed to load sprite " + assetPath);
            return sp;
        }

        static void MakeMultiSprites(string fileName, out Sprite spFull, out Sprite spCrop)
        {
            int W = 320, H = 64;
            var tex = new Texture2D(W, H, TextureFormat.RGBA32, false);
            var px = new Color32[W * H];
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 160; x++) px[y * W + x] = new Color32(255, 255, 255, 255);
            for (int y = 12; y < 28; y++)
                for (int x = 180; x < 212; x++) px[y * W + x] = new Color32(255, 255, 255, 255);
            tex.SetPixels32(px);
            tex.Apply(false, false);

            string assetPath = Gen + "/" + fileName;
            string fullPath = Path.Combine(Directory.GetCurrentDirectory(), assetPath);
            File.WriteAllBytes(fullPath, tex.EncodeToPNG());
            UnityEngine.Object.DestroyImmediate(tex);
            AssetDatabase.ImportAsset(assetPath, ImportAssetOptions.ForceUpdate);

            var imp = (TextureImporter)AssetImporter.GetAtPath(assetPath);
            imp.textureType = TextureImporterType.Sprite;
            imp.spriteImportMode = SpriteImportMode.Multiple;
            imp.spritePixelsPerUnit = 100f;
            imp.mipmapEnabled = false;
            imp.alphaIsTransparency = true;
            imp.npotScale = TextureImporterNPOTScale.None;
            imp.textureCompression = TextureImporterCompression.Uncompressed;
            imp.spritesheet = new[]
            {
                new SpriteMetaData
                {
                    name = "Full",
                    rect = new Rect(0, 0, 160, 64),
                    alignment = (int)SpriteAlignment.Center,
                    pivot = new Vector2(0.5f, 0.5f),
                },
                new SpriteMetaData
                {
                    name = "Cropped",
                    rect = new Rect(160, 0, 160, 64),
                    alignment = (int)SpriteAlignment.Center,
                    pivot = new Vector2(0.5f, 0.5f),
                },
            };
            var tis = new TextureImporterSettings();
            imp.ReadTextureSettings(tis);
            tis.spriteMeshType = SpriteMeshType.Tight;
            tis.spriteExtrude = 0;
            imp.SetTextureSettings(tis);
            imp.SaveAndReimport();

            spFull = null;
            spCrop = null;
            foreach (UnityEngine.Object o in AssetDatabase.LoadAllAssetsAtPath(assetPath))
            {
                if (o is Sprite sp)
                {
                    if (sp.name == "Full") spFull = sp;
                    else if (sp.name == "Cropped") spCrop = sp;
                }
            }
            if (spFull == null || spCrop == null) throw new Exception("failed to load multi sprites from " + assetPath);
        }

        static ParticleSystem MakeBasePs(Transform parent, string name, Material mat, out ParticleSystemRenderer r)
        {
            GameObject go = Child(parent, name);
            var ps = go.AddComponent<ParticleSystem>();
            var main = ps.main;
            main.playOnAwake = false;
            main.startSpeed = 0f;
            main.startLifetime = 10f;
            main.startSize = 2f;
            main.simulationSpace = ParticleSystemSimulationSpace.World;
            var emission = ps.emission;
            emission.rateOverTime = 0f;
            var shape = ps.shape;
            shape.enabled = false;
            r = go.GetComponent<ParticleSystemRenderer>();
            r.renderMode = ParticleSystemRenderMode.Billboard;
            r.alignment = ParticleSystemRenderSpace.View;
            r.maxParticleSize = 10f;
            r.material = mat;
            return ps;
        }

        static void ConfigureSpriteSheet(ParticleSystem ps, float startFrame, params Sprite[] sprites)
        {
            var ts = ps.textureSheetAnimation;
            ts.enabled = true;
            ts.mode = ParticleSystemAnimationMode.Sprites;
            for (int i = 0; i < sprites.Length; i++) ts.AddSprite(sprites[i]);
            ts.frameOverTime = new ParticleSystem.MinMaxCurve(0f);
            ts.startFrame = new ParticleSystem.MinMaxCurve(startFrame);
        }

        [ProbeSetup]
        static void Setup(ParticleSpriteAlignProbe probe)
        {
            Transform root = probe.transform;
            var mat = new Material(Shader.Find("Sprites/Default"));
            Save(mat, "ParticleAlignSprite.mat");

            Sprite spUntrimmed = MakePngSprite("ParticleUntrimmed.png", 64, 32, 0, 0, 64, 32,
                SpriteMeshType.FullRect, new Vector2(0.5f, 0.5f));
            Sprite spUntrimmedTall = MakePngSprite("ParticleUntrimmedTall.png", 32, 64, 0, 0, 32, 64,
                SpriteMeshType.FullRect, new Vector2(0.5f, 0.5f));
            Sprite spCroppedCenter = MakePngSprite("ParticleCroppedCenter.png", 160, 64, 20, 12, 32, 16,
                SpriteMeshType.Tight, new Vector2(0.5f, 0.5f));
            Sprite spCroppedPivot = MakePngSprite("ParticleCroppedPivot.png", 160, 64, 20, 12, 32, 16,
                SpriteMeshType.Tight, new Vector2(0.25f, 0.75f));
            Sprite spMultiFull, spMultiCrop;
            MakeMultiSprites("ParticleMultiSheet.png", out spMultiFull, out spMultiCrop);

            ParticleSystemRenderer r;
            probe.untrimmedPs = MakeBasePs(root, "UntrimmedPS", mat, out r);
            ConfigureSpriteSheet(probe.untrimmedPs, 0f, spUntrimmed);

            probe.untrimmedTallPs = MakeBasePs(root, "UntrimmedTallPS", mat, out r);
            ConfigureSpriteSheet(probe.untrimmedTallPs, 0f, spUntrimmedTall);

            probe.croppedCenterPs = MakeBasePs(root, "CroppedCenterPS", mat, out r);
            ConfigureSpriteSheet(probe.croppedCenterPs, 0f, spCroppedCenter);

            probe.croppedPivotPs = MakeBasePs(root, "CroppedPivotPS", mat, out r);
            ConfigureSpriteSheet(probe.croppedPivotPs, 0f, spCroppedPivot);

            probe.croppedRendererPivotPs = MakeBasePs(root, "CroppedRendererPivotPS", mat, out r);
            ConfigureSpriteSheet(probe.croppedRendererPivotPs, 0f, spCroppedCenter);
            r.pivot = new Vector3(0.5f, -0.25f, 0f);

            probe.multiFullCropF0Ps = MakeBasePs(root, "MultiFullCropF0PS", mat, out r);
            ConfigureSpriteSheet(probe.multiFullCropF0Ps, 0f, spMultiFull, spMultiCrop);

            probe.multiFullCropF1Ps = MakeBasePs(root, "MultiFullCropF1PS", mat, out r);
            ConfigureSpriteSheet(probe.multiFullCropF1Ps, 0.5f, spMultiFull, spMultiCrop);

            probe.multiCropFullF1Ps = MakeBasePs(root, "MultiCropFullF1PS", mat, out r);
            ConfigureSpriteSheet(probe.multiCropFullF1Ps, 0.5f, spMultiCrop, spMultiFull);

            var asymMesh = new Mesh();
            asymMesh.vertices = new[]
            {
                new Vector3(0.5f, 0f, 0f),
                new Vector3(0f, 0.5f, 0f),
                new Vector3(0f, 0f, 0.5f),
            };
            asymMesh.uv = new[] { Vector2.zero, Vector2.up, Vector2.right };
            asymMesh.triangles = new[] { 0, 1, 2 };
            Save(asymMesh, "ParticleAsym.asset");

            probe.velocityNoRotPs = MakeBasePs(root, "VelocityNoRotPS", mat, out r);
            {
                var main = probe.velocityNoRotPs.main;
                main.startSize3D = true;
                main.startSizeX = 2f;
                main.startSizeY = 1f;
                main.startSizeZ = 1f;
                r.alignment = ParticleSystemRenderSpace.Velocity;
            }

            probe.velocityRotPs = MakeBasePs(root, "VelocityRotPS", mat, out r);
            {
                var main = probe.velocityRotPs.main;
                main.startSize3D = true;
                main.startSizeX = 2f;
                main.startSizeY = 1f;
                main.startSizeZ = 1f;
                main.startRotation3D = true;
                main.startRotationX = Mathf.PI * 0.5f;
                main.startRotationY = Mathf.PI * 0.5f;
                main.startRotationZ = 0f;
                r.alignment = ParticleSystemRenderSpace.Velocity;
            }

            probe.velocityMeshPs = MakeBasePs(root, "VelocityMeshPS", mat, out r);
            {
                var main = probe.velocityMeshPs.main;
                main.startSize3D = true;
                main.startSizeX = 2f;
                main.startSizeY = 1f;
                main.startSizeZ = 0.5f;
                main.startRotation3D = true;
                main.startRotationX = Mathf.PI * 0.5f;
                main.startRotationY = Mathf.PI * 0.5f;
                main.startRotationZ = 0f;
                r.renderMode = ParticleSystemRenderMode.Mesh;
                r.alignment = ParticleSystemRenderSpace.Velocity;
                r.mesh = asymMesh;
            }

            void SetRot3D(ParticleSystem ps)
            {
                var main = ps.main;
                main.startSize3D = true;
                main.startSizeX = 2f;
                main.startSizeY = 1f;
                main.startSizeZ = 0.5f;
                main.startRotation3D = true;
                main.startRotationX = 30f * Mathf.Deg2Rad;
                main.startRotationY = 45f * Mathf.Deg2Rad;
                main.startRotationZ = 60f * Mathf.Deg2Rad;
            }

            probe.rot3DWorldPs = MakeBasePs(root, "Rot3DWorldPS", mat, out r);
            SetRot3D(probe.rot3DWorldPs);
            r.alignment = ParticleSystemRenderSpace.World;

            probe.rot3DLocalPs = MakeBasePs(root, "Rot3DLocalPS", mat, out r);
            probe.rot3DLocalPs.transform.localEulerAngles = new Vector3(0f, 0f, 90f);
            SetRot3D(probe.rot3DLocalPs);
            r.alignment = ParticleSystemRenderSpace.Local;

            probe.rot3DViewPs = MakeBasePs(root, "Rot3DViewPS", mat, out r);
            SetRot3D(probe.rot3DViewPs);
            r.alignment = ParticleSystemRenderSpace.View;

            probe.rot3DMeshPs = MakeBasePs(root, "Rot3DMeshPS", mat, out r);
            SetRot3D(probe.rot3DMeshPs);
            r.renderMode = ParticleSystemRenderMode.Mesh;
            r.alignment = ParticleSystemRenderSpace.World;
            r.mesh = asymMesh;

            probe.rot3DMeshViewPs = MakeBasePs(root, "Rot3DMeshViewPS", mat, out r);
            SetRot3D(probe.rot3DMeshViewPs);
            r.renderMode = ParticleSystemRenderMode.Mesh;
            r.alignment = ParticleSystemRenderSpace.View;
            r.mesh = asymMesh;

            probe.rotOverLifetime3DPs = MakeBasePs(root, "RotOverLifetime3DPS", mat, out r);
            {
                var main = probe.rotOverLifetime3DPs.main;
                main.startSize3D = true;
                main.startSizeX = 2f;
                main.startSizeY = 1f;
                main.startSizeZ = 1f;
                main.startRotation3D = true;
                main.startRotationX = 0f;
                main.startRotationY = 0f;
                main.startRotationZ = 0f;
                var rol = probe.rotOverLifetime3DPs.rotationOverLifetime;
                rol.enabled = true;
                rol.separateAxes = true;
                rol.x = 1f;
                rol.y = 2f;
                rol.z = 3f;
                r.alignment = ParticleSystemRenderSpace.World;
            }
        }
    }
}
