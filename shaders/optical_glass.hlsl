// BetterAM Optical Glass Pixel Shader (ps_5_0)
// Selective focal glass accent with restrained top-edge specular refraction sheen.

cbuffer BetterAMGlassParams : register(b0) {
    float4 tintColor;       // OKLCH-resolved RGBA tint
    float4 rimColor;        // Restrained directional specular rim
    float2 viewportSize;    // Surface dimensions in pixels
    float  frostStrength;   // [0.0, 1.0]
    float  focusIntensity;  // [0.0, 1.0], 0 when unfocused/idle
};

struct PsInput {
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
};

float4 main(PsInput input) : SV_TARGET {
    float2 uv = saturate(input.uv);

    // Soft top-edge directional highlight (1.5 px equivalent optical falloff, never harsh box rim).
    float topEdge = exp(-uv.y * 42.0) * (0.35 + 0.65 * (1.0 - abs(uv.x - 0.5) * 1.4));
    float bottomSoft = exp(-(1.0 - uv.y) * 56.0) * 0.14;

    // Gentle vertical optical depth curve across the glass pane.
    float depthShade = lerp(1.04, 0.96, uv.y);
    float3 baseRgb = tintColor.rgb * depthShade;

    float rimFactor = saturate(topEdge + bottomSoft) * (0.45 + 0.55 * focusIntensity);
    float3 finalRgb = saturate(baseRgb + rimColor.rgb * rimFactor * rimColor.a);
    float finalAlpha = saturate(lerp(0.68, 0.94, frostStrength) * tintColor.a);

    return float4(finalRgb, finalAlpha);
}
