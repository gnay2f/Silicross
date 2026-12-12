#version 450
layout(location=0) out uvec4 pixel;
void main() { pixel = uvec4(uvec2(gl_FragCoord.xy), 51u, 255u); }
