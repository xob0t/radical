// The blitmultitap probe's material (BlitMultiTapProbe.cs). Pass 0 draws the source texel that the vertex's TEXCOORD
// number _Tap points at (point sampled, so the source's texel ids come through exactly), and in alpha what that
// coordinate's z and w are. Pass 1 only sets blue, so the output shows whether a blit drew it too.
Shader "Hidden/Conformance/BlitMultiTap"
{
    Properties
    {
        _MainTex ("", 2D) = "white" {}
        _Tap ("", Float) = 0
    }
    SubShader
    {
        ZTest Always Cull Off ZWrite Off

        Pass
        {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #include "UnityCG.cginc"

            sampler2D _MainTex;
            float _Tap;

            struct appdata
            {
                float4 vertex : POSITION;
                float4 t0 : TEXCOORD0;
                float4 t1 : TEXCOORD1;
                float4 t2 : TEXCOORD2;
                float4 t3 : TEXCOORD3;
                float4 t4 : TEXCOORD4;
                float4 t5 : TEXCOORD5;
                float4 t6 : TEXCOORD6;
                float4 t7 : TEXCOORD7;
            };

            struct v2f
            {
                float4 pos : SV_POSITION;
                float4 t0 : TEXCOORD0;
                float4 t1 : TEXCOORD1;
                float4 t2 : TEXCOORD2;
                float4 t3 : TEXCOORD3;
                float4 t4 : TEXCOORD4;
                float4 t5 : TEXCOORD5;
                float4 t6 : TEXCOORD6;
                float4 t7 : TEXCOORD7;
            };

            v2f vert(appdata v)
            {
                v2f o;
                o.pos = UnityObjectToClipPos(v.vertex);
                o.t0 = v.t0;
                o.t1 = v.t1;
                o.t2 = v.t2;
                o.t3 = v.t3;
                o.t4 = v.t4;
                o.t5 = v.t5;
                o.t6 = v.t6;
                o.t7 = v.t7;
                return o;
            }

            fixed4 frag(v2f i) : SV_Target
            {
                float4 t = i.t0;
                if (_Tap > 6.5) t = i.t7;
                else if (_Tap > 5.5) t = i.t6;
                else if (_Tap > 4.5) t = i.t5;
                else if (_Tap > 3.5) t = i.t4;
                else if (_Tap > 2.5) t = i.t3;
                else if (_Tap > 1.5) t = i.t2;
                else if (_Tap > 0.5) t = i.t1;
                fixed4 c = tex2D(_MainTex, t.xy);
                // z and w: 255 for (0, 1), 192 for (0, 0), 128 for another w with z 0, 64 for z not 0.
                float a = t.z != 0 ? 0.25 : t.w == 1 ? 1.0 : t.w == 0 ? 0.75 : 0.5;
                return fixed4(c.r, c.g, 0, a);
            }
            ENDCG
        }

        Pass
        {
            ColorMask B
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #include "UnityCG.cginc"

            float4 vert(float4 vertex : POSITION) : SV_POSITION { return UnityObjectToClipPos(vertex); }
            fixed4 frag() : SV_Target { return fixed4(0, 0, 1, 1); }
            ENDCG
        }
    }
}
