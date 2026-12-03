#!/usr/bin/env python3
"""Convert Ex Machina / Hard Truck Apocalypse .gam models to glTF 2.0 (.glb).

usage: gam2gltf.py <in.gam> <out.glb> [--state N] [--all-states] [--tex-dir DIR]

Format notes (reverse engineered, see docs/formats/gam.md):
  container 'ecbnt,t' (tools/ecbnt.py)
  chunk 0x2  nodes, 136 B each: char name[40]; i32 parent (-6666 = none);
             f32 pos[3]; f32 quat[4] (x,y,z,w); f32 inv_world[16] (row-major, D3D)
  chunk 0x4  meshes, then f32 bbox_min[3], bbox_max[3] for the whole model
             mesh: char name[40]; u32 kind; u32 node; u32 unk; u32 material;
                   u32 stride; u32 vfmt; u32 nverts; u32 ntris;
                   vertices: frames * nverts * stride  (frames: kind 4 -> 1, kind 1 -> 2, kind 2 -> N)
                   u16 indices[ntris*3]
  chunk 0xF  u32 version; materials until end:
             f32 colors[17]; u32 ntex; char shader[100]; ntex * char texture[48]
  vertex formats (vfmt -> layout): 7 XYZNT1, 8 XYZNCT1, 9 XYZNCT2, 10 XYZNT2, 11 XYZNT3, 15 XYZNT1T
"""
import argparse
import os
import struct
import sys

import numpy as np
import pygltflib as g

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ecbnt  # noqa: E402

NO_PARENT = -6666

# vfmt -> (stride, has_color, uv_sets, has_tangent)
VFMT = {
    7: (32, False, 1, False),
    8: (36, True, 1, False),
    9: (44, True, 2, False),
    10: (40, False, 2, False),
    11: (48, False, 3, False),
    15: (48, False, 1, True),
}


def cstr(b):
    return b.split(b"\0", 1)[0].decode("cp1251", errors="replace")


