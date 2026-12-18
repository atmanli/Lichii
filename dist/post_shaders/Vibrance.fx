// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

texture BackBufferTex : COLOR;
sampler BackBuffer { Texture = BackBufferTex; };

uniform float Vibrance <
    ui_type = "slider";
    ui_label = "Vibrance";
    ui_tooltip = "Intelligently boosts muted colours while protecting already-saturated tones.";
    ui_min = -1.0; ui_max = 1.5; ui_step = 0.01;
> = 0.35;

uniform float3 VibranceRGBBalance <
    ui_type = "slider";
    ui_label = "RGB Balance";
    ui_tooltip = "Per-channel vibrance weighting (Red, Green, Blue).";
    ui_min = 0.0; ui_max = 2.0; ui_step = 0.01;
> = float3(1.0, 1.0, 1.0);

void VS_PostProcess(in uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD)
{
    uv = float2(float(id & 2), float((id & 1) << 1));
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PS_Vibrance(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float3 color = tex2D(BackBuffer, uv).rgb;
    float luma = dot(color, float3(0.212656, 0.715158, 0.072186));

    float max_color = max(color.r, max(color.g, color.b));
    float min_color = min(color.r, min(color.g, color.b));
    float color_saturation = max_color - min_color;

    float3 coeff = VibranceRGBBalance * Vibrance;
    float3 factor = 1.0 + coeff * (1.0 - sign(coeff) * color_saturation);
    color = lerp(float3(luma, luma, luma), color, factor);

    return float4(saturate(color), 1.0);
}

technique Vibrance <
    ui_label = "Vibrance";
    ui_tooltip = "Boosts muted colours without oversaturating already-vivid areas.";
>
{
    pass
    {
        VertexShader = VS_PostProcess;
        PixelShader = PS_Vibrance;
    }
}
