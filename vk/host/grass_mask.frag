#version 460
layout(location = 0) in vec4 v;
layout(location = 0) out vec4 o; // r height above the camera, g grass tile, b road, a rock / paved tile; the pipeline's write mask picks
void main() { o = v; }
