#version 460
layout(location = 0) in float zv;
layout(location = 0) out float out_z;
void main() { out_z = zv; }
