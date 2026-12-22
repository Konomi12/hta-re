#version 460
#extension GL_GOOGLE_include_directive : require
#include "flora_common.glsl"
layout(set = 0, binding = 3) uniform sampler2D tex[12];
layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 lit;
layout(location = 0) out vec4 o;
void main() {
    vec4 t = texture(tex[pc.tex & 255u], uv);
    float lod = textureQueryLod(tex[pc.tex & 255u], uv).x;
    // the game's own limit; far away, where the small mips are a blur, low bushes would be solid boxes (tex + 256)
    float n = fract(52.9829189 * fract(dot(floor(gl_FragCoord.xy), vec2(0.06711056, 0.00583715))));
    if (t.a < (pc.tex >= 256u ? mix(105.0 / 255.0, 0.30 + 0.36 * n, smoothstep(1.0, 2.5, lod)) : 105.0 / 255.0)) discard;
    o = vec4(mix(pc.fog.rgb, t.rgb * lit.rgb, lit.a), 1.0);
}