def parse_nodes(data):
    nodes = []
    for i in range(len(data) // 136):
        r = data[i * 136:(i + 1) * 136]
        parent, = struct.unpack_from("<i", r, 40)
        pos = struct.unpack_from("<3f", r, 44)
        quat = struct.unpack_from("<4f", r, 56)
        inv = np.array(struct.unpack_from("<16f", r, 72), dtype=np.float64).reshape(4, 4)
        nodes.append({"name": cstr(r[:40]), "parent": parent, "pos": pos, "quat": quat, "inv": inv})
    return nodes


def _plausible_name(b, o):
    n = b[o:o + 40].split(b"\0")[0]
    return len(b) >= o + 72 and 0 < len(n) < 40 and all(32 < x < 127 for x in n)


def parse_meshes(data):
    meshes = []
    end = len(data) - 24
    bbox = struct.unpack_from("<6f", data, end) if end >= 0 else None
    o = 0
    while o < end:
        kind, node, unk, mat, stride, vfmt, nv, nt = struct.unpack_from("<8I", data, o + 40)
        if stride == 0 or nv == 0 or stride > 256:
            raise ValueError(f"bad mesh header at {o}")
        frames = None
        for k in range(1, 128):
            e = o + 72 + k * stride * nv + nt * 6
            if e == end or (e < end and _plausible_name(data, e)):
                frames = k
                break
            if e > end:
                break
        if frames is None:
            raise ValueError(f"cannot size mesh at {o} (kind={kind}, nv={nv}, nt={nt})")
        vstart = o + 72
        verts = data[vstart:vstart + stride * nv]  # first frame only
        istart = vstart + frames * stride * nv
        idx = np.frombuffer(data, dtype="<u2", count=nt * 3, offset=istart).copy()
        meshes.append({"name": cstr(data[o:o + 40]), "kind": kind, "node": node, "unk": unk, "mat": mat,
                       "stride": stride, "vfmt": vfmt, "nv": nv, "frames": frames,
                       "verts": verts, "idx": idx})
        o = istart + nt * 6
    return meshes, bbox


def parse_materials(data):
    mats = []
    o = 4
    while o + 172 <= len(data):
        colors = struct.unpack_from("<17f", data, o)
        ntex, = struct.unpack_from("<I", data, o + 68)
        shader = cstr(data[o + 72:o + 172])
        texs = [cstr(data[o + 172 + 48 * i:o + 220 + 48 * i]) for i in range(ntex)]
        mats.append({"colors": colors, "shader": shader, "textures": texs})
        o += 172 + 48 * ntex
    return mats


def decode_vertices(m):
    stride, vfmt, nv = m["stride"], m["vfmt"], m["nv"]
    lay = VFMT.get(vfmt)
    raw = np.frombuffer(m["verts"], dtype=np.uint8).reshape(nv, stride)
    f = raw.view("<f4").reshape(nv, stride // 4) if stride % 4 == 0 else None
    pos = f[:, 0:3].astype(np.float32)
    out = {"pos": pos}
    if lay is None:  # unknown layout: positions only
        return out
    _, has_col, nuv, _ = lay
    out["nrm"] = f[:, 3:6].astype(np.float32)
    col = 6
    if has_col:
        out["col"] = raw[:, 24:28].copy()  # D3DCOLOR BGRA
        col = 7
    out["uv"] = f[:, col:col + 2].astype(np.float32)
    return out


def node_matrix(n):
    """Local transform as glTF column-major 4x4 from pos + quaternion."""
    x, y, z, w = n["quat"]
    return n["pos"], (x, y, z, w)


_TEX_INDEX = None


def find_texture(name, model_path, data_root):
    """Resolve a texture name: model dir first, then anywhere under data/."""
    global _TEX_INDEX
    cand = os.path.join(os.path.dirname(model_path), name)
    if os.path.exists(cand):
        return cand
    if _TEX_INDEX is None:
        _TEX_INDEX = {}
        for r, _, fs in os.walk(data_root):
            for f in fs:
                _TEX_INDEX.setdefault(f.lower(), os.path.join(r, f))
    return _TEX_INDEX.get(name.lower())


def export_png(dds_path, out_dir):
    from PIL import Image
    os.makedirs(out_dir, exist_ok=True)
    dst = os.path.join(out_dir, os.path.splitext(os.path.basename(dds_path))[0] + ".png")
    if not os.path.exists(dst):
        Image.open(dds_path).save(dst)
    return dst


def data_root_of(path):
    p = os.path.abspath(path)
    while p != "/" and os.path.basename(p).lower() != "data":
        p = os.path.dirname(p)
    return p if p != "/" else os.path.dirname(os.path.abspath(path))


def convert(path, out, state="1", all_states=False, tex_dir=None):
    _, chunks = ecbnt.read(path)
    ch = {c.type: c.data for c in chunks}
    nodes = parse_nodes(ch.get(2, b""))
    meshes, bbox = parse_meshes(ch[4]) if len(ch.get(4, b"")) >= 72 else ([], None)
    mats = parse_materials(ch.get(0xF, b""))

    def keep(name):
        if all_states:
            return True
        base, _, suf = name.rpartition("_")
        return not (base and suf.isdigit()) or suf == state

    gl = g.GLTF2(asset=g.Asset(generator="hta-re gam2gltf"))
    blob = bytearray()

    def add_view(arr, target=None):
        nonlocal blob
        while len(blob) % 4:
            blob += b"\0"
        off = len(blob)
        b = arr.tobytes()
        blob += b
        gl.bufferViews.append(g.BufferView(buffer=0, byteOffset=off, byteLength=len(b), target=target))
        return len(gl.bufferViews) - 1

    def add_acc(arr, ctype, typ, target=None, minmax=False, normalized=False):
        v = add_view(arr, target)
        acc = g.Accessor(bufferView=v, componentType=ctype, count=len(arr), type=typ, normalized=normalized or None)
        if minmax:
            acc.min = arr.min(axis=0).tolist()
            acc.max = arr.max(axis=0).tolist()
        gl.accessors.append(acc)
        return len(gl.accessors) - 1

    # materials
    tex_index = {}
    for m in mats:
        pbr = g.PbrMetallicRoughness(baseColorFactor=[*m["colors"][0:3], 1.0], metallicFactor=0.0, roughnessFactor=0.9)
        if m["textures"]:
            t = m["textures"][0]
            if t not in tex_index:
                uri = t
                src = find_texture(t, path, data_root_of(path))
                if src and tex_dir is not None:
                    png = export_png(src, os.path.join(os.path.dirname(os.path.abspath(out)), tex_dir))
                    uri = os.path.relpath(png, os.path.dirname(os.path.abspath(out)))
                gl.images.append(g.Image(uri=uri.replace(os.sep, "/")))
                gl.textures.append(g.Texture(source=len(gl.images) - 1))
                tex_index[t] = len(gl.textures) - 1
            pbr.baseColorTexture = g.TextureInfo(index=tex_index[t])
            pbr.baseColorFactor = [1, 1, 1, 1]
        gl.materials.append(g.Material(name=m["shader"], pbrMetallicRoughness=pbr, doubleSided=True))

    # Vertices are stored in model space; node pos/quat/inv form the bind pose used
    # only for animating parts. So mesh nodes get identity transforms, and other
    # nodes (LP_* locators: exhausts, lights, mount points) are exported as empties
    # placed at their world position (inverse of the stored inverse-world matrix).
    for i, n in enumerate(nodes):
        node = g.Node(name=n["name"])
        try:
            world = np.linalg.inv(n["inv"])  # row-vector (D3D) convention: translation in last row
            node.translation = [float(x) for x in world[3, :3]]
        except np.linalg.LinAlgError:
            pass
        gl.nodes.append(node)

    by_node = {}
    for m in meshes:
        by_node.setdefault(m["node"], []).append(m)
    for ni, ms in by_node.items():
        prims = []
        for m in ms:
            vd = decode_vertices(m)
            attrs = g.Attributes(POSITION=add_acc(vd["pos"], g.FLOAT, g.VEC3, g.ARRAY_BUFFER, minmax=True))
            if "nrm" in vd:
                nrm = vd["nrm"]
                ln = np.linalg.norm(nrm, axis=1, keepdims=True)
                nrm = np.where(ln > 1e-6, nrm / np.maximum(ln, 1e-6), [0, 1, 0]).astype(np.float32)
                attrs.NORMAL = add_acc(nrm, g.FLOAT, g.VEC3, g.ARRAY_BUFFER)
            if "uv" in vd:
                attrs.TEXCOORD_0 = add_acc(vd["uv"], g.FLOAT, g.VEC2, g.ARRAY_BUFFER)
            idx = m["idx"].astype(np.uint16)
            if len(idx) == 0 or idx.max() >= m["nv"]:
                continue
            prims.append(g.Primitive(attributes=attrs,
                                     indices=add_acc(idx, g.UNSIGNED_SHORT, g.SCALAR, g.ELEMENT_ARRAY_BUFFER),
                                     material=m["mat"] if m["mat"] < len(mats) else None))
        if prims and 0 <= ni < len(nodes):
            gl.meshes.append(g.Mesh(name=nodes[ni]["name"], primitives=prims))
            gl.nodes[ni].mesh = len(gl.meshes) - 1
            gl.nodes[ni].translation = None  # model-space vertices

    # flat scene: every node at root; damage states filtered by name suffix,
    # and a locator inherits the state of its parent chain
    def state_ok(i):
        seen = set()
        while 0 <= i < len(nodes) and i not in seen:
            seen.add(i)
            if not keep(nodes[i]["name"]):
                return False
            i = nodes[i]["parent"]
        return True

    roots = [i for i in range(len(nodes)) if state_ok(i)]
    gl.scenes.append(g.Scene(nodes=roots))
    gl.scene = 0
    gl.buffers.append(g.Buffer(byteLength=len(blob)))
    gl.set_binary_blob(bytes(blob))
    gl.save_binary(out)
    return {"nodes": len(nodes), "meshes": len(meshes), "materials": len(mats), "roots": len(roots), "bbox": bbox}


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--state", default="1")
    ap.add_argument("--all-states", action="store_true")
    ap.add_argument("--tex-dir")
    a = ap.parse_args()
    print(convert(a.inp, a.out, a.state, a.all_states, a.tex_dir))
