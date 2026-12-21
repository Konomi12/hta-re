#version 460
// L4: the captured terrain and road triangles (clip space) drawn from above into a map around the camera.
layout(set = 0, binding = 0, std430) readonly buffer Pos { vec4 p[]; } pos;
layout(set = 0, binding = 1, std430) readonly buffer Idx { uint i[]; } idx;
layout(set = 0, binding = 2, std140) uniform LookBlk {
    vec4 proj0, proj1, sun, up, nrm, nrm2;
    vec4 head, head_col, hpos[2], hdir[2], hcos, vcen, vax[3];
    vec4 sky;
    vec4 wrot[3];
    vec4 grass;
    vec4 cam;
} lk;
layout(push_constant) uniform PC { uint first_slot; float ox, oz, size; float cls_grass, cls_block; } pc; // map corner relative to the camera (world axes), side length
layout(location = 0) out vec4 v;
void main() {
    vec4 c = pos.p[pc.first_slot + idx.i[gl_VertexIndex]];
    vec3 P = vec3((c.x - lk.proj0.z * c.w) / lk.proj0.x, (c.y - lk.proj0.w * c.w) / lk.proj0.y, c.w); // view space, also behind the camera
    vec3 w = vec3(dot(P, lk.wrot[0].xyz), dot(P, lk.wrot[1].xyz), dot(P, lk.wrot[2].xyz)); // world axes, camera at the origin
    v = vec4(w.y, pc.cls_grass, 1.0, pc.cls_block);
    vec2 uv = (w.xz - vec2(pc.ox, pc.oz)) / pc.size;
    gl_Position = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.5 - w.y * 0.0005, 1.0); // (the viewport is flipped) highest surface wins
}
