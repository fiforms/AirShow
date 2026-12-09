#version 440

layout(location = 0) in vec4 aVertex;
layout(location = 1) in vec2 aTexCoord;
layout(location = 0) out vec2 vTexCoord;

layout(std140, binding = 0) uniform buf {
    mat4 qt_Matrix;
    mat4 yuvToRgb;     // acts on vec4(y, u, v, 1): offsets and range scaling included
    vec4 dims;         // luma width, height; chroma width, height (in samples)
    float qt_Opacity;
    float linearLuma;  // 1: filter luma bilinearly (the frame is scaled), 0: nearest
};

void main()
{
    vTexCoord = aTexCoord;
    gl_Position = qt_Matrix * aVertex;
}
