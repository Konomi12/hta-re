#!/usr/bin/env python3
"""Translate Direct3D 9 shader bytecode (vs/ps 1.1-2.0) into Vulkan GLSL.

Part of the hta-re Vulkan renderer. Produces a .vert/.frag plus a JSON sidecar describing the
interface the backend must provide:

  descriptor set 0:
    binding 0  uniform VSConst { vec4 c[256]; }      vertex shader float constants
    binding 1  uniform PSConst { vec4 c[32]; }       pixel shader float constants
    binding 2+s  sampler (2D / cube / 3D) for sampler stage s
  vertex inputs:  location = input register v#     (sidecar maps v# -> D3DDECLUSAGE/index)
  varyings:       location 0/1 = diffuse/specular (oD0/oD1, ps v0/v1)
                  location 2+n = texcoord n          (oTn, ps tn)
                  location 10  = fog                 (oFog)

usage: dxso2glsl.py shader.bin [out_dir]      (or --all dir out_dir)
"""
import json
import os
import struct
import sys

# opcode -> (name, has_dst, n_src)   (only what SM 1.x/2.0 vs/ps use)
OPS = {
    0: ("nop", 0, 0), 1: ("mov", 1, 1), 2: ("add", 1, 2), 3: ("sub", 1, 2), 4: ("mad", 1, 3),
    5: ("mul", 1, 2), 6: ("rcp", 1, 1), 7: ("rsq", 1, 1), 8: ("dp3", 1, 2), 9: ("dp4", 1, 2),
    10: ("min", 1, 2), 11: ("max", 1, 2), 12: ("slt", 1, 2), 13: ("sge", 1, 2), 14: ("exp", 1, 1),
    15: ("log", 1, 1), 16: ("lit", 1, 1), 17: ("dst", 1, 2), 18: ("lrp", 1, 3), 19: ("frc", 1, 1),
    20: ("m4x4", 1, 2), 21: ("m4x3", 1, 2), 22: ("m3x4", 1, 2), 23: ("m3x3", 1, 2), 24: ("m3x2", 1, 2),
    32: ("pow", 1, 2), 33: ("crs", 1, 2), 34: ("sgn", 1, 3), 35: ("abs", 1, 1), 36: ("nrm", 1, 1),
    37: ("sincos", 1, -1), 46: ("mova", 1, 1),
    64: ("texcoord", 1, 0), 65: ("texkill", 1, 0), 66: ("tex", 1, -1),
    67: ("texbem", 1, 1), 68: ("texbeml", 1, 1), 69: ("texreg2ar", 1, 1), 70: ("texreg2gb", 1, 1),
    71: ("texm3x2pad", 1, 1), 72: ("texm3x2tex", 1, 1), 73: ("texm3x3pad", 1, 1), 74: ("texm3x3tex", 1, 1),
    76: ("texm3x3spec", 1, 2), 77: ("texm3x3vspec", 1, 1),
    78: ("expp", 1, 1), 79: ("logp", 1, 1), 80: ("cnd", 1, 3), 81: ("def", 1, 4),
    88: ("cmp", 1, 3), 90: ("dp2add", 1, 3),
}

USAGE = ["POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
         "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE"]
SAMPLER_TYPES = {0: "2D", 2: "2D", 3: "CUBE", 4: "3D"}
GLSL_SAMPLER = {"2D": "sampler2D", "CUBE": "samplerCube", "3D": "sampler3D"}
COORD_COMPS = {"2D": "xy", "CUBE": "xyz", "3D": "xyz"}
MASK = "xyzw"


class Unsupported(Exception):
    pass


def regtype(tok):
    return ((tok >> 28) & 7) | ((tok >> 8) & 0x18)


