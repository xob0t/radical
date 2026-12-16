Shader "Hidden/Conformance/Anisotropy"
{
    Properties { _MainTex ("Mip colours", 2D) = "white" {} }
    SubShader
    {
        Pass
        {
            ZTest Always ZWrite Off Cull Off
            CGPROGRAM
            #pragma target 4.0
            #pragma vertex vert_img
            #pragma fragment frag
            #include "UnityCG.cginc"
            sampler2D _MainTex;
            float4 frag(v2f_img i) : SV_Target
            {
                return tex2Dgrad(_MainTex, i.uv, float2(0.5 / 256, 0), float2(0, 32.0 / 256));
            }
            ENDCG
        }
    }
}
