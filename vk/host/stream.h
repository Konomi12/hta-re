/* hta-vk command stream format, shared by the recorder (proxy/stream.c) and the host.
 * File: u32 magic, u32 version, then records {u32 op, u32 payload_bytes, payload}.
 * Object ids are the 32-bit addresses of the D3D9 objects in the game process. */
#pragma once

#define ST_MAGIC 0x4b565448u /* 'HTVK' */
#define ST_VERSION 1

enum {
    ST_FRAME = 1,        /* frame */
    ST_PRESENT,          /* frame */
    ST_RS,               /* state, value */
    ST_SS,               /* sampler, type, value */
    ST_TSS,              /* stage, type, value */
    ST_TRANSFORM,        /* state, float[16] */
    ST_VIEWPORT,         /* x, y, w, h, minz(f), maxz(f) */
    ST_CLEAR,            /* flags, color, z(f), stencil */
    ST_VSCONST,          /* start, count, float4[count] */
    ST_PSCONST,          /* start, count, float4[count] */
    ST_SET_VS,           /* id (0 = fixed function) */
    ST_SET_PS,           /* id */
    ST_SET_DECL,         /* id */
    ST_SET_STREAM,       /* stream, vb id, offset, stride */
    ST_SET_INDICES,      /* ib id */
    ST_SET_TEXTURE,      /* stage, tex id */
    ST_DRAW,             /* primtype, start vertex, prim count */
    ST_DRAW_INDEXED,     /* primtype, base vertex(i32), min index, num vertices, start index, prim count */
    ST_DEF_VS,           /* id, bytecode */
    ST_DEF_PS,           /* id, bytecode */
    ST_DEF_DECL,         /* id, D3DVERTEXELEMENT9[] (8 bytes each, ends with stream 0xff) */
    ST_DEF_VB,           /* id, size, usage, fvf, data[size] */
    ST_DEF_IB,           /* id, size, format, usage, data[size] */
    ST_DEF_TEX,          /* id, kind(0 2D,1 cube,2 other), format, w, h, levels, usage, pool */
    ST_TEX_LEVEL,        /* id, face, level, w, h, pitch, data[pitch*rows] (pitch 0 = not readable) */
    ST_SET_RT,           /* index, surface id */
    ST_SET_DS,           /* surface id */
    ST_MATERIAL,         /* D3DMATERIAL9 */
    ST_LIGHT,            /* index, D3DLIGHT9 */
    ST_LIGHT_ENABLE,     /* index, enable */
    ST_BACKBUFFER,       /* surface id, w, h, format */
    ST_DEF_SURFACE,      /* id, container tex id (0 = standalone), face, level, w, h, format, usage */
    ST_STRETCH,          /* src, dst, src rect valid, l,t,r,b, dst rect valid, l,t,r,b, filter */
    ST_VB_UPDATE,        /* id, offset, lock flags, data (written by the game between Lock and Unlock) */
    ST_IB_UPDATE,        /* id, offset, lock flags, data */
    ST_CLIPPLANE,        /* index, float[4] (clip space with shaders, world space with fixed function) */
    ST_DESTROY,          /* id, kind (1 vb, 2 ib, 3 texture, 4 vs, 5 ps, 6 decl, 7 surface) - the game released it */
    ST_CURSOR,           /* hotspot x, y, w, h, BGRA pixels[w*h] (D3D SetCursorProperties) */
    ST_CURSOR_SHOW,      /* show (D3D ShowCursor) */
    ST_MOUSE_MODE,       /* clip, show, capture (user32 ClipCursor / ShowCursor / SetCapture state; -1 unknown) */
};
