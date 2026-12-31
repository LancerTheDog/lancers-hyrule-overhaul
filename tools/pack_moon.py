#!/usr/bin/env python3
"""Pack a two-material moon GLB (moon with emissive map, teeth) into res/moon/moon.bin.

Usage: pack_moon.py red_eyed_moon.glb res/moon/moon.bin   (needs numpy and Pillow)
Layout: <4I nverts nidx moonSize teethSize>, verts (x y z u v material, f32),
u32 indices sorted back to front along +Z (the face), then RGBA8 mip chains.
"""
import io, json, struct, sys
import numpy as np
from PIL import Image

data = open(sys.argv[1], "rb").read()
n = struct.unpack("<I", data[12:16])[0]
gltf = json.loads(data[20:20 + n])
blob = data[28 + n:]

def view(i):
    v = gltf["bufferViews"][i]
    start = v.get("byteOffset", 0)
    return blob[start:start + v["byteLength"]]

def accessor(i):
    a = gltf["accessors"][i]
    width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}[a["type"]]
    kind = {5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]]
    assert "byteStride" not in gltf["bufferViews"][a["bufferView"]]
    out = np.frombuffer(view(a["bufferView"]), kind, a["count"] * width, a.get("byteOffset", 0))
    return out.reshape(-1, width)

verts, indices, base = [], [], 0
for mesh in gltf["meshes"]:
    for prim in mesh["primitives"]:
        pos = accessor(prim["attributes"]["POSITION"])
        uv = accessor(prim["attributes"]["TEXCOORD_0"])
        mat = np.full((len(pos), 1), prim["material"], "<f4")
        verts.append(np.hstack([pos, uv, mat]).astype("<f4"))
        indices.append(accessor(prim["indices"]).reshape(-1, 3) + base)
        base += len(pos)
verts, tris = np.vstack(verts), np.vstack(indices)
tris = tris[np.argsort(verts[tris, 2].mean(axis=1), kind="stable")]

def image(texture):
    src = gltf["textures"][texture]["source"]
    return Image.open(io.BytesIO(view(gltf["images"][src]["bufferView"]))).convert("RGB")

def mips(img):
    out = b""
    size = img.width
    while size:
        # Channel by channel: resizing RGBA as one image blanks the color wherever alpha is 0.
        bands = [band.resize((size, size), Image.LANCZOS) for band in img.split()]
        out += Image.merge("RGBA", bands).tobytes()
        size //= 2
    return out

mats = gltf["materials"]
size = 1024
moon = np.array(image(mats[0]["pbrMetallicRoughness"]["baseColorTexture"]["index"]).resize((size, size)))
glow = np.array(image(mats[0]["emissiveTexture"]["index"]).resize((size, size)))
# Alpha marks glowing texels; their color comes from the emissive map and ignores lighting.
amount = glow.max(axis=2)
rgb = np.where(amount[..., None] > 24, np.maximum(moon, glow), moon)
moon_img = Image.fromarray(np.dstack([rgb, amount]).astype("uint8"), "RGBA")
teeth_size = 256
teeth_img = image(mats[1]["pbrMetallicRoughness"]["baseColorTexture"]["index"]).resize((teeth_size, teeth_size))
teeth_img = teeth_img.convert("RGBA")
teeth_img.putalpha(0)

with open(sys.argv[2], "wb") as f:
    f.write(struct.pack("<4I", len(verts), tris.size, size, teeth_size))
    f.write(verts.tobytes())
    f.write(tris.astype("<u4").tobytes())
    f.write(mips(moon_img))
    f.write(mips(teeth_img))
print(f"{len(verts)} verts, {len(tris)} triangles")
