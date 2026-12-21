Shader "Hidden/Conformance/NegativeScale"
{
    Properties
    {
        _Cull ("", Float) = 2
    }
    SubShader
    {
        ZTest Always ZWrite Off
        Cull [_Cull]

        Pass
        {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #include "UnityCG.cginc"

            struct v2f
            {
                float4 pos : SV_POSITION;
                float vsNeg : TEXCOORD0;
            };

            v2f vert(float4 vertex : POSITION)
            {
                v2f o;
                o.pos = UnityObjectToClipPos(vertex);
                o.vsNeg = unity_WorldTransformParams.w < 0.0 ? 1.0 : 0.0;
                return o;
            }

            fixed4 frag(v2f i) : SV_Target
            {
                float psNeg = unity_WorldTransformParams.w < 0.0 ? 1.0 : 0.0;
                return fixed4(1.0 - i.vsNeg, i.vsNeg, psNeg, 1.0);
            }
            ENDCG
        }
    }
}