class Translator:
    def __init__(self, words):
        self.w = words
        ver = words[0]
        self.is_ps = (ver >> 16) == 0xFFFF
        self.major, self.minor = (ver >> 8) & 0xFF, ver & 0xFF
        self.lines = []
        self.temps = set()
        self.inputs = {}        # reg -> (usage, index)
        self.ps_inputs = set()  # ("v",n) / ("t",n)
        self.samplers = {}      # stage -> type
        self.defs = {}          # const reg -> 4 floats
        self.outputs = set()
        self.max_const = -1
        self.uses_addr = False
        self.ps_t_regs = set()  # ps1.x: t registers written by tex/texcoord
        self.taint = {}         # PS: (regtype, num, comp) -> mask of samplers the value depends on
        self.tex_coord = {}     # PS: sampler -> texcoord interpolator it is sampled with unchanged (-1: computed)

    # ---------- operand formatting ----------
    def reg_name(self, rt, num, rel=None, is_dst=False):
        if rt == 0:
            self.temps.add(num)
            return f"r{num}"
        if rt == 1:
            if self.is_ps:
                self.ps_inputs.add(("v", num))
                return f"in_v{num}"
            self.inputs.setdefault(num, ("POSITION" if num == 0 else "TEXCOORD", num))
            return f"in_v{num}"
        if rt == 2:
            if rel is not None:
                self.uses_addr = True
                self.max_const = max(self.max_const, 255)
                return f"C(int({rel}) + {num})"
            self.max_const = max(self.max_const, num)
            if num in self.defs:
                return f"def_c{num}"
            return f"C({num})"
        if rt == 3:
            if self.is_ps:  # texture register t#
                if self.major >= 2:
                    self.ps_inputs.add(("t", num))
                    return f"in_t{num}"
                return f"t{num}"
            self.uses_addr = True
            return "a0"
        if rt == 4:  # rastout
            name = ["out_pos", "out_fog", "out_psize"][num]
            self.outputs.add(name)
            return name
        if rt == 5:
            self.outputs.add(f"out_d{num}")
            return f"out_d{num}"
        if rt == 6:
            if self.is_ps:
                raise Unsupported("ps output reg type 6")
            self.outputs.add(f"out_t{num}")
            return f"out_t{num}"
        if rt == 8:
            self.outputs.add(f"out_c{num}")
            return f"out_c{num}"
        if rt == 9:
            self.outputs.add("depth")
            return "gl_FragDepth"
        if rt == 10:
            return f"s{num}"
        raise Unsupported(f"register type {rt}")

    def src(self, tok, rel_tok=None, comps=4):
        rt, num = regtype(tok), tok & 0x7FF
        rel = None
        if tok & 0x2000:
            if rel_tok is not None:
                comp = MASK[(rel_tok >> 16) & 3]
                rel = f"a0.{comp}"
            else:
                rel = "a0.x"
            self.uses_addr = True
        name = self.reg_name(rt, num, rel)
        if self.is_ps and self.major < 2 and rt == 3 and num not in self.ps_t_regs:
            # ps_1_x reading t# without tex/texcoord: it's the interpolated coordinate
            self.ps_inputs.add(("t", num))
            name = f"in_t{num}"
        sw = (tok >> 16) & 0xFF
        swz = "".join(MASK[(sw >> (2 * i)) & 3] for i in range(4))
        e = name if swz == "xyzw" else f"{name}.{swz}"
        mod = (tok >> 24) & 0xF
        if mod == 0:
            pass
        elif mod == 1:
            e = f"(-{e})"
        elif mod == 2:
            e = f"({e} - 0.5)"
        elif mod == 3:
            e = f"(0.5 - {e})"
        elif mod == 4:
            e = f"({e} * 2.0 - 1.0)"
        elif mod == 5:
            e = f"(1.0 - {e} * 2.0)"
        elif mod == 6:
            e = f"(1.0 - {e})"
        elif mod == 7:
            e = f"({e} * 2.0)"
        elif mod == 8:
            e = f"(-{e} * 2.0)"
        elif mod == 9:
            e = f"({e} / {name}.zzzz)"
        elif mod == 10:
            e = f"({e} / {name}.wwww)"
        elif mod == 11:
            e = f"abs({e})"
        elif mod == 12:
            e = f"(-abs({e}))"
        else:
            raise Unsupported(f"src modifier {mod}")
        return e, swz

    def scalar_src(self, tok, rel_tok=None):
        e, swz = self.src(tok, rel_tok)
        sw = (tok >> 16) & 0xFF
        comp = "w" if swz == "xyzw" else MASK[sw & 3]
        # rebuild with single component: apply modifier on the full expression then pick
        return f"({e}).{comp}" if swz == "xyzw" else f"({e}).x"

    # ---------- main ----------
    def translate(self):
        w = self.w
        i = 1
        body = []
        coissue_ok = True
        while i < len(w):
            t = w[i]
            op = t & 0xFFFF
            if op == 0xFFFF:
                break
            if op == 0xFFFE:
                i += 1 + ((t >> 16) & 0x7FFF)
                continue
            if op == 0xFFFD:  # phase (ps_1_4)
                i += 1
                continue
            ctrl = (t >> 16) & 0xFF
            if self.major >= 2:
                ln = (t >> 24) & 0xF
                params = w[i + 1:i + 1 + ln]
                i += 1 + ln
            else:
                if op not in OPS and op != 31:
                    raise Unsupported(f"opcode {op}")
                if op == 31:
                    n = 2
                elif op == 81:
                    n = 5
                else:
                    name, hd, ns = OPS[op]
                    if ns == -1:  # tex in ps_1_x: dst only
                        ns = 0
                    n = hd + ns
                    # vs_1_1 relative addressing has no extra token
                params = w[i + 1:i + 1 + n]
                i += 1 + n
            if op == 31:
                self.dcl(params)
                continue
            if op == 81:
                reg = params[0] & 0x7FF
                vals = struct.unpack("<4f", struct.pack("<4I", *params[1:5]))
                self.defs[reg] = vals
                continue
            body.append(self.instr(op, ctrl, list(params), t))
        return body

    def dcl(self, p):
        usage_tok, dst = p[0], p[1]
        rt, num = regtype(dst), dst & 0x7FF
        if rt == 10:
            self.samplers[num] = SAMPLER_TYPES.get((usage_tok >> 27) & 0xF, "2D")
        elif rt == 1 and not self.is_ps:
            u, idx = usage_tok & 0x1F, (usage_tok >> 16) & 0xF
            self.inputs[num] = (USAGE[u] if u < len(USAGE) else f"U{u}", idx)
        elif self.is_ps and rt == 1:
            self.ps_inputs.add(("v", num))
        elif self.is_ps and rt == 3:
            self.ps_inputs.add(("t", num))

    def split_params(self, params, nsrc):
        """dst, list of (src_tok, rel_tok) for SM2 (relative tokens follow their operand)."""
        dst = params[0]
        k = 1
        if dst & 0x2000 and self.major >= 2:
            k += 1
        srcs = []
        while len(srcs) < nsrc and k < len(params):
            tok = params[k]
            rel = None
            k += 1
            if tok & 0x2000 and self.major >= 2 and not self.is_ps:
                rel = params[k]
                k += 1
            srcs.append((tok, rel))
        return dst, srcs

    # Which samplers can the output alpha depend on? (the host uses it to tell real alpha-tested cutouts
    # from materials that have the alpha test on but a constant output alpha)
    def track_taint(self, name, ctrl, dst, srcs):
        if name in ("nop", "texkill"):
            return
        drt, dnum, wm = regtype(dst), dst & 0x7FF, (dst >> 16) & 0xF

        def get(tok, c):  # component c of a source operand, through its swizzle
            return self.taint.get((regtype(tok), tok & 0x7FF, (tok >> (16 + 2 * c)) & 3), 0)

        everything = 0
        for tok, _ in srcs:
            for c in range(4):
                everything |= get(tok, c)
        componentwise = name in ("mov", "add", "sub", "mul", "mad", "min", "max", "lrp", "cmp", "cnd", "frc", "abs",
                                 "sgn", "slt", "sge")
        for c in range(4):
            if not wm & (1 << c):
                continue
            if name == "tex":
                t = 1 << (dnum if self.major < 2 else srcs[1][0] & 0x7FF)
            elif name == "texcoord":
                t = 0
            elif componentwise:
                t = 0
                for tok, _ in srcs:
                    t |= get(tok, c)
                if name == "cnd" and self.major < 2:
                    t |= get(srcs[0][0], 3)
            else:
                t = everything
            self.taint[(drt, dnum, c)] = t

    def note_coord(self, sampler, texcoord):
        if self.tex_coord.setdefault(sampler, texcoord) != texcoord:
            self.tex_coord[sampler] = -1

    def alpha_samplers(self):
        return self.taint.get((0 if self.major < 2 else 8, 0, 3), 0)

    def instr(self, op, ctrl, params, itok):
        if op not in OPS:
            raise Unsupported(f"opcode {op}")
        name, hd, ns = OPS[op]
        if ns == -1:
            if name == "sincos":
                ns = 3 if (not self.is_ps and self.major == 2) else 1
            elif name == "tex":
                ns = 2 if self.major >= 2 else 0
        dst, srcs = self.split_params(params, ns)
        if self.is_ps:
            self.track_taint(name, ctrl, dst, srcs)
        drt, dnum = regtype(dst), dst & 0x7FF
        wm = (dst >> 16) & 0xF
        mask = "".join(MASK[c] for c in range(4) if wm & (1 << c))
        dname = self.reg_name(drt, dnum, is_dst=True)
        if self.is_ps and self.major < 2 and drt == 3:
            self.ps_t_regs.add(dnum)
            dname = f"t{dnum}"
        if name == "mova" or (drt == 3 and not self.is_ps):
            e, _ = self.src(*srcs[0])
            rnd = "floor" if self.major < 2 else "round"
            return f"a0.{mask} = ivec4({rnd}(vec4({e}))).{mask};"
        S = lambda k: self.src(*srcs[k])[0]
        SS = lambda k: self.scalar_src(*srcs[k])

        def v4(x):
            return f"vec4({x})"

        if name == "mov":
            e = S(0)
        elif name == "add":
            e = f"{S(0)} + {S(1)}"
        elif name == "sub":
            e = f"{S(0)} - {S(1)}"
        elif name == "mul":
            e = f"{S(0)} * {S(1)}"
        elif name == "mad":
            e = f"{S(0)} * {S(1)} + {S(2)}"
        elif name == "rcp":
            e = f"vec4(rcp_({SS(0)}))"
        elif name == "rsq":
            e = f"vec4(rsq_({SS(0)}))"
        elif name == "dp3":
            e = f"vec4(dot(({S(0)}).xyz, ({S(1)}).xyz))"
        elif name == "dp4":
            e = f"vec4(dot({S(0)}, {S(1)}))"
        elif name == "min":
            e = f"min({S(0)}, {S(1)})"
        elif name == "max":
            e = f"max({S(0)}, {S(1)})"
        elif name == "slt":
            e = f"vec4(lessThan({S(0)}, {S(1)}))"
        elif name == "sge":
            e = f"vec4(greaterThanEqual({S(0)}, {S(1)}))"
        elif name == "expp" and self.major < 2:
            # vs_1_1 partial-precision exp: (2^floor(x), frac(x), 2^x, 1) - often used to emulate frc
            a = SS(0)
            e = f"vec4(exp2(floor({a})), fract({a}), exp2({a}), 1.0)"
        elif name == "logp" and self.major < 2:
            # vs_1_1: (exponent, mantissa in [1,2), log2|x|, 1)
            a = SS(0)
            e = f"logp_({a})"
        elif name in ("exp", "expp"):
            e = f"vec4(exp2({SS(0)}))"
        elif name in ("log", "logp"):
            e = f"vec4(log_({SS(0)}))"
        elif name == "lit":
            e = f"lit_({S(0)})"
        elif name == "dst":
            a, b = S(0), S(1)
            e = f"vec4(1.0, ({a}).y * ({b}).y, ({a}).z, ({b}).w)"
        elif name == "lrp":
            e = f"mix({S(2)}, {S(1)}, {S(0)})"
        elif name == "frc":
            e = f"fract({S(0)})"
        elif name in ("m4x4", "m4x3", "m3x4", "m3x3", "m3x2"):
            rows = int(name[3])
            cols = int(name[1])
            src0 = S(0)
            ctok, crel = srcs[1]
            parts = []
            for r in range(rows):
                rt = (ctok & ~0x7FF) | ((ctok & 0x7FF) + r)
                row = self.src(rt, crel)[0]
                sl = "xyzw"[:cols]
                parts.append(f"dot(({src0}).{sl}, ({row}).{sl})")
            while len(parts) < 4:
                parts.append("0.0")
            e = f"vec4({', '.join(parts)})"
        elif name == "pow":
            e = f"vec4(pow(abs({SS(0)}), {SS(1)}))"
        elif name == "crs":
            e = f"vec4(cross(({S(0)}).xyz, ({S(1)}).xyz), 0.0)"
        elif name == "sgn":
            e = f"sign({S(0)})"
        elif name == "abs":
            e = f"abs({S(0)})"
        elif name == "nrm":
            e = f"vec4(normalize(({S(0)}).xyz) , 0.0)"
            e = f"nrm_({S(0)})"
        elif name == "sincos":
            a = SS(0)
            e = f"vec4(cos({a}), sin({a}), 0.0, 0.0)"
        elif name == "cnd":
            if self.major < 2:
                e = f"(({S(0)}).w > 0.5 ? {S(1)} : {S(2)})"
                e = f"mix({S(2)}, {S(1)}, vec4(greaterThan(({S(0)}).wwww, vec4(0.5))))"
            else:
                e = f"mix({S(2)}, {S(1)}, vec4(greaterThan({S(0)}, vec4(0.5))))"
        elif name == "cmp":
            e = f"mix({S(2)}, {S(1)}, vec4(greaterThanEqual({S(0)}, vec4(0.0))))"
        elif name == "dp2add":
            e = f"vec4(dot(({S(0)}).xy, ({S(1)}).xy) + {SS(2)})"
        elif name == "texcoord":
            self.ps_inputs.add(("t", dnum))
            e = f"vec4(clamp(in_t{dnum}.xyz, 0.0, 1.0), 1.0)"
        elif name == "texkill":
            src = f"in_t{dnum}" if (self.major < 2 and dnum not in self.ps_t_regs) else dname
            if self.major < 2 and dnum not in self.ps_t_regs:
                self.ps_inputs.add(("t", dnum))
            return f"if (any(lessThan(({src}).xyz, vec3(0.0)))) discard;"
        elif name == "tex":
            if self.major < 2:
                self.ps_inputs.add(("t", dnum))
                st = self.samplers.setdefault(dnum, "2D")
                self.note_coord(dnum, dnum)
                e = f"texture(s{dnum}, in_t{dnum}.{COORD_COMPS[st]})"
            else:
                coord = S(0)
                stok = srcs[1][0]
                snum = stok & 0x7FF
                st = self.samplers.setdefault(snum, "2D")
                cc = COORD_COMPS[st]
                # plain texld of an unmodified, unswizzled t# register
                ctok = srcs[0][0]
                direct = regtype(ctok) == 3 and (ctok >> 16) & 0xFF == 0xE4 and (ctok >> 24) & 0xF == 0 and not ctrl & 3
                self.note_coord(snum, ctok & 0x7FF if direct else -1)
                if ctrl & 1:  # texldp
                    e = f"textureProj(s{snum}, ({coord}).{cc + 'w' if st == '2D' else cc})" if st == "2D" \
                        else f"texture(s{snum}, ({coord}).{cc} / ({coord}).w)"
                    if st == "2D":
                        e = f"texture(s{snum}, ({coord}).xy / ({coord}).w)"
                elif ctrl & 2:  # texldb
                    e = f"texture(s{snum}, ({coord}).{cc}, ({coord}).w)"
                else:
                    e = f"texture(s{snum}, ({coord}).{cc})"
        elif name == "texbem" or name == "texbeml":
            raise Unsupported(name)
        else:
            raise Unsupported(name)

        # result modifiers
        rmod = (dst >> 20) & 0xF
        shift = (dst >> 24) & 0xF
        if shift:
            scale = {1: 2.0, 2: 4.0, 3: 8.0, 15: 0.5, 14: 0.25, 13: 0.125}.get(shift)
            if scale is None:
                raise Unsupported(f"shift {shift}")
            e = f"({e}) * {scale}"
        if rmod & 1:
            e = f"clamp({e}, 0.0, 1.0)"
        full = mask == "xyzw"
        if name == "nop":
            return ""
        return f"{dname}{'' if full else '.' + mask} = vec4({e}){'' if full else '.' + mask};"

    # ---------- emit ----------
    def emit(self):
        body = self.translate()
        L = ["#version 450"]
        if self.is_ps:
            L.append("layout(set = 0, binding = 1, std140) uniform PSConst { vec4 c[32]; } pc;")
            L.append("vec4 C(int i) { return pc.c[i]; }")
        else:
            # only the registers this shader can touch (all 256 with relative addressing)
            n = 256 if self.uses_addr else max(self.max_const + 1, 1)
            self.ncon = n
            L.append(f"layout(set = 0, binding = 0, std140) uniform VSConst {{ vec4 c[{n}]; }} vc;")
            # the previous frame's constants of this draw (motion vectors for DLSS)
            L.append(f"layout(set = 0, binding = 11, std140) uniform VSPrev {{ vec4 c[{n}]; }} vcp;")
            L.append("bool g_prev = false;")
            L.append(f"vec4 C(int i) {{ return g_prev ? vcp.c[clamp(i, 0, {n - 1})] : vc.c[clamp(i, 0, {n - 1})]; }}")
        for n, vals in sorted(self.defs.items()):
            L.append(f"const vec4 def_c{n} = vec4({', '.join(repr(float(v)) for v in vals)});")
        L += ["float rcp_(float x) { return x == 0.0 ? 3.0e38 : 1.0 / x; }",
              "float rsq_(float x) { x = abs(x); return x == 0.0 ? 3.0e38 : inversesqrt(x); }",
              "float log_(float x) { x = abs(x); return x == 0.0 ? -3.0e38 : log2(x); }",
              "vec4 logp_(float x) { x = abs(x); if (x == 0.0) return vec4(-3.0e38, 1.0, -3.0e38, 1.0);"
              " float e = floor(log2(x)); return vec4(e, x / exp2(e), log2(x), 1.0); }",
              "vec4 nrm_(vec4 v) { float l = dot(v.xyz, v.xyz); return l == 0.0 ? vec4(0.0) : v * inversesqrt(l); }",
              "vec4 lit_(vec4 s) { float d = max(s.x, 0.0); float p = clamp(s.w, -128.0, 128.0);"
              " return vec4(1.0, d, (s.x > 0.0) ? pow(max(s.y, 0.0), p) : 0.0, 1.0); }"]
        if self.is_ps:
            for s, st in sorted(self.samplers.items()):
                L.append(f"layout(set = 0, binding = {2 + s}) uniform {GLSL_SAMPLER[st]} s{s};")
            for kind, n in sorted(self.ps_inputs):
                loc = n if kind == "v" else 2 + n
                L.append(f"layout(location = {loc}) in vec4 in_{kind}{n};")
            L.append("layout(location = 10) in vec4 in_fog;")
            L.append("layout(push_constant) uniform PK { int alphaFunc; float alphaRef; int fogOn; float pad; vec4 fogColor; } pk;")
            L.append("layout(location = 0) out vec4 out_frag;")
            L += MV_FRAG_DECL
        else:
            for reg, (u, idx) in sorted(self.inputs.items()):
                L.append(f"layout(location = {reg}) in vec4 in_v{reg};")
            for o in sorted(self.outputs):
                if o.startswith("out_d"):
                    L.append(f"layout(location = {int(o[5:])}) out vec4 {o};")
                elif o.startswith("out_t"):
                    L.append(f"layout(location = {2 + int(o[5:])}) out vec4 {o};")
                elif o == "out_fog":
                    pass
        if not self.is_ps:
            L.append("layout(location = 10) out vec4 out_fog;")
            # D3D9 samples pixel centres at integer coordinates: shift by -0.5 px (host supplies hp)
            # rt = (first slot in the RT buffers or -1, first gl_VertexIndex, slot count, texcoord for cut-outs or -1)
            L.append("layout(push_constant) uniform VK { layout(offset = 80) vec4 hp; ivec4 rt; } vk;")
            L.append(RT_VERT_DECL)
            # D3D9 user clip planes (D3DRS_CLIPPLANEENABLE); with shaders they are in clip space
            L.append("layout(set = 0, binding = 10, std140) uniform VSClip { vec4 plane[6]; ivec4 mask; } vclip;")
            L.append("out float gl_ClipDistance[6];")
            L += MV_VERT_DECL
            L.append("vec4 out_pos = vec4(0.0);")
            if "out_psize" in self.outputs:
                L.append("vec4 out_psize = vec4(1.0);")
            # the shader body runs twice when motion vectors are wanted: previous-frame constants first
            L.append("void vs_body() {")
        else:
            L.append("void main() {")
        if not self.is_ps:
            L.append("    out_fog = vec4(1.0);")
        for t in sorted(self.temps):
            L.append(f"    vec4 r{t} = vec4(0.0);")
        if self.is_ps and self.major < 2:
            for t in sorted(self.ps_t_regs):
                L.append(f"    vec4 t{t} = vec4(0.0);")
        if self.uses_addr and not self.is_ps:
            L.append("    ivec4 a0 = ivec4(0);")
        if not self.is_ps:
            L.append("    out_pos = vec4(0.0);")
        else:
            for o in sorted(self.outputs):
                if o.startswith("out_c"):
                    L.append(f"    vec4 {o} = vec4(0.0);")
        L += ["    " + b for b in body if b]
        if self.is_ps:
            L.append("    vec4 col = %s;" % ("r0" if self.major < 2 else "out_c0"))
            L.append("    if (pk.fogOn != 0) col.rgb = mix(pk.fogColor.rgb, col.rgb, clamp(in_fog.x, 0.0, 1.0));")
            L.append("    float a = col.a, ar = pk.alphaRef;")
            L.append("    switch (pk.alphaFunc) { case 1: discard; case 2: if (!(a < ar)) discard; break;"
                     " case 3: if (!(a == ar)) discard; break; case 4: if (!(a <= ar)) discard; break;"
                     " case 5: if (!(a > ar)) discard; break; case 6: if (!(a != ar)) discard; break;"
                     " case 7: if (!(a >= ar)) discard; break; default: break; }")
            L.append("    out_frag = col;")
            L.append(MV_FRAG_STORE)
        else:
            L.append("}")
            L.append("void main() {")
            L.append("    vec4 pp = vec4(0.0);")
            L.append("    if (vk.hp.z != 0.0) { g_prev = true; vs_body(); pp = out_pos; g_prev = false; }")
            L.append("    vs_body();")
            # only after the current frame's vs_body, never the previous one
            L.append(rt_vert_store(sorted(int(o[5:]) for o in self.outputs if o.startswith("out_t"))))
            L.append(MV_VERT_STORE)
            # D3D9 saturates the colour outputs (oD0/oD1) of vs_1_x/2_x before interpolation
            for o in sorted(self.outputs):
                if o.startswith("out_d"):
                    L.append(f"    {o} = clamp({o}, 0.0, 1.0);")
            L.append("    gl_Position = out_pos;")
            L.append("    for (int i = 0; i < 6; i++) gl_ClipDistance[i] = ((vclip.mask.x >> i) & 1) != 0 ? dot(vclip.plane[i], out_pos) : 1.0;")
            L.append("    gl_Position.xy += vk.hp.xy * gl_Position.w;")
            if "out_psize" in self.outputs:
                L.append("    gl_PointSize = out_psize.x;")
        L.append("}")
        if self.is_ps and self.major < 2:
            self.temps.add(0)
            if "    vec4 r0 = vec4(0.0);" not in L:
                L.insert(L.index("void main() {") + 1, "    vec4 r0 = vec4(0.0);")
        meta = {
            "stage": "ps" if self.is_ps else "vs",
            "version": f"{self.major}.{self.minor}",
            "inputs": {str(r): {"usage": u, "index": i} for r, (u, i) in sorted(self.inputs.items())},
            "samplers": {str(s): t for s, t in sorted(self.samplers.items())},
            "max_const": self.max_const,
            "relative_addressing": self.uses_addr,
            "outputs": sorted(self.outputs),
        }
        return "\n".join(L) + "\n", meta


