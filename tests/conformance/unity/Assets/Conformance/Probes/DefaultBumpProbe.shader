Shader "Hidden/Conformance/DefaultBump"
{
    Properties
    {
        _MainTex ("Source", 2D) = "white" {}
        _BumpMap ("Normal", 2D) = "bump" {}
    }
    SubShader
    {
        Pass
        {
            ZTest Always Cull Off ZWrite Off
            CGPROGRAM
            #pragma vertex vert_img
            #pragma fragment frag
            #include "UnityCG.cginc"

            sampler2D _BumpMap;
            float4 frag(v2f_img i) : SV_Target
            {
                float4 packed = tex2D(_BumpMap, i.uv);
                return i.uv.x < 0.5 ? packed : float4(UnpackNormal(packed) * 0.5 + 0.5, 1);
            }
            ENDCG
        }
    }
}
