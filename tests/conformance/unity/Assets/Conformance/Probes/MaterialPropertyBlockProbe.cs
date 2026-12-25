// Material and MaterialPropertyBlock conformity probe: shader defaults, Has*, Get/Set across
// Float/Int/Integer/Color/Vector/Matrix/Texture/Offset/Scale, _ST sync, keywords, renderQueue,
// CopyPropertiesFromMaterial, MaterialPropertyBlock defaults/Clear/isEmpty, and Renderer
// SetPropertyBlock/GetPropertyBlock/HasPropertyBlock (global & per-material-index).
using System;
using UnityEngine;

namespace RadicalConformance
{
    [ConformanceProbe("material-property-block")]
    public class MaterialPropertyBlockProbe : Probe
    {
        public Shader shaderA;
        public Shader shaderB;

        static string C(Color c)
        {
            return Conf.F(c.r) + "," + Conf.F(c.g) + "," + Conf.F(c.b) + "," + Conf.F(c.a);
        }

        static string V4(Vector4 v)
        {
            return Conf.F(v.x) + "," + Conf.F(v.y) + "," + Conf.F(v.z) + "," + Conf.F(v.w);
        }

        static string M4(Matrix4x4 m)
        {
            return Conf.F(m.m00) + "," + Conf.F(m.m11) + "," + Conf.F(m.m22) + "," + Conf.F(m.m33)
                + "," + Conf.F(m.m03) + "," + Conf.F(m.m12) + "," + Conf.F(m.m30);
        }

        static string Kws(string[] kws)
        {
            if (kws == null) return "null";
            var sorted = (string[])kws.Clone();
            Array.Sort(sorted, StringComparer.Ordinal);
            return "len=" + sorted.Length + "[" + string.Join(",", sorted) + "]";
        }

        static string TexName(Texture t)
        {
            return t == null ? "null" : t.name;
        }

