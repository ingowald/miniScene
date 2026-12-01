# ======================================================================== #
# Copyright 2018-2026 Ingo Wald                                            #
#                                                                          #
# Licensed under the Apache License, Version 2.0 (the "License");          #
# you may not use this file except in compliance with the License.         #
# You may obtain a copy of the License at                                  #
#                                                                          #
#     http://www.apache.org/licenses/LICENSE-2.0                           #
#                                                                          #
# Unless required by applicable law or agreed to in writing, software      #
# distributed under the License is distributed on an "AS IS" BASIS,        #
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. #
# See the License for the specific language governing permissions and      #
# limitations under the License.                                           #
# ======================================================================== #

"""blend2mini - imports Blender (.blend) files into miniScene's .mini format.

This runs inside Blender (it uses Blender's own python API to evaluate the
scene, so modifiers, geometry nodes, collection/particle instancing etc all
get handled by Blender itself):

    blender -b scene.blend --python blend2mini.py -- -o scene.mini [options]

or, with the 'bpy' python module installed (pip install bpy):

    python3 blend2mini.py scene.blend -o scene.mini [options]

Options:
    -o <file.mini>      output file (required)
    --y-up              convert from blender's Z-up to a Y-up coordinate system
    --viewport          use viewport settings (subdivision levels, visibility)
                        instead of the default render settings
    --no-textures       do not export any textures
    --no-lights         do not export any light sources

What gets exported:
  - all visible mesh-like objects (meshes, curves, text, metaballs, ...),
    after modifiers; objects that share the same evaluated geometry (linked
    duplicates, collection instances, particle and geometry-node instances)
    become one mini::Object with multiple instances
  - materials as ANARIMaterials, converted from Principled BSDF node setups
    (both the blender 3.x and 4.x+ socket names); Glass, Diffuse, and Emission
    shaders are handled as well. Image textures get picked up if they are
    directly connected to a principled input, through a 'Separate Color'
    node (packed, gltf-style metallic/roughness maps; the selected channel
    gets extracted into its own texture), or, for normals, through a
    'Normal Map' node
  - sun lights (as mini::DirLight), rectangular and square area lights (as
    mini::QuadLight), and an equirectangular world environment texture (as
    mini::EnvMapLight). Point and spot lights are not supported by the
    miniScene format and are skipped.

The .mini file writer (MiniWriter) does not depend on bpy, and mirrors
Scene::save() in miniScene/Scene.cpp - if that format changes, this file
has to change with it.
"""

import os
import struct
import sys

import numpy as np

# ==================================================================
# miniScene data model and .mini file writer (no bpy dependency)
# ==================================================================

MINI_FORMAT_VERSION = 12
MINI_MAGIC = 4321000000 + MINI_FORMAT_VERSION

# MaterialTag in Scene.cpp
MATERIAL_TAG_ANARI = 10

# ANARIMaterial::AlphaMode
AM_BLEND, AM_MASK, AM_OPAQUE = 0, 1, 2

# Texture::Format / Texture::FilterMode
TEX_FLOAT4 = 2
TEX_RGBA_UINT8 = 4
FILTER_BILINEAR, FILTER_NEAREST = 0, 1


class Texture:
    """mirrors mini::Texture. 'data' is a numpy array of either float32
    (format FLOAT4) or uint8 (format RGBA_UINT8), with shape
    (height, width, 4), and row 0 being the *bottom* row of the image"""

    def __init__(self, data, filter_mode=FILTER_BILINEAR):
        data = np.ascontiguousarray(data)
        assert data.ndim == 3 and data.shape[2] == 4
        if data.dtype == np.float32:
            self.format = TEX_FLOAT4
        elif data.dtype == np.uint8:
            self.format = TEX_RGBA_UINT8
        else:
            raise ValueError("unsupported texture dtype %s" % data.dtype)
        self.data = data
        self.filter_mode = filter_mode

    @property
    def size(self):
        return (self.data.shape[1], self.data.shape[0])


