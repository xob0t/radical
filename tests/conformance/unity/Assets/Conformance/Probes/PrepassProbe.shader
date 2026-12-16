Shader "Hidden/Conformance/Prepass"
{
    SubShader
    {
        Tags { "RenderType"="Opaque" }
        CGINCLUDE
        #include "UnityCG.cginc"
        float4 vert(float4 position : POSITION) : SV_POSITION { return UnityObjectToClipPos(position); }
        ENDCG

        Pass
        {
            Tags { "LightMode"="PrePassBase" }
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            float4 frag() : SV_Target { return float4(0.65, 0.5, 0.1, 0.25); }
            ENDCG
        }
        Pass
        {
            Tags { "LightMode"="PrePassFinal" }
            ZWrite Off
            ZTest Equal
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            sampler2D _LightBuffer;
            float4 frag() : SV_Target
            {
                float4 light = tex2D(_LightBuffer, 0.5);
                return float4(light.r, light.a, 1, 1);
            }
            ENDCG
        }
    }
}
