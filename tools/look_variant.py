#!/usr/bin/env python3
"""Patch a translated pixel shader (tools/dxso2glsl.py output) so that its colour is multiplied by the
relief factor of vk/host/look_relief.glsl (docs/LOOK_PLAN.md, L1).
usage: look_variant.py in.frag <texcoord set> out.frag"""
import re, sys
src = open(sys.argv[1]).read()
tc = int(sys.argv[2])
if "in_t%d" % tc not in src:
    sys.exit("no in_t%d" % tc)
src, n = re.subn(r"^(\s*vec4 col = [^;]+;)\s*$", r"\1\n    col.rgb *= look_relief(in_t%d.xy);" % tc, src, count=1, flags=re.M)
if n != 1:
    sys.exit("no colour line")
src = src.replace("#version 450\n", '#version 450\n#extension GL_GOOGLE_include_directive : require\n', 1)
# the helper goes after the declarations main() uses: before main
src = src.replace("void main() {", '#include "look_relief.glsl"\nvoid main() {', 1)
open(sys.argv[3], "w").write(src)