class ANARIMaterial:
    """mirrors mini::ANARIMaterial; texture fields are Texture objects or
    None. Defaults follow the ANARI 'physicallyBased' material."""

    def __init__(self):
        self.baseColor = (1.0, 1.0, 1.0)
        self.baseColor_texture = None
        self.opacity = 1.0
        self.opacity_texture = None
        self.metallic = 0.0
        self.metallic_texture = None
        self.roughness = 0.5
        self.roughness_texture = None
        self.normal_texture = None
        self.emissive = (0.0, 0.0, 0.0)
        self.emissive_texture = None
        self.occlusion_texture = None
        self.alphaMode = AM_OPAQUE
        self.alphaCutoff = 0.5
        self.specular = 1.0
        self.specular_texture = None
        self.specularColor = (1.0, 1.0, 1.0)
        self.specularColor_texture = None
        self.clearcoat = 0.0
        self.clearcoat_texture = None
        self.clearcoatRoughness = 0.0
        self.clearcoatRoughness_texture = None
        self.clearcoatNormal_texture = None
        self.transmission = 0.0
        self.transmission_texture = None
        self.ior = 1.5
        self.ior_texture = None
        self.thickness = 0.0
        self.thickness_texture = None
        self.attenuationDistance = float("inf")
        self.attenuationColor = (1.0, 1.0, 1.0)
        self.attenuationColor_texture = None
        self.sheenColor = (0.0, 0.0, 0.0)
        self.sheenColor_texture = None
        self.sheenRoughness = 0.0
        self.sheenRoughness_texture = None
        self.iridescence = 0.0
        self.iridescence_texture = None
        self.iridescenceIor = 1.3
        self.iridescenceIor_texture = None
        self.iridescenceThickness = 0.0
        self.iridescenceThickness_texture = None

    # (kind, name) in the exact order of ANARIMaterial::write()
    LAYOUT = [
        ("3f", "baseColor"), ("tex", "baseColor_texture"),
        ("f", "opacity"), ("tex", "opacity_texture"),
        ("f", "metallic"), ("tex", "metallic_texture"),
        ("f", "roughness"), ("tex", "roughness_texture"),
        ("tex", "normal_texture"),
        ("3f", "emissive"), ("tex", "emissive_texture"),
        ("tex", "occlusion_texture"),
        ("i", "alphaMode"),
        ("f", "alphaCutoff"),
        ("f", "specular"), ("tex", "specular_texture"),
        ("3f", "specularColor"), ("tex", "specularColor_texture"),
        ("f", "clearcoat"), ("tex", "clearcoat_texture"),
        ("f", "clearcoatRoughness"), ("tex", "clearcoatRoughness_texture"),
        ("tex", "clearcoatNormal_texture"),
        ("f", "transmission"), ("tex", "transmission_texture"),
        ("f", "ior"), ("tex", "ior_texture"),
        ("f", "thickness"), ("tex", "thickness_texture"),
        ("f", "attenuationDistance"),
        ("3f", "attenuationColor"), ("tex", "attenuationColor_texture"),
        ("3f", "sheenColor"), ("tex", "sheenColor_texture"),
        ("f", "sheenRoughness"), ("tex", "sheenRoughness_texture"),
        ("f", "iridescence"), ("tex", "iridescence_texture"),
        ("f", "iridescenceIor"), ("tex", "iridescenceIor_texture"),
        ("f", "iridescenceThickness"), ("tex", "iridescenceThickness_texture"),
    ]

    def textures(self):
        return [getattr(self, name) for kind, name in self.LAYOUT if kind == "tex"]


class Mesh:
    """mirrors mini::Mesh; vertices/normals are float32 (N,3) arrays,
    texcoords a float32 (N,2) array, indices an int32 (M,3) array.
    normals and texcoords may be None."""

    def __init__(self, vertices, indices, material, normals=None, texcoords=None):
        self.vertices = vertices
        self.indices = indices
        self.normals = normals
        self.texcoords = texcoords
        self.material = material


class Object:
    def __init__(self, meshes):
        self.meshes = meshes


class Instance:
    """xfm is a 4x4 (row-major, column-vector convention, like blender's
    Matrix) affine transform"""

    def __init__(self, obj, xfm):
        self.object = obj
        self.xfm = np.asarray(xfm, dtype=np.float64)


class Scene:
    def __init__(self):
        self.instances = []
        # each a dict with keys corner, edge0, edge1, emission
        self.quadLights = []
        # each a dict with keys direction, radiance
        self.dirLights = []
        # (Texture, 4x4 transform) or None
        self.envMapLight = None


def _affine3f_bytes(m):
    """mini::affine3f is {vec3f vx,vy,vz; vec3f p}: the three columns of
    the linear part, then the translation"""
    m = np.asarray(m, dtype=np.float64)
    cols = [m[0:3, 0], m[0:3, 1], m[0:3, 2], m[0:3, 3]]
    return np.concatenate(cols).astype("<f4").tobytes()


