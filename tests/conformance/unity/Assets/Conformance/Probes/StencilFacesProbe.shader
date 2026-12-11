// The stencilfaces probe's material (StencilFacesProbe.cs): a flat colour under a Stencil block whose front and back
// faces each take their own test and pass op, with the cull mode and colour mask from the material. Each of the
// probe's materials (StencilFacesSetup.cs) sets these.
Shader "Hidden/Conformance/StencilFaces"
{
    Properties
    {
        _Color ("", Color) = (1, 1, 1, 1)
        _Cull ("", Float) = 0
        _ColorMask ("", Float) = 15
        _Ref ("", Float) = 0
        _CompFront ("", Float) = 8
        _PassFront ("", Float) = 0
        _CompBack ("", Float) = 8
        _PassBack ("", Float) = 0
    }
    SubShader
    {
        ZTest Always ZWrite Off
        Cull [_Cull]
        ColorMask [_ColorMask]
        Stencil
        {
            Ref [_Ref]
            CompFront [_CompFront]
            PassFront [_PassFront]
            CompBack [_CompBack]
            PassBack [_PassBack]
        }

        Pass
        {
            CGPROGRAM
            #pragma vertex vert
            #pragma fragment frag
            #include "UnityCG.cginc"

            fixed4 _Color;

            float4 vert(float4 vertex : POSITION) : SV_POSITION { return UnityObjectToClipPos(vertex); }
            fixed4 frag() : SV_Target { return _Color; }
            ENDCG
        }
    }
}