        protected override void Step()
        {
            if (Frame != 0) return;

            var tex1 = new Texture2D(2, 2, TextureFormat.RGBA32, false) { name = "TexOne" };
            var tex2 = new Texture2D(2, 2, TextureFormat.RGBA32, false) { name = "TexTwo" };

            // 1. Material defaults & Has* queries on shaderA.
            var m = new Material(shaderA);
            Conf.Begin("mat-defaults");
            Conf.Add("q", m.renderQueue);
            Conf.Add("rawQ", m.rawRenderQueue);
            Conf.Add("passCount", m.passCount);
            Conf.Add("f", Conf.F(m.GetFloat("_FloatProp")));
            Conf.Add("r", Conf.F(m.GetFloat("_RangeProp")));
            Conf.Add("i", m.GetInt("_IntProp"));
            Conf.Add("ii", m.GetInteger("_IntegerProp"));
            Conf.Add("c", C(m.GetColor("_Color")));
            Conf.Add("colProp", C(m.color));
            Conf.Add("v", V4(m.GetVector("_VecProp")));
            Conf.Add("mainTex", TexName(m.mainTexture));
            Conf.Add("getTex", TexName(m.GetTexture("_MainTex")));
            Conf.Add("st", V4(m.GetVector("_MainTex_ST")));
            Conf.Add("off", Conf.V(m.GetTextureOffset("_MainTex")));
            Conf.Add("scl", Conf.V(m.GetTextureScale("_MainTex")));
            Conf.End();

            // 2. Material Has* flags for declared and missing properties (avoiding Material.Get* on missing
            //    properties, which emits Unity Debug.LogError even with Shader.PropertyToID).
            int idMiss = Shader.PropertyToID("_Missing");
            int idMissMat = Shader.PropertyToID("_MissingMat");
            Conf.Begin("mat-missing");
            Conf.Add("hasDeclF", Conf.B(m.HasProperty("_FloatProp")));
            Conf.Add("hasFloatDecl", Conf.B(m.HasFloat("_FloatProp")));
            Conf.Add("hasIntDecl", Conf.B(m.HasInt("_IntProp")));
            Conf.Add("hasIntegerDecl", Conf.B(m.HasInteger("_IntegerProp")));
            Conf.Add("hasColorDecl", Conf.B(m.HasColor("_Color")));
            Conf.Add("hasVecDecl", Conf.B(m.HasVector("_VecProp")));
            Conf.Add("hasTexDecl", Conf.B(m.HasTexture("_MainTex")));
            Conf.Add("hasST", Conf.B(m.HasProperty("_MainTex_ST")));
            Conf.Add("hasMiss", Conf.B(m.HasProperty(idMiss)));
            Conf.Add("hasMissF", Conf.B(m.HasFloat(idMiss)));
            Conf.Add("hasMissI", Conf.B(m.HasInt(idMiss)));
            Conf.Add("hasMissII", Conf.B(m.HasInteger(idMiss)));
            Conf.Add("hasMissC", Conf.B(m.HasColor(idMiss)));
            Conf.Add("hasMissV", Conf.B(m.HasVector(idMiss)));
            Conf.Add("hasMissT", Conf.B(m.HasTexture(idMiss)));
            Conf.Add("hasMatMiss", Conf.B(m.HasMatrix(idMissMat)));
            Conf.End();

            // 3. Material Get/Set all types (declared & undeclared/custom) + large exact Integer.
            var testMat4 = new Matrix4x4();
            testMat4.m00 = 2f; testMat4.m11 = 3f; testMat4.m22 = 4f; testMat4.m33 = 5f;
            testMat4.m03 = 10f; testMat4.m12 = -7.5f; testMat4.m30 = 0.25f;

            int idCustFloat = Shader.PropertyToID("_CustomFloat");
            int idCustTex = Shader.PropertyToID("_CustomTex");
            int idCustMat = Shader.PropertyToID("_CustomMat");
            int idNegInt = Shader.PropertyToID("_NegInteger");

            m.SetFloat("_FloatProp", 4.75f);
            m.SetInt("_IntProp", 19);
            m.SetInteger("_IntegerProp", 16777217); // 2^24 + 1: tests exact int32 vs float32 precision
            m.SetInteger(idNegInt, -123456789);
            m.SetColor("_Color", new Color(0.5f, 0.25f, 0.125f, 0.75f));
            m.SetVector("_VecProp", new Vector4(-1f, 2.5f, 3.25f, -4.5f));
            m.SetMatrix(idCustMat, testMat4);
            m.SetFloat(idCustFloat, 12.5f);
            m.SetTexture("_MainTex", tex1);
            m.SetTexture("_SecondTex", tex2);
            m.SetTexture(idCustTex, tex2);

            Conf.Begin("mat-set-get");
            Conf.Add("f", Conf.F(m.GetFloat("_FloatProp")));
            Conf.Add("i", m.GetInt("_IntProp"));
            Conf.Add("ii", m.GetInteger("_IntegerProp"));
            Conf.Add("negII", m.GetInteger(idNegInt));
            Conf.Add("c", C(m.GetColor("_Color")));
            Conf.Add("colProp", C(m.color));
            Conf.Add("v", V4(m.GetVector("_VecProp")));
            Conf.Add("mat", M4(m.GetMatrix(idCustMat)));
            Conf.Add("custF", Conf.F(m.GetFloat(idCustFloat)));
            Conf.Add("mainTex", TexName(m.mainTexture));
            Conf.Add("secTex", TexName(m.GetTexture("_SecondTex")));
            Conf.Add("hasCustProp", Conf.B(m.HasProperty(idCustFloat)));
            Conf.Add("hasCustFloat", Conf.B(m.HasFloat(idCustFloat)));
            Conf.Add("hasCustMat", Conf.B(m.HasMatrix(idCustMat)));
            Conf.Add("hasCustTex", Conf.B(m.HasTexture(idCustTex)));
            Conf.Add("hasNegInt", Conf.B(m.HasInteger(idNegInt)));
            Conf.End();

            // 4. Material.color / mainTexture via [MainColor] and [MainTexture] on shaderB.
            var mb = new Material(shaderB);
            Conf.Begin("mat-main-attrs");
            Conf.Add("initC", C(mb.color));
            Conf.Add("initBase", C(mb.GetColor("_BaseColor")));
            mb.color = new Color(0.8f, 0.6f, 0.4f, 0.2f);
            mb.mainTexture = tex2;
            mb.mainTextureScale = new Vector2(2f, 3f);
            mb.mainTextureOffset = new Vector2(0.5f, -0.25f);
            Conf.Add("afterC", C(mb.color));
            Conf.Add("afterBase", C(mb.GetColor("_BaseColor")));
            Conf.Add("afterMainT", TexName(mb.mainTexture));
            Conf.Add("afterBaseMap", TexName(mb.GetTexture("_BaseMap")));
            Conf.Add("afterScl", Conf.V(mb.mainTextureScale));
            Conf.Add("afterOff", Conf.V(mb.mainTextureOffset));
            Conf.Add("baseMapST", V4(mb.GetVector("_BaseMap_ST")));
            Conf.End();

            // 5. _ST interaction: SetTextureScale/Offset <-> SetVector("_MainTex_ST", ...).
            m.SetTextureScale("_MainTex", new Vector2(2f, 4f));
            m.SetTextureOffset("_MainTex", new Vector2(0.25f, 0.75f));
            Conf.Begin("mat-st-sync");
            Conf.Add("scl1", Conf.V(m.GetTextureScale("_MainTex")));
            Conf.Add("off1", Conf.V(m.GetTextureOffset("_MainTex")));
            Conf.Add("vec1", V4(m.GetVector("_MainTex_ST")));
            m.SetVector("_MainTex_ST", new Vector4(3f, 5f, -0.5f, 1.5f));
            Conf.Add("scl2", Conf.V(m.GetTextureScale("_MainTex")));
            Conf.Add("off2", Conf.V(m.GetTextureOffset("_MainTex")));
            Conf.Add("vec2", V4(m.GetVector("_MainTex_ST")));
            // Also check mainTextureOffset/Scale shorthand on shaderA.
            Conf.Add("mainScl", Conf.V(m.mainTextureScale));
            Conf.Add("mainOff", Conf.V(m.mainTextureOffset));
            // Undeclared texture ST interaction.
            m.SetTextureScale("_CustomTex", new Vector2(6f, 7f));
            m.SetTextureOffset("_CustomTex", new Vector2(0.125f, 0.375f));
            Conf.Add("custSTVec", V4(m.GetVector("_CustomTex_ST")));
            m.SetVector("_CustomTex_ST", new Vector4(8f, 9f, 0.5f, 0.25f));
            Conf.Add("custScl", Conf.V(m.GetTextureScale("_CustomTex")));
            Conf.Add("custOff", Conf.V(m.GetTextureOffset("_CustomTex")));
            Conf.End();

            // 6. Keywords: EnableKeyword / DisableKeyword / IsKeywordEnabled / shaderKeywords.
            Conf.Begin("mat-keywords");
            Conf.Add("init", Kws(m.shaderKeywords));
            m.EnableKeyword("KW_DECL");
            m.EnableKeyword("KW_ALPHA");
            m.EnableKeyword("KW_BETA");
            m.EnableKeyword("KW_ALPHA"); // duplicate
            Conf.Add("enDecl", Conf.B(m.IsKeywordEnabled("KW_DECL")));
            Conf.Add("enA", Conf.B(m.IsKeywordEnabled("KW_ALPHA")));
            Conf.Add("enB", Conf.B(m.IsKeywordEnabled("KW_BETA")));
            Conf.Add("enC", Conf.B(m.IsKeywordEnabled("KW_GAMMA")));
            Conf.Add("afterEn", Kws(m.shaderKeywords));
            m.DisableKeyword("KW_DECL");
            m.DisableKeyword("KW_ALPHA");
            Conf.Add("enDecl2", Conf.B(m.IsKeywordEnabled("KW_DECL")));
            Conf.Add("enA2", Conf.B(m.IsKeywordEnabled("KW_ALPHA")));
            Conf.Add("afterDis", Kws(m.shaderKeywords));
            m.shaderKeywords = new[] { "KW_ONE", "KW_TWO", "KW_ONE", "KW_DECL" };
            Conf.Add("afterSet", Kws(m.shaderKeywords));
            Conf.Add("enOne", Conf.B(m.IsKeywordEnabled("KW_ONE")));
            Conf.Add("enDecl3", Conf.B(m.IsKeywordEnabled("KW_DECL")));
            Conf.Add("enB2", Conf.B(m.IsKeywordEnabled("KW_BETA")));
            Conf.End();

            // 7. renderQueue and rawRenderQueue + Material(Material) clone.
            Conf.Begin("mat-queue");
            Conf.Add("initQ", m.renderQueue);
            Conf.Add("initRaw", m.rawRenderQueue);
            m.renderQueue = 2500;
            Conf.Add("setQ", m.renderQueue);
            Conf.Add("setRaw", m.rawRenderQueue);
            var cloned = new Material(m);
            Conf.Add("cloneQ", cloned.renderQueue);
            Conf.Add("cloneRaw", cloned.rawRenderQueue);
            Conf.Add("cloneF", Conf.F(cloned.GetFloat("_FloatProp")));
            Conf.Add("cloneII", cloned.GetInteger("_IntegerProp"));
            Conf.Add("cloneKws", Kws(cloned.shaderKeywords));
            m.renderQueue = -1;
            Conf.Add("resetQ", m.renderQueue);
            Conf.Add("resetRaw", m.rawRenderQueue);
            m.renderQueue = 6000;
            Conf.Add("hiQ", m.renderQueue);
            Conf.Add("hiRaw", m.rawRenderQueue);
            m.renderQueue = -5;
            Conf.Add("negQ", m.renderQueue);
            Conf.Add("negRaw", m.rawRenderQueue);
            Conf.End();

            // 8. CopyPropertiesFromMaterial (same shader and different shader).
            int idDstOnly = Shader.PropertyToID("_DstOnly");
            int idAltOnly = Shader.PropertyToID("_AltOnly");
            var dstSame = new Material(shaderA);
            dstSame.SetFloat(idDstOnly, 77f);
            dstSame.renderQueue = 2800;
            dstSame.EnableKeyword("KW_DST_ONLY");
            dstSame.CopyPropertiesFromMaterial(cloned);

            var dstDiff = new Material(shaderB);
            dstDiff.SetFloat(idAltOnly, 55f);
            dstDiff.renderQueue = 3100;
            dstDiff.CopyPropertiesFromMaterial(cloned);

            Conf.Begin("mat-copy-props");
            Conf.Add("sameF", Conf.F(dstSame.GetFloat("_FloatProp")));
            Conf.Add("sameII", dstSame.GetInteger("_IntegerProp"));
            Conf.Add("sameHasCustF", Conf.B(dstSame.HasFloat(idCustFloat)));
            Conf.Add("sameHasDstOnly", Conf.B(dstSame.HasFloat(idDstOnly)));
            Conf.Add("sameQ", dstSame.renderQueue);
            Conf.Add("sameRawQ", dstSame.rawRenderQueue);
            Conf.Add("sameKws", Kws(dstSame.shaderKeywords));
            Conf.Add("diffF", Conf.F(dstDiff.GetFloat("_FloatProp")));
            Conf.Add("diffHasAltOnly", Conf.B(dstDiff.HasFloat(idAltOnly)));
            Conf.Add("diffHasCustF", Conf.B(dstDiff.HasFloat(idCustFloat)));
            Conf.Add("diffQ", dstDiff.renderQueue);
            Conf.Add("diffKws", Kws(dstDiff.shaderKeywords));
            Conf.End();

            // 9. MaterialPropertyBlock standalone: isEmpty, Clear, defaults, Get/Set, Has*.
            var mpb = new MaterialPropertyBlock();
            Conf.Begin("mpb-empty");
            Conf.Add("empty", Conf.B(mpb.isEmpty));
            Conf.Add("hasMiss", Conf.B(mpb.HasProperty("_F")));
            Conf.Add("missF", Conf.F(mpb.GetFloat("_F")));
            Conf.Add("missI", mpb.GetInt("_I"));
            Conf.Add("missII", mpb.GetInteger("_II"));
            Conf.Add("missC", C(mpb.GetColor("_C")));
            Conf.Add("missV", V4(mpb.GetVector("_V")));
            Conf.Add("missM", M4(mpb.GetMatrix("_M")));
            Conf.Add("missT", TexName(mpb.GetTexture("_T")));
            Conf.End();

            mpb.SetFloat("_F", 2.5f);
            mpb.SetInt("_I", 17);
            mpb.SetInteger("_II", 16777219);
            mpb.SetColor("_C", new Color(0.25f, 0.5f, 0.75f, 1f));
            mpb.SetVector("_V", new Vector4(4f, 5f, 6f, 7f));
            mpb.SetMatrix("_M", testMat4);
            mpb.SetTexture("_T", tex1);

            Conf.Begin("mpb-values");
            Conf.Add("empty", Conf.B(mpb.isEmpty));
            Conf.Add("f", Conf.F(mpb.GetFloat("_F")));
            Conf.Add("i", mpb.GetInt("_I"));
            Conf.Add("ii", mpb.GetInteger("_II"));
            Conf.Add("c", C(mpb.GetColor("_C")));
            Conf.Add("v", V4(mpb.GetVector("_V")));
            Conf.Add("m", M4(mpb.GetMatrix("_M")));
            Conf.Add("t", TexName(mpb.GetTexture("_T")));
            // Cross-type Has* queries on MPB.
            Conf.Add("hF_prop", Conf.B(mpb.HasProperty("_F")));
            Conf.Add("hF_flt", Conf.B(mpb.HasFloat("_F")));
            Conf.Add("hF_int", Conf.B(mpb.HasInt("_F")));
            Conf.Add("hF_integer", Conf.B(mpb.HasInteger("_F")));
            Conf.Add("hII_flt", Conf.B(mpb.HasFloat("_II")));
            Conf.Add("hII_int", Conf.B(mpb.HasInt("_II")));
            Conf.Add("hII_integer", Conf.B(mpb.HasInteger("_II")));
            Conf.Add("hC_col", Conf.B(mpb.HasColor("_C")));
            Conf.Add("hC_vec", Conf.B(mpb.HasVector("_C")));
            Conf.Add("hV_col", Conf.B(mpb.HasColor("_V")));
            Conf.Add("hV_vec", Conf.B(mpb.HasVector("_V")));
            Conf.Add("hM_mat", Conf.B(mpb.HasMatrix("_M")));
            Conf.Add("hT_tex", Conf.B(mpb.HasTexture("_T")));
            Conf.End();

            mpb.Clear();
            Conf.Begin("mpb-cleared");
            Conf.Add("empty", Conf.B(mpb.isEmpty));
            Conf.Add("hasF", Conf.B(mpb.HasProperty("_F")));
            Conf.Add("f", Conf.F(mpb.GetFloat("_F")));
            Conf.End();

            // 10. Renderer.SetPropertyBlock / GetPropertyBlock / HasPropertyBlock (global & per-material-index).
            var go = new GameObject("MpbMR");
            var mr = go.AddComponent<MeshRenderer>();
            mr.sharedMaterials = new[] { m, mb };
            var read = new MaterialPropertyBlock();

            Conf.Begin("renderer-mpb-global");
            Conf.Add("initHas", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("initEmpty", Conf.B(read.isEmpty));

            var gBlock = new MaterialPropertyBlock();
            gBlock.SetFloat("_Val", 11f);
            mr.SetPropertyBlock(gBlock);
            Conf.Add("afterSetHas", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("readVal", Conf.F(read.GetFloat("_Val")));

            // Setting an empty block vs null.
            var emptyBlock = new MaterialPropertyBlock();
            mr.SetPropertyBlock(emptyBlock);
            Conf.Add("afterEmptyHas", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("afterEmptyIsEmpty", Conf.B(read.isEmpty));

            mr.SetPropertyBlock(gBlock);
            mr.SetPropertyBlock(null);
            Conf.Add("afterNullHas", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("afterNullIsEmpty", Conf.B(read.isEmpty));
            Conf.End();

            // Per-material-index overloads.
            var b0 = new MaterialPropertyBlock();
            b0.SetFloat("_Val", 101f);
            var b1 = new MaterialPropertyBlock();
            b1.SetFloat("_Val", 202f);

            mr.SetPropertyBlock(b0, 0);
            mr.SetPropertyBlock(b1, 1);

            Conf.Begin("renderer-mpb-indexed");
            Conf.Add("hasAfterIdx", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read, 0);
            Conf.Add("idx0", Conf.F(read.GetFloat("_Val")));
            mr.GetPropertyBlock(read, 1);
            Conf.Add("idx1", Conf.F(read.GetFloat("_Val")));
            mr.GetPropertyBlock(read);
            Conf.Add("globalEmpty", Conf.B(read.isEmpty));
            Conf.Add("globalVal", Conf.F(read.GetFloat("_Val")));

            // Clear index 0 with null; index 1 must stay intact.
            mr.SetPropertyBlock(null, 0);
            Conf.Add("hasAfterClear0", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read, 0);
            Conf.Add("idx0Cleared", Conf.B(read.isEmpty));
            mr.GetPropertyBlock(read, 1);
            Conf.Add("idx1Kept", Conf.F(read.GetFloat("_Val")));

            // Clear index 1 with null; now no block remains.
            mr.SetPropertyBlock(null, 1);
            Conf.Add("hasAfterClearBoth", Conf.B(mr.HasPropertyBlock()));
            Conf.End();

            // Interaction between global block and per-material-index blocks (empty index block & null clears).
            mr.SetPropertyBlock(gBlock);
            mr.SetPropertyBlock(emptyBlock, 0);
            Conf.Begin("renderer-mpb-precedence");
            mr.GetPropertyBlock(read, 0);
            Conf.Add("idx0Empty", Conf.B(read.isEmpty));
            Conf.Add("idx0Val", Conf.F(read.GetFloat("_Val")));
            mr.GetPropertyBlock(read);
            Conf.Add("globVal", Conf.F(read.GetFloat("_Val")));

            // Set non-empty per-index blocks alongside global, then clear global with null.
            mr.SetPropertyBlock(b0, 0);
            mr.SetPropertyBlock(b1, 1);
            mr.SetPropertyBlock(null);
            Conf.Add("hasAfterNullGlob", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("globEmptyAfterNull", Conf.B(read.isEmpty));
            mr.GetPropertyBlock(read, 0);
            Conf.Add("idx0AfterNullGlob", Conf.F(read.GetFloat("_Val")));
            Conf.Add("idx0EmptyAfterNullGlob", Conf.B(read.isEmpty));
            mr.GetPropertyBlock(read, 1);
            Conf.Add("idx1AfterNullGlob", Conf.F(read.GetFloat("_Val")));

            // Re-set global + index 0, then clear index 0 with null: global must stay intact.
            mr.SetPropertyBlock(gBlock);
            mr.SetPropertyBlock(b0, 0);
            mr.SetPropertyBlock(null, 0);
            Conf.Add("hasAfterNullIdx0", Conf.B(mr.HasPropertyBlock()));
            mr.GetPropertyBlock(read);
            Conf.Add("globAfterNullIdx0", Conf.F(read.GetFloat("_Val")));
            mr.GetPropertyBlock(read, 0);
            Conf.Add("idx0AfterNullIdx0Empty", Conf.B(read.isEmpty));
            Conf.End();

            Destroy(go);
            Destroy(m);
            Destroy(mb);
            Destroy(cloned);
            Destroy(dstSame);
            Destroy(dstDiff);
            Destroy(tex1);
            Destroy(tex2);
            Finish();
        }
    }
}