class MiniWriter:
    """writes a Scene into a .mini file, in the same layout as
    mini::Scene::save()"""

    def __init__(self, f):
        self.f = f

    def size_t(self, v):
        self.f.write(struct.pack("<Q", v))

    def int(self, v):
        self.f.write(struct.pack("<i", v))

    def float(self, v):
        self.f.write(struct.pack("<f", v))

    def vec3f(self, v):
        self.f.write(struct.pack("<3f", *v))

    def array(self, a, dtype):
        """writes a std::vector: element count, then raw data"""
        if a is None:
            self.size_t(0)
            return
        a = np.ascontiguousarray(a, dtype=dtype)
        self.size_t(len(a))
        self.f.write(a.tobytes())

    def texture_data(self, tex):
        self.f.write(struct.pack("<2i", *tex.size))
        self.f.write(struct.pack("<HH", tex.format, tex.filter_mode))
        raw = tex.data.astype("<f4" if tex.format == TEX_FLOAT4 else "u1").tobytes()
        self.size_t(len(raw))
        self.f.write(raw)

    def write(self, scene):
        # serialize, in the same order as SerializedScene: texture 0 is
        # always the null texture
        objects, materials, textures = [], [], [None]
        object_ids, material_ids, texture_ids = {}, {}, {id(None): 0}
        for inst in scene.instances:
            if id(inst.object) in object_ids:
                continue
            object_ids[id(inst.object)] = len(objects)
            objects.append(inst.object)
            for mesh in inst.object.meshes:
                mat = mesh.material
                if id(mat) in material_ids:
                    continue
                material_ids[id(mat)] = len(materials)
                materials.append(mat)
                for tex in mat.textures():
                    if id(tex) not in texture_ids:
                        texture_ids[id(tex)] = len(textures)
                        textures.append(tex)

        self.size_t(MINI_MAGIC)

        # textures
        self.size_t(len(textures))
        for tex in textures:
            if tex is None:
                self.int(0)
            else:
                self.int(1)
                self.texture_data(tex)

        # lights
        self.size_t(len(scene.quadLights))
        for ql in scene.quadLights:
            corner, e0, e1 = (np.asarray(ql[k], dtype=np.float64)
                              for k in ("corner", "edge0", "edge1"))
            n = np.cross(e0, e1)
            area = float(np.linalg.norm(n))
            n = n / area if area > 0 else n
            self.vec3f(corner)
            self.vec3f(e0)
            self.vec3f(e1)
            self.vec3f(ql["emission"])
            self.vec3f(n)
            self.float(area)
        self.size_t(len(scene.dirLights))
        for dl in scene.dirLights:
            self.vec3f(dl["direction"])
            self.vec3f(dl["radiance"])
        if scene.envMapLight:
            tex, xfm = scene.envMapLight
            self.int(1)
            self.f.write(_affine3f_bytes(xfm))
            self.texture_data(tex)
        else:
            self.int(0)

        # materials
        self.size_t(len(materials))
        for mat in materials:
            self.int(MATERIAL_TAG_ANARI)
            for kind, name in ANARIMaterial.LAYOUT:
                v = getattr(mat, name)
                if kind == "tex":
                    self.int(texture_ids[id(v)])
                elif kind == "3f":
                    self.vec3f(v)
                elif kind == "f":
                    self.float(v)
                else:
                    self.int(v)

        # objects and meshes
        self.size_t(len(objects))
        for obj in objects:
            self.size_t(len(obj.meshes))
            for mesh in obj.meshes:
                self.int(1)
                self.array(mesh.indices, "<i4")
                self.array(mesh.vertices, "<f4")
                self.array(mesh.normals, "<f4")
                self.array(mesh.texcoords, "<f4")
                self.int(material_ids[id(mesh.material)])

        # instances
        self.size_t(len(scene.instances))
        for inst in scene.instances:
            self.int(1)
            self.f.write(_affine3f_bytes(inst.xfm))
            self.int(object_ids[id(inst.object)])

        self.size_t(MINI_MAGIC)


def save_mini(scene, file_name):
    with open(file_name, "wb") as f:
        MiniWriter(f).write(scene)


# ==================================================================
# blender scene conversion (everything below needs bpy)
# ==================================================================

# converts blender's Z-up into Y-up: (x,y,z) -> (x,z,-y)
Z_UP_TO_Y_UP = np.array([[1, 0, 0, 0],
                         [0, 0, 1, 0],
                         [0, -1, 0, 0],
                         [0, 0, 0, 1]], dtype=np.float64)


def warn(msg):
    print("#blend2mini: WARNING: " + msg)


