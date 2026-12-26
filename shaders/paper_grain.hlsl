// BetterAM Archival Paper Fiber Shader (ps_5_0)
// Subtle tactile matte stock grain for the Atelier editorial theme.

cbuffer BetterAMPaperParams : register(b0) {
    float4 paperBase;      // Archival cotton (#F6F3EC) or Vellum Ink (#141311)
    float2 viewportSize;
    float  grainAmount;    // Restrained [0.0, 0.04]
    float  warmthShift;    // Subtle lighting falloff across canvas
};

struct PsInput {
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
};

float hash12(float2 p) {
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float4 main(PsInput input) : SV_TARGET {
    float2 px = input.uv * viewportSize;
    float fine = hash12(floor(px)) - 0.5;
    float fiber = (hash12(floor(px * float2(0.25, 1.0))) - 0.5) * 0.55;
    float grain = (fine * 0.65 + fiber * 0.35) * clamp(grainAmount, 0.0, 0.04);

    // Quiet directional daylight falloff from top-left reading corner.
    float vignette = lerp(1.0 + warmthShift * 0.02, 1.0 - warmthShift * 0.02, saturate(input.uv.y));
    float3 rgb = saturate(paperBase.rgb * vignette + grain);
    return float4(rgb, paperBase.a);
}
