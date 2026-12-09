#version 440

// I420 → RGB. Each plane texture holds four 8-bit samples per RGBA texel (see
// YuvFrame.h), so a sample is picked out of a texel by hand, and bilinear filtering
// is done here: the sampler is nearest.

layout(location = 0) in vec2 vTexCoord;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    mat4 yuvToRgb;
    vec4 dims;
    float qt_Opacity;
    float linearLuma;
};
layout(binding = 1) uniform sampler2D yTex;
layout(binding = 2) uniform sampler2D uTex;
layout(binding = 3) uniform sampler2D vTex;

float sampleAt(sampler2D t, vec2 p, vec2 dim)
{
    p = clamp(p, vec2(0.0), dim - 1.0);
    float col = floor(p.x / 4.0);
    float lane = p.x - col * 4.0;
    vec4 texel = texture(t, vec2((col + 0.5) / ceil(dim.x / 4.0), (p.y + 0.5) / dim.y));
    vec4 pick = vec4(equal(vec4(lane), vec4(0.0, 1.0, 2.0, 3.0)));
    return dot(texel, pick);
}

float bilinear(sampler2D t, vec2 uv, vec2 dim)
{
    vec2 p = uv * dim - 0.5;
    vec2 i = floor(p);
    vec2 f = p - i;
    float a = sampleAt(t, i, dim);
    float b = sampleAt(t, i + vec2(1.0, 0.0), dim);
    float c = sampleAt(t, i + vec2(0.0, 1.0), dim);
    float d = sampleAt(t, i + vec2(1.0, 1.0), dim);
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

void main()
{
    vec2 ydim = dims.xy;
    vec2 cdim = dims.zw;
    float y = linearLuma > 0.5 ? bilinear(yTex, vTexCoord, ydim)
                               : sampleAt(yTex, floor(vTexCoord * ydim), ydim);
    float u = bilinear(uTex, vTexCoord, cdim);
    float v = bilinear(vTex, vTexCoord, cdim);
    fragColor = vec4(clamp((yuvToRgb * vec4(y, u, v, 1.0)).rgb, 0.0, 1.0), 1.0) * qt_Opacity;
}
