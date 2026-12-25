Shader "Hidden/Conformance/MaterialProps"
{
    Properties
    {
        _MainTex ("Main Texture", 2D) = "white" {}
        _SecondTex ("Second Texture", 2D) = "black" {}
        _Color ("Color", Color) = (0.25, 0.5, 0.75, 1)
        _FloatProp ("Float", Float) = 1.5
        _RangeProp ("Range", Range(0, 10)) = 3.25
        _IntProp ("Int", Int) = 7
        _IntegerProp ("Integer", Integer) = 13
        _VecProp ("Vector", Vector) = (1, 2, 3, 4)
    }
    SubShader
    {
        Tags { "Queue" = "Geometry+10" }
        Pass
        {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #pragma multi_compile _ KW_DECL
            #include "UnityCG.cginc"
            struct appdata { float4 vertex : POSITION; };
            struct v2f { float4 pos : SV_POSITION; };
            v2f vert(appdata v) { v2f o; o.pos = UnityObjectToClipPos(v.vertex); return o; }
            fixed4 frag(v2f i) : SV_Target { return fixed4(1, 1, 1, 1); }
            ENDCG
        }
    }
}