def info(msg):
    print("#blend2mini: " + msg)


def _input(node, *names):
    """returns the first input socket of the given names; blender renamed
    many principled BSDF sockets in 4.0, so we look up both variants"""
    for name in names:
        sock = node.inputs.get(name)
        if sock is not None:
            return sock
    return None


def _linked_node(sock, skip_reroutes=True):
    if sock is None or not sock.is_linked:
        return None, None
    link = sock.links[0]
    node, out = link.from_node, link.from_socket
    while skip_reroutes and node.type == "REROUTE" and node.inputs[0].is_linked:
        link = node.inputs[0].links[0]
        node, out = link.from_node, link.from_socket
    return node, out


class BlendConverter:

    def __init__(self, y_up=False, use_textures=True, use_lights=True):
        import bpy
        self.bpy = bpy
        self.y_up = y_up
        self.use_textures = use_textures
        self.use_lights = use_lights
        self.textures = {}   # image pointer -> Texture or None
        self.materials = {}  # material pointer -> ANARIMaterial
        self.objects = {}    # geometry key -> Object
        self.default_material = ANARIMaterial()
        self.default_material.baseColor = (0.8, 0.8, 0.8)

    def world(self, m):
        m = np.array(m, dtype=np.float64)
        return Z_UP_TO_Y_UP @ m if self.y_up else m

    # ------------------------------------------------------------------
    # textures
    # ------------------------------------------------------------------
    def texture(self, image_node):
        if not self.use_textures or image_node is None or image_node.type != "TEX_IMAGE":
            return None
        image = image_node.image
        if image is None:
            return None
        key = image.as_pointer()
        if key in self.textures:
            return self.textures[key]

        tex = None
        try:
            w, h = image.size
            if w == 0 or h == 0:
                image.reload()
                w, h = image.size
            if w == 0 or h == 0:
                warn("could not load image '%s' (%s)" % (image.name, image.filepath))
            else:
                # blender's pixels are bottom-row first, RGBA, as floats;
                # for 8-bit images these are the raw (unconverted) values
                pixels = np.empty(w * h * 4, dtype=np.float32)
                image.pixels.foreach_get(pixels)
                pixels = pixels.reshape(h, w, 4)
                if image.is_float:
                    data = pixels
                else:
                    data = (np.clip(pixels, 0.0, 1.0) * 255.0 + 0.5).astype(np.uint8)
                nearest = getattr(image_node, "interpolation", "Linear") == "Closest"
                tex = Texture(data, FILTER_NEAREST if nearest else FILTER_BILINEAR)
                info("texture '%s': %ix%i%s" % (image.name, w, h,
                                                " (float)" if image.is_float else ""))
        except Exception as e:  # missing files etc shouldn't abort the export
            warn("could not read image '%s': %s" % (image.name, e))
        self.textures[key] = tex
        return tex

    def channel_texture(self, image_node, channel):
        """a texture holding only the given channel (0..2) of the image,
        replicated into r, g, and b; used for packed textures such as
        gltf-style occlusion/roughness/metallic maps, since mini
        textures have no way of selecting a channel"""
        src = self.texture(image_node)
        if src is None:
            return None
        key = (image_node.image.as_pointer(), channel)
        if key not in self.textures:
            data = src.data.copy()
            data[:, :, 0:3] = src.data[:, :, channel:channel + 1]
            data[:, :, 3] = 1.0 if data.dtype == np.float32 else 255
            self.textures[key] = Texture(data, src.filter_mode)
        return self.textures[key]

    def socket_texture(self, sock):
        """texture linked into the given socket (or None): either an
        image texture node directly, or one channel of an image texture
        going through a 'Separate Color'/'Separate RGB' node"""
        node, out = _linked_node(sock)
        if node is None:
            return None
        if node.type in ("SEPARATE_COLOR", "SEPRGB"):
            mode = getattr(node, "mode", "RGB")
            if mode != "RGB":
                warn("separate color in %s mode is not supported" % mode)
                return None
            channel = {"Red": 0, "R": 0, "Green": 1, "G": 1, "Blue": 2, "B": 2}.get(out.name)
            img, _ = _linked_node(node.inputs[0])
            if channel is None or img is None or img.type != "TEX_IMAGE":
                return None
            return self.channel_texture(img, channel)
        return self.texture(node)

    # ------------------------------------------------------------------
    # materials
    # ------------------------------------------------------------------
    def material(self, bmat):
        if bmat is None:
            return self.default_material
        bmat = bmat.original
        key = bmat.as_pointer()
        if key not in self.materials:
            self.materials[key] = self.convert_material(bmat)
        return self.materials[key]

    def surface_shader(self, bmat):
        if not bmat.use_nodes or bmat.node_tree is None:
            return None
        outputs = [n for n in bmat.node_tree.nodes if n.type == "OUTPUT_MATERIAL"]
        if not outputs:
            return None
        out = next((n for n in outputs if n.is_active_output), outputs[0])
        node, _ = _linked_node(out.inputs.get("Surface"))
        return node

    def convert_material(self, bmat):
        mat = ANARIMaterial()
        # viewport display settings as fallback for non-node materials
        mat.baseColor = tuple(bmat.diffuse_color[:3])
        mat.metallic = float(bmat.metallic)
        mat.roughness = float(bmat.roughness)

        shader = self.surface_shader(bmat)
        if shader is None:
            pass
        elif shader.type == "BSDF_PRINCIPLED":
            self.convert_principled(shader, mat)
        elif shader.type == "BSDF_GLASS":
            mat.baseColor = tuple(shader.inputs["Color"].default_value[:3])
            mat.baseColor_texture = self.socket_texture(shader.inputs["Color"])
            mat.roughness = float(shader.inputs["Roughness"].default_value)
            mat.ior = float(shader.inputs["IOR"].default_value)
            mat.metallic = 0.0
            mat.transmission = 1.0
        elif shader.type == "BSDF_DIFFUSE":
            mat.baseColor = tuple(shader.inputs["Color"].default_value[:3])
            mat.baseColor_texture = self.socket_texture(shader.inputs["Color"])
            mat.roughness = 1.0
            mat.metallic = 0.0
            mat.specular = 0.0
        elif shader.type == "EMISSION":
            color = shader.inputs["Color"].default_value[:3]
            strength = float(shader.inputs["Strength"].default_value)
            mat.baseColor = (0.0, 0.0, 0.0)
            mat.emissive = tuple(c * strength for c in color)
            mat.emissive_texture = self.socket_texture(shader.inputs["Color"])
            mat.metallic = 0.0
            mat.specular = 0.0
        else:
            warn("material '%s': unsupported surface shader '%s', using viewport "
                 "display color instead" % (bmat.name, shader.type))

        self.convert_alpha_mode(bmat, mat)
        return mat

    def convert_principled(self, node, mat):
        def value(*names, default=0.0):
            sock = _input(node, *names)
            return default if sock is None else sock.default_value

        def color(*names, default=(0.0, 0.0, 0.0)):
            sock = _input(node, *names)
            return default if sock is None else tuple(sock.default_value[:3])

        def tex(*names):
            return self.socket_texture(_input(node, *names))

        base = color("Base Color", default=(0.8, 0.8, 0.8))
        mat.baseColor = base
        mat.baseColor_texture = tex("Base Color")

        mat.metallic = float(value("Metallic"))
        mat.metallic_texture = tex("Metallic")
        mat.roughness = float(value("Roughness", default=0.5))
        mat.roughness_texture = tex("Roughness")
        mat.ior = float(value("IOR", default=1.5))

        # specular: blender's default of 0.5 corresponds to the 'standard'
        # F0 of the given IOR, ie, to ANARI's specular=1
        spec = float(value("Specular IOR Level", "Specular", default=0.5))
        mat.specular = min(1.0, 2.0 * spec)
        mat.specular_texture = tex("Specular IOR Level", "Specular")
        tint = _input(node, "Specular Tint")
        if tint is not None and tint.type == "RGBA":
            # 4.x: tint is a color
            mat.specularColor = tuple(tint.default_value[:3])
        elif tint is not None:
            # 3.x: tint is a [0,1] blend between white and base color
            t = float(tint.default_value)
            mat.specularColor = tuple((1.0 - t) + t * c for c in base)

        mat.transmission = float(value("Transmission Weight", "Transmission"))
        mat.transmission_texture = tex("Transmission Weight", "Transmission")

        mat.clearcoat = float(value("Coat Weight", "Clearcoat"))
        mat.clearcoat_texture = tex("Coat Weight", "Clearcoat")
        mat.clearcoatRoughness = float(value("Coat Roughness", "Clearcoat Roughness",
                                             default=0.03))
        mat.clearcoatRoughness_texture = tex("Coat Roughness", "Clearcoat Roughness")

        sheen = float(value("Sheen Weight", "Sheen"))
        sheen_tint = _input(node, "Sheen Tint")
        if sheen_tint is not None and sheen_tint.type == "RGBA":
            sheen_color = tuple(sheen_tint.default_value[:3])
        else:
            t = float(sheen_tint.default_value) if sheen_tint is not None else 0.5
            sheen_color = tuple((1.0 - t) + t * c for c in base)
        mat.sheenColor = tuple(sheen * c for c in sheen_color)
        mat.sheenRoughness = float(value("Sheen Roughness", default=0.5))

        if sheen == 0.0 and mat.clearcoat == 0.0 and float(value("Subsurface Weight",
                                                                 "Subsurface")) > 0.0:
            warn("subsurface scattering is not supported; ignoring it")

        # emission; in 3.x the default emission color is black with
        # strength 1, in 4.x it's white with strength 0
        emission = color("Emission Color", "Emission")
        strength = float(value("Emission Strength", default=1.0))
        mat.emissive = tuple(c * strength for c in emission)
        mat.emissive_texture = tex("Emission Color", "Emission")
        if mat.emissive_texture is not None and strength > 0.0 and max(emission) == 0.0:
            mat.emissive = (strength, strength, strength)

        mat.opacity = float(value("Alpha", default=1.0))
        alpha_node, alpha_out = _linked_node(_input(node, "Alpha"))
        if alpha_node is not None and alpha_node.type == "TEX_IMAGE":
            mat.opacity_texture = self.texture(alpha_node)
            if alpha_out.name != "Alpha":
                warn("alpha is driven by an image's color, not its alpha channel")

        # normal map: principled 'Normal' <- 'Normal Map' node <- image
        nm_node, _ = _linked_node(_input(node, "Normal"))
        if nm_node is not None and nm_node.type == "NORMAL_MAP":
            if nm_node.space != "TANGENT":
                warn("only tangent-space normal maps are supported")
            mat.normal_texture = self.socket_texture(nm_node.inputs.get("Color"))
        elif nm_node is not None and nm_node.type == "BUMP":
            warn("bump maps are not supported; ignoring")

    def convert_alpha_mode(self, bmat, mat):
        method = getattr(bmat, "blend_method", "OPAQUE")
        render_method = getattr(bmat, "surface_render_method", None)
        has_alpha = mat.opacity < 1.0 or mat.opacity_texture is not None
        if method == "CLIP":
            mat.alphaMode = AM_MASK
            mat.alphaCutoff = float(getattr(bmat, "alpha_threshold", 0.5))
        elif has_alpha:
            # 'BLEND', 'HASHED', and (4.2+) 'BLENDED'/'DITHERED' all blend
            mat.alphaMode = AM_BLEND
        else:
            mat.alphaMode = AM_OPAQUE
        if render_method is not None and render_method not in ("DITHERED", "BLENDED"):
            warn("material '%s': unknown render method '%s'" % (bmat.name, render_method))

    # ------------------------------------------------------------------
    # geometry
    # ------------------------------------------------------------------
    def convert_geometry(self, eval_obj):
        """converts the evaluated geometry of the given object into a mini
        Object; one mini Mesh per material slot used"""
        try:
            bmesh = eval_obj.to_mesh()
        except RuntimeError:
            return None
        if bmesh is None:
            return None
        try:
            return self.convert_mesh(bmesh, eval_obj)
        finally:
            eval_obj.to_mesh_clear()

    def convert_mesh(self, bmesh, eval_obj):
        bmesh.calc_loop_triangles()
        num_tris = len(bmesh.loop_triangles)
        if num_tris == 0:
            return None

        num_verts = len(bmesh.vertices)
        num_loops = len(bmesh.loops)
        positions = np.empty(num_verts * 3, dtype=np.float32)
        bmesh.vertices.foreach_get("co", positions)
        positions = positions.reshape(-1, 3)

        tri_loops = np.empty(num_tris * 3, dtype=np.int32)
        bmesh.loop_triangles.foreach_get("loops", tri_loops)
        tri_mats = np.empty(num_tris, dtype=np.int32)
        bmesh.loop_triangles.foreach_get("material_index", tri_mats)
        loop_verts = np.empty(num_loops, dtype=np.int32)
        bmesh.loops.foreach_get("vertex_index", loop_verts)

        # per-corner normals - but only if anything is smooth shaded;
        # for all-flat meshes we let the renderer use geometric normals
        smooth = np.zeros(len(bmesh.polygons), dtype=bool)
        if len(bmesh.polygons):
            bmesh.polygons.foreach_get("use_smooth", smooth)
        has_custom = getattr(bmesh, "has_custom_normals", False)
        loop_normals = None
        if smooth.any() or has_custom:
            loop_normals = np.empty(num_loops * 3, dtype=np.float32)
            if hasattr(bmesh, "corner_normals"):  # blender 4.1+
                bmesh.corner_normals.foreach_get("vector", loop_normals)
            else:
                bmesh.calc_normals_split()
                bmesh.loops.foreach_get("normal", loop_normals)
            loop_normals = loop_normals.reshape(-1, 3)

        loop_uvs = None
        uv_layer = bmesh.uv_layers.active
        if uv_layer is not None:
            loop_uvs = np.empty(num_loops * 2, dtype=np.float32)
            uv_layer.data.foreach_get("uv", loop_uvs)
            loop_uvs = loop_uvs.reshape(-1, 2)

        slots = eval_obj.material_slots
        meshes = []
        for mat_index in np.unique(tri_mats):
            corners = tri_loops.reshape(-1, 3)[tri_mats == mat_index].reshape(-1)
            # build one vertex per unique (position, normal, uv) combo
            columns = [loop_verts[corners].astype(np.float64)[:, None]]
            if loop_normals is not None:
                columns.append(loop_normals[corners])
            if loop_uvs is not None:
                columns.append(loop_uvs[corners])
            keys = np.hstack(columns) if len(columns) > 1 else columns[0]
            unique, inverse = np.unique(keys, axis=0, return_inverse=True)
            inverse = inverse.reshape(-1)

            vertices = positions[unique[:, 0].astype(np.int64)]
            col = 1
            normals = texcoords = None
            if loop_normals is not None:
                normals = unique[:, col:col + 3].astype(np.float32)
                col += 3
            if loop_uvs is not None:
                texcoords = unique[:, col:col + 2].astype(np.float32)

            bmat = slots[mat_index].material if mat_index < len(slots) else None
            meshes.append(Mesh(vertices, inverse.astype(np.int32).reshape(-1, 3),
                               self.material(bmat), normals, texcoords))
        return Object(meshes)

    # ------------------------------------------------------------------
    # lights
    # ------------------------------------------------------------------
    def convert_light(self, scene, eval_obj, matrix_world):
        light = eval_obj.data
        m = self.world(matrix_world)
        color = np.array(light.color[:3], dtype=np.float64)
        down = -m[0:3, 2]
        down = down / np.linalg.norm(down)
        if light.type == "SUN":
            # sun 'strength' is irradiance in W/m^2
            scene.dirLights.append({"direction": down,
                                    "radiance": color * light.energy})
        elif light.type == "AREA" and light.shape in ("SQUARE", "RECTANGLE"):
            sx = light.size
            sy = light.size if light.shape == "SQUARE" else light.size_y
            corner = m @ np.array([-0.5 * sx, -0.5 * sy, 0.0, 1.0])
            ex = m[0:3, 0] * sx
            ey = m[0:3, 1] * sy
            area = float(np.linalg.norm(np.cross(ex, ey)))
            if area <= 0.0:
                return
            # blender area lights emit along local -Z; mini derives the
            # emission direction from cross(edge0,edge1), so use (y,x)
            radiance = color * light.energy / (np.pi * area)
            scene.quadLights.append({"corner": corner[0:3], "edge0": ey, "edge1": ex,
                                     "emission": radiance})
        else:
            warn("light '%s': %s lights are not supported, skipping"
                 % (eval_obj.name, light.type.lower()
                    if light.type != "AREA" else light.shape.lower() + " area"))

    def convert_world(self, scene, bscene):
        world = bscene.world
        if world is None or not world.use_nodes or world.node_tree is None:
            return
        out = next((n for n in world.node_tree.nodes
                    if n.type == "OUTPUT_WORLD" and n.is_active_output), None)
        if out is None:
            return
        bg, _ = _linked_node(out.inputs.get("Surface"))
        if bg is None or bg.type != "BACKGROUND":
            return
        env, _ = _linked_node(bg.inputs.get("Color"))
        if env is None or env.type != "TEX_ENVIRONMENT" or env.image is None:
            return
        if env.projection != "EQUIRECTANGULAR":
            warn("only equirectangular environment maps are supported")
            return
        image = env.image
        w, h = image.size
        if w == 0 or h == 0:
            warn("could not load environment map '%s'" % image.name)
            return
        pixels = np.empty(w * h * 4, dtype=np.float32)
        image.pixels.foreach_get(pixels)
        strength = float(bg.inputs["Strength"].default_value)
        pixels = pixels.reshape(h, w, 4) * np.array([strength] * 3 + [1.0], dtype=np.float32)
        info("environment map '%s': %ix%i" % (image.name, w, h))
        scene.envMapLight = (Texture(pixels.astype(np.float32)),
                             Z_UP_TO_Y_UP if self.y_up else np.identity(4))

    # ------------------------------------------------------------------
    # whole scene
    # ------------------------------------------------------------------
    def convert(self, use_render_settings=True):
        bpy = self.bpy
        bscene = bpy.context.scene

        if use_render_settings:
            # evaluate with render-quality subdivision
            for obj in bscene.objects:
                for mod in getattr(obj, "modifiers", []):
                    if mod.type in ("SUBSURF", "MULTIRES") and hasattr(mod, "render_levels"):
                        mod.levels = mod.render_levels
                    if hasattr(mod, "show_render"):
                        mod.show_viewport = mod.show_render
            bpy.context.view_layer.update()

        depsgraph = bpy.context.evaluated_depsgraph_get()
        scene = Scene()
        mesh_types = {"MESH", "CURVE", "SURFACE", "META", "FONT", "CURVES"}
        for dup in depsgraph.object_instances:
            eval_obj = dup.object
            if use_render_settings:
                holder = dup.parent if dup.is_instance and dup.parent else eval_obj
                if holder.original.hide_render or eval_obj.original.hide_render:
                    continue
            if eval_obj.type == "LIGHT":
                if self.use_lights:
                    self.convert_light(scene, eval_obj, dup.matrix_world)
                continue
            if eval_obj.type not in mesh_types:
                continue

            data = eval_obj.data
            mat_key = tuple((s.material.original.as_pointer() if s.material else 0)
                            for s in eval_obj.material_slots)
            key = (data.as_pointer() if data is not None else eval_obj.as_pointer(), mat_key)
            if key not in self.objects:
                self.objects[key] = self.convert_geometry(eval_obj)
            obj = self.objects[key]
            if obj is None:
                continue
            scene.instances.append(Instance(obj, self.world(dup.matrix_world)))

        if self.use_lights:
            self.convert_world(scene, bscene)

        num_objects = sum(1 for o in self.objects.values() if o is not None)
        num_tris = sum(len(m.indices) for o in self.objects.values() if o for m in o.meshes)
        used_textures = {id(t) for m in self.materials.values()
                         for t in m.textures() if t is not None}
        info("converted %i instances of %i unique objects (%i triangles), "
             "%i materials, %i textures, %i quad lights, %i dir lights%s"
             % (len(scene.instances), num_objects, num_tris, len(self.materials),
                len(used_textures),
                len(scene.quadLights), len(scene.dirLights),
                ", env map" if scene.envMapLight else ""))
        return scene