# Motion vectors (DLSS): clip positions with the current and the previous frame's constants;
# hp.zw = pixels per NDC unit (0 = unknown previous position: the host fills in camera motion)
MV_VERT_DECL = ["layout(location = 11) out vec4 out_mvc;", "layout(location = 12) out vec4 out_mvp;",
                "layout(location = 13) flat out vec2 out_mvs;"]
MV_VERT_STORE = "    out_mvc = out_pos; out_mvp = pp; out_mvs = vk.hp.zw;"
# Ray tracing geometry capture (docs/RT_PLAN.md stages 2 and 6): clip-space position of every vertex and,
# for cut-outs (rt.w >= 0), the texture coordinate set rt.w; bounds checked
RT_VERT_DECL = ("layout(set = 0, binding = 12, std430) writeonly buffer RTPos { vec4 v[]; } rtpos;\n"
                "layout(set = 0, binding = 13, std430) writeonly buffer RTUv { vec2 v[]; } rtuv;")


def rt_vert_store(texcoords):
    uv = "".join(f" if (vk.rt.w == {n}) uv = out_t{n}.xy;" for n in texcoords)
    return ("    if (vk.rt.x >= 0) { uint k = uint(gl_VertexIndex - vk.rt.y);\n"
            "        if (k < uint(vk.rt.z)) { uint slot = uint(vk.rt.x) + k;\n"
            "            if (slot < uint(rtpos.v.length())) rtpos.v[slot] = out_pos;\n"
            f"            if (vk.rt.w >= 0 && slot < uint(rtuv.v.length())) {{ vec2 uv = vec2(0.0);{uv} rtuv.v[slot] = uv; }} }} }}")


