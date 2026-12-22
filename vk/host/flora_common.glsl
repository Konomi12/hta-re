layout(push_constant) uniform PC { float p00, p11, p20, p21, p22, p32, hx, hy; vec4 light, fog; float fogy; uint tex; float w, h; } pc;
#define LOOK_BLOCK LookBlk { vec4 proj0, proj1, sun, up, nrm, nrm2, head, head_col, hpos[2], hdir[2], hcos, vcen, vax[3], sky, wrot[3], grass, cam; } lk
