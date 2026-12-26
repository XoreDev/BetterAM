// BetterAM Reactive Ambient Artwork Wash Shader (ps_5_0)
// Smooth, low-frequency OKLCH color field that freezes to 0 GPU frames when paused or unseen.

cbuffer BetterAMWashParams : register(b0) {
    float4 colorCanvas;
    float4 colorAccent;
    float4 colorGlow;
    float  phaseSeconds;   // Frozen when PresenceController::should_animate_gpu() == false
    float  audioEnergy;    // Smoothed low-frequency energy [0.0, 1.0]
    float  luminanceCap;   // Keeps backdrop dark/light safe under reading plane
    float  padding0;
};

struct PsInput {
    float4 position : SV_POSITION;
    float2 uv       : TEXCOORD0;
};

float4 main(PsInput input) : SV_TARGET {
    float2 p = input.uv * 2.0 - 1.0;
    float t = phaseSeconds * 0.18;

    float2 c1 = float2(sin(t * 0.7) * 0.45, cos(t * 0.5) * 0.35);
    float2 c2 = float2(cos(t * 0.6) * -0.5, sin(t * 0.8) * -0.4);

    float w1 = exp(-dot(p - c1, p - c1) * 1.45);
    float w2 = exp(-dot(p - c2, p - c2) * 1.65);

    float energyLift = 0.08 + saturate(audioEnergy) * 0.14;
    float3 rgb = colorCanvas.rgb;
    rgb = lerp(rgb, colorAccent.rgb, saturate(w1 * 0.32 * (1.0 + energyLift)));
    rgb = lerp(rgb, colorGlow.rgb, saturate(w2 * 0.24 * (1.0 + energyLift)));

    // Clamp peak luminance so reading surfaces above stay legible.
    float peak = max(rgb.r, max(rgb.g, rgb.b));
    if (peak > luminanceCap && peak > 1e-4) {
        rgb *= (luminanceCap / peak);
    }

    return float4(saturate(rgb), 1.0);
}