def usage(msg=None):
    if msg:
        print("\n***Error***: %s\n" % msg)
    print(__doc__)
    sys.exit(1 if msg else 0)


def main():
    if "--" in sys.argv:
        # running inside blender: our args come after '--'
        args = sys.argv[sys.argv.index("--") + 1:]
        in_blender = True
    else:
        args = sys.argv[1:]
        in_blender = False

    in_file, out_file = None, None
    y_up, viewport, textures, lights = False, False, True, True
    i = 0
    while i < len(args):
        arg = args[i]
        if arg == "-o":
            i += 1
            if i >= len(args):
                usage("-o needs an argument")
            out_file = args[i]
        elif arg == "--y-up":
            y_up = True
        elif arg == "--viewport":
            viewport = True
        elif arg == "--no-textures":
            textures = False
        elif arg == "--no-lights":
            lights = False
        elif arg in ("-h", "--help"):
            usage()
        elif not arg.startswith("-"):
            in_file = arg
        else:
            usage("unknown argument '%s'" % arg)
        i += 1

    if out_file is None:
        usage("no output file specified")

    import bpy
    if in_file is not None:
        bpy.ops.wm.open_mainfile(filepath=os.path.abspath(in_file))
    elif not in_blender or not bpy.data.filepath:
        usage("no input .blend file specified")

    info("converting '%s'" % bpy.data.filepath)
    converter = BlendConverter(y_up=y_up, use_textures=textures, use_lights=lights)
    scene = converter.convert(use_render_settings=not viewport)
    if not scene.instances:
        print("#blend2mini: ERROR: no geometry found")
        sys.exit(1)
    save_mini(scene, out_file)
    info("saved to '%s'" % out_file)


if __name__ == "__main__":
    main()
