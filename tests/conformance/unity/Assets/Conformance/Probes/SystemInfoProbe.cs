// SystemInfo's device identifier contract and graphics capabilities, as games and Standard Assets read them
// (PostEffectsBase.CheckSupport: SupportsRenderTextureFormat(Depth), graphicsShaderLevel, supportsComputeShaders).
// Recorded on Unity's Direct3D 11 player, so the values are D3D11's. Only what every D3D11 GPU answers alike is logged;
// what depends on the GPU or its driver (names, memory, sparse textures, ray tracing, anisotropy) is left out.
// Cases:
//   identifier   checks only whether the identifier is non-null and stable across reads.
//   device       the device type, shader level, conventions, size limits and texture support Radical has;
//   rt-formats   per RenderTextureFormat Radical's D3D11 backend draws into: can it be a render texture, and blended;
//   missing      what D3D11 has and Radical's D3D11 backend doesn't do yet (compute, 3D and array textures, MSAA,
//                instancing, shadows and shadow maps, more than one colour target, CopyTexture, integer and 16-bit
//                UNorm targets).
using System;
using UnityEngine;
using UnityEngine.Rendering;

namespace RadicalConformance
{
    [ConformanceProbe("system-info")]
    public class SystemInfoProbe : Probe
    {
        // Render texture formats Radical's D3D11 backend draws into at their precision or better.
        static readonly RenderTextureFormat[] Drawn =
        {
            RenderTextureFormat.ARGB32, RenderTextureFormat.Depth, RenderTextureFormat.ARGBHalf,
            RenderTextureFormat.RGB565, RenderTextureFormat.ARGB4444,
            RenderTextureFormat.ARGB1555, RenderTextureFormat.Default, RenderTextureFormat.ARGB2101010,
            RenderTextureFormat.DefaultHDR, RenderTextureFormat.ARGBFloat, RenderTextureFormat.RGFloat,
            RenderTextureFormat.RGHalf, RenderTextureFormat.RFloat, RenderTextureFormat.RHalf, RenderTextureFormat.R8,
            RenderTextureFormat.BGRA32, RenderTextureFormat.RGB111110Float, RenderTextureFormat.RG16,
        };

        // The rest that D3D11 draws into: shadow maps (Radical has no comparison sampling), integer targets, and 16-bit
        // UNorm ones (Radical draws ARGB64 as half floats, and R16 and RG32 not at all).
        static readonly RenderTextureFormat[] NotDrawn =
        {
            RenderTextureFormat.Shadowmap, RenderTextureFormat.ARGB64, RenderTextureFormat.ARGBInt, RenderTextureFormat.RGInt,
            RenderTextureFormat.RInt, RenderTextureFormat.RG32, RenderTextureFormat.RGBAUShort, RenderTextureFormat.R16,
        };

        static void Cap(string name, string value)
        {
            Conf.Begin("cap");
            Conf.Add(name, value);
            Conf.End();
        }

        static void Cap(string name, bool value) { Cap(name, Conf.B(value)); }
        static void Cap(string name, int value) { Cap(name, value.ToString()); }

        static void Formats(RenderTextureFormat[] formats)
        {
            foreach (RenderTextureFormat f in formats)
            {
                Conf.Begin("rtf");
                Conf.Add("format", f.ToString());
                Conf.Add("supported", Conf.B(SystemInfo.SupportsRenderTextureFormat(f)));
                Conf.Add("blend", Conf.B(SystemInfo.SupportsBlendingOnRenderTextureFormat(f)));
                Conf.End();
            }
        }

        static void Device()
        {
            Cap("graphicsDeviceType", SystemInfo.graphicsDeviceType.ToString());
            Cap("graphicsShaderLevel", SystemInfo.graphicsShaderLevel);
            Cap("graphicsUVStartsAtTop", SystemInfo.graphicsUVStartsAtTop);
            Cap("usesReversedZBuffer", SystemInfo.usesReversedZBuffer);
#pragma warning disable 618  // obsolete: always true since Unity 2019, and Standard Assets still ask
            Cap("supportsImageEffects", SystemInfo.supportsImageEffects);
            Cap("supportsRenderTextures", SystemInfo.supportsRenderTextures);
#pragma warning restore 618
            Cap("npotSupport", SystemInfo.npotSupport.ToString());
            Cap("maxTextureSize", SystemInfo.maxTextureSize);
            Cap("maxCubemapSize", SystemInfo.maxCubemapSize);
            Cap("supportsTextureWrapMirrorOnce", SystemInfo.supportsTextureWrapMirrorOnce);
            Cap("usesLoadStoreActions", SystemInfo.usesLoadStoreActions);
            Cap("hasHiddenSurfaceRemovalOnGPU", SystemInfo.hasHiddenSurfaceRemovalOnGPU);
            Cap("supports32bitsIndexBuffer", SystemInfo.supports32bitsIndexBuffer);
        }

        static void Missing()
        {
            Cap("supportsComputeShaders", SystemInfo.supportsComputeShaders);
            Cap("supportsGeometryShaders", SystemInfo.supportsGeometryShaders);
            Cap("supportsTessellationShaders", SystemInfo.supportsTessellationShaders);
            Cap("supports3DTextures", SystemInfo.supports3DTextures);
            Cap("supports3DRenderTextures", SystemInfo.supports3DRenderTextures);
            Cap("supports2DArrayTextures", SystemInfo.supports2DArrayTextures);
            Cap("supportsCubemapArrayTextures", SystemInfo.supportsCubemapArrayTextures);
            Cap("maxTexture3DSize", SystemInfo.maxTexture3DSize);
            Cap("maxTextureArraySlices", SystemInfo.maxTextureArraySlices);
            Cap("supportsInstancing", SystemInfo.supportsInstancing);
            Cap("supportsShadows", SystemInfo.supportsShadows);
            Cap("supportsRawShadowDepthSampling", SystemInfo.supportsRawShadowDepthSampling);
            Cap("supportsMotionVectors", SystemInfo.supportsMotionVectors);
            Cap("supportedRenderTargetCount", SystemInfo.supportedRenderTargetCount);
            Cap("supportsSeparatedRenderTargetsBlend", SystemInfo.supportsSeparatedRenderTargetsBlend);
            Cap("supportedRandomWriteTargetCount", SystemInfo.supportedRandomWriteTargetCount);
            Cap("copyTextureSupport", ((int)SystemInfo.copyTextureSupport).ToString());
            Cap("supportsMultisampledTextures", SystemInfo.supportsMultisampledTextures);
            Cap("supportsMultisampleAutoResolve", SystemInfo.supportsMultisampleAutoResolve);
            Cap("supportsAsyncGPUReadback", SystemInfo.supportsAsyncGPUReadback);
            Cap("supportsGraphicsFence", SystemInfo.supportsGraphicsFence);
            Cap("supportsAsyncCompute", SystemInfo.supportsAsyncCompute);
            Cap("supportsMultisampledBackBuffer", SystemInfo.supportsMultisampledBackBuffer);
            Formats(NotDrawn);
        }

        protected override void Step()
        {
            if (Frame != 0) return;
            switch (Conf.Case)
            {
                case "identifier":
                    string first = SystemInfo.deviceUniqueIdentifier;
                    Cap("identifierPresent", first != null);
                    Cap("identifierStable", first == SystemInfo.deviceUniqueIdentifier);
                    break;
                case "device": Device(); break;
                case "rt-formats": Formats(Drawn); break;
                case "missing": Missing(); break;
                default: Conf.Line("ERROR unknown case " + Conf.Case); break;
            }
            Finish();
        }
    }
}