MV_FRAG_DECL = ["layout(location = 11) in vec4 in_mvc;", "layout(location = 12) in vec4 in_mvp;",
                "layout(location = 13) flat in vec2 in_mvs;", "layout(location = 1) out vec4 out_mv;"]
MV_FRAG_STORE = ("    out_mv = in_mvs.x == 0.0 ? vec4(60000.0) : "
                 "vec4((in_mvp.xy / in_mvp.w - in_mvc.xy / in_mvc.w) * in_mvs, 0.0, 0.0);")


def convert(path, out_dir):
    data = open(path, "rb").read()
    words = list(struct.unpack(f"<{len(data) // 4}I", data))
    tr = Translator(words)
    glsl, meta = tr.emit()
    base = os.path.splitext(os.path.basename(path))[0]
    ext = ".frag" if tr.is_ps else ".vert"
    out = os.path.join(out_dir, base + ext)
    open(out, "w").write(glsl)
    json.dump(meta, open(os.path.join(out_dir, base + ".json"), "w"), indent=1)
    with open(os.path.join(out_dir, base + ".meta"), "w") as m:
        for r, info in meta["inputs"].items():
            m.write(f"in {r} {USAGE.index(info['usage']) if info['usage'] in USAGE else 99} {info['index']}\n")
        for st, t in meta["samplers"].items():
            m.write(f"sampler {st} {t}\n")
        m.write(f"fog {1 if 'out_fog' in meta['outputs'] else 0}\n")
        if not tr.is_ps:
            m.write(f"ncon {tr.ncon}\n")
            m.write(f"tout {sum(1 << int(o[5:]) for o in meta['outputs'] if o.startswith('out_t'))}\n")
        else:
            m.write(f"atex {tr.alpha_samplers()}\n")
            for st, tc in sorted(tr.tex_coord.items()):
                m.write(f"atc {st} {tc}\n")
    return out


def main():
    if sys.argv[1] == "--all":
        src, out_dir = sys.argv[2], sys.argv[3]
        os.makedirs(out_dir, exist_ok=True)
        ok = fail = 0
        for f in sorted(os.listdir(src)):
            if not f.endswith(".bin"):
                continue
            try:
                print(convert(os.path.join(src, f), out_dir))
                ok += 1
            except Unsupported as e:
                print(f"UNSUPPORTED {f}: {e}", file=sys.stderr)
                fail += 1
        print(f"# translated {ok}, unsupported {fail}", file=sys.stderr)
    else:
        out_dir = sys.argv[2] if len(sys.argv) > 2 else "."
        print(convert(sys.argv[1], out_dir))


if __name__ == "__main__":
    main()
