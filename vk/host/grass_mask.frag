#version 460
layout(location = 0) in float zv;
layout(location = 0) out vec4 out_z;
void main() { out_z = vec4(zv, zv, 0.0, 0.0); } // the pipeline's write mask picks the channel
