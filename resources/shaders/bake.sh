#!/bin/sh
# Regenerates the .qsb files from the GLSL sources. They are committed so the build
# needs no Qt Shader Tools. qsb comes from qt6-shader-baker (Debian/Ubuntu) or
# Qt's own bin dir. Targets: GLSL ES 100/300, desktop GLSL 120/150, HLSL 5, Metal, SPIR-V.
set -e
cd "$(dirname "$0")"
QSB=${QSB:-qsb}
COMMON="--glsl \"100 es,120,150,300 es,330\" --hlsl 50 --msl 12"
# -b: the scene graph's batching renderer needs the vertex shader's batchable variant
eval $QSB $COMMON -b -o yuv.vert.qsb yuv.vert
eval $QSB $COMMON -o yuv.frag.qsb yuv.frag
