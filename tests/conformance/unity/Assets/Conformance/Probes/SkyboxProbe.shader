Shader "Hidden/Conformance/Skybox"
{
    SubShader
    {
        Tags { "Queue"="Background" "RenderType"="Background" }
        Cull Off ZWrite Off
        Pass
        {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #include "UnityCG.cginc"
            struct Output { float4 pos : SV_POSITION; float3 dir : TEXCOORD0; };
            Output vert(float4 vertex : POSITION, float3 direction : TEXCOORD0)
            {
                Output o;
                o.pos = UnityObjectToClipPos(vertex);
                o.dir = direction;
                return o;
            }
            float4 frag(Output i) : SV_Target
            {
                return i.dir.z > abs(i.dir.x) ? float4(1,0,0,1) : float4(0,1,0,1);
            }
            ENDCG
        }
    }
}
