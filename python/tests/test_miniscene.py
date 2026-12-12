# ======================================================================== #
# Copyright 2026-2026 Ingo Wald                                            #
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

import copy
import gc
from collections.abc import MutableSequence

import numpy as np
import pytest

import miniscene as mini

VERTICES = [[0, 0, 0], [1, 0, 0], [0, 1, 0], [0, 0, 1]]
INDICES = [[0, 1, 2], [0, 1, 3]]
MATERIALS = [
    mini.ANARIMaterial, mini.BlenderMaterial, mini.Dielectric, mini.DisneyMaterial,
    mini.Matte, mini.Metal, mini.MetallicPaint, mini.Plastic, mini.ThinGlass, mini.Velvet,
]


def translate(x, y, z):
    m = np.eye(4)
    m[:3, 3] = x, y, z
    return m


def make_mesh(**kwargs):
    return mini.Mesh(VERTICES, INDICES, **kwargs)


# ---------------------------------------------------------------- arrays


def test_arrays():
    mesh = make_mesh()
    assert mesh.vertices.shape == (4, 3) and mesh.vertices.dtype == np.float32
    assert mesh.indices.shape == (2, 3) and mesh.indices.dtype == np.int32
    assert mesh.normals.shape == (0, 3)
    assert mesh.texcoords.shape == (0, 2)
    assert mesh.num_prims == 2
    np.testing.assert_array_equal(mesh.vertices, VERTICES)
    np.testing.assert_array_equal(mesh.indices, INDICES)


def test_arrays_are_writable_views():
    mesh = make_mesh()
    mesh.vertices[0] = 7
    mesh.vertices[:, 1] += 1
    assert mesh.vertices[0].tolist() == [7, 8, 7]
    assert np.shares_memory(mesh.vertices, mesh.vertices)
    view = mesh.vertices
    mesh.vertices *= 2
    assert np.shares_memory(view, mesh.vertices)
    assert view[0].tolist() == [14, 16, 14]


def test_view_outlives_mesh():
    view = make_mesh().vertices
    gc.collect()
    np.testing.assert_array_equal(view, VERTICES)


def test_view_outlives_reassignment():
    mesh = make_mesh()
    old = mesh.vertices
    mesh.vertices = np.ones((100000, 3))
    middle = mesh.vertices
    mesh.vertices = mesh.vertices[:10]  # from a view of itself
    mesh.vertices[:] = 5
    np.testing.assert_array_equal(old, VERTICES)
    assert middle.shape == (100000, 3) and (middle == 1).all()
    del old, middle
    gc.collect()
    assert np.shares_memory(mesh.vertices, mesh.vertices)
    del mesh
    gc.collect()


def test_assigning_other_layouts():
    mesh = make_mesh()
    mesh.vertices = np.asfortranarray(np.arange(12.0).reshape(4, 3))
    np.testing.assert_array_equal(mesh.vertices, np.arange(12).reshape(4, 3))
    mesh.vertices = mesh.vertices[::-1]
    assert mesh.vertices[0].tolist() == [9, 10, 11]
    mesh.normals = mesh.vertices
    assert not np.shares_memory(mesh.normals, mesh.vertices)
    mesh.normals = None
    mesh.indices = []
    assert mesh.normals.shape == mesh.indices.shape == (0, 3)


@pytest.mark.parametrize("name,value,error", [
    ("vertices", np.zeros((4, 4)), ValueError),
    ("vertices", np.zeros(12), ValueError),
    ("vertices", [["a", "b", "c"]], TypeError),
    ("indices", [[0.5, 1, 2]], TypeError),
    ("indices", [[0, 1, -1]], ValueError),
    ("indices", [[0, 1, 2**31]], ValueError),
    ("material", None, TypeError),
])
def test_invalid_mesh_data(name, value, error):
    mesh = make_mesh()
    with pytest.raises(error):
        setattr(mesh, name, value)
    np.testing.assert_array_equal(mesh.vertices, VERTICES)
    np.testing.assert_array_equal(mesh.indices, INDICES)


# ------------------------------------------------------------- transforms


def test_xfm():
    inst = mini.Instance(mini.Object([make_mesh()]), translate(1, 2, 3))
    np.testing.assert_array_equal(inst.xfm, translate(1, 2, 3))
    inst.xfm = np.arange(12).reshape(3, 4)  # 3x4
    np.testing.assert_array_equal(inst.xfm[:3], np.arange(12).reshape(3, 4))
    with pytest.raises(ValueError, match="read-only"):
        inst.xfm[0, 3] = 1
    with pytest.raises(ValueError, match="transposed"):
        inst.xfm = translate(1, 2, 3).T
    with pytest.raises(ValueError):
        inst.xfm = np.eye(3)
    np.testing.assert_array_equal(mini.Instance().xfm, np.eye(4))


def test_bounds():
    # rotation plus translation, to make sure we'd notice a transposed matrix
    xfm = np.array([[0, -1, 0, 10], [1, 0, 0, 20], [0, 0, 1, 30], [0, 0, 0, 1]])
    mesh = make_mesh()
    obj = mini.Object([None, mesh])
    inst = mini.Instance(obj, xfm)
    scene = mini.Scene([inst, None, mini.Instance(mini.Object()), mini.Instance()])
    world = np.array([(xfm @ [*v, 1])[:3] for v in VERTICES])
    expected = [world.min(axis=0), world.max(axis=0)]
    for bounds in mesh.bounds(), obj.bounds():
        np.testing.assert_array_equal(bounds, [[0, 0, 0], [1, 1, 1]])
    for bounds in inst.bounds(), scene.bounds():
        np.testing.assert_array_equal(bounds, expected)
    lower, upper = mini.Scene().bounds()
    assert (lower > upper).all()


# ------------------------------------------------------------------ lists


def test_lists_are_live():
    scene = mini.Scene()
    a, b, c = (mini.Instance(mini.Object()) for _ in range(3))
    assert isinstance(scene.instances, MutableSequence)
    scene.instances.append(a)
    scene.instances += [b, c]
    assert len(scene.instances) == 3
    assert scene.instances[-1] is c and b in scene.instances
    assert scene.instances[::2] == [a, c]
    assert scene.instances.pop(0) is a
    scene.instances.insert(0, None)
    assert list(scene.instances) == [None, b, c]
    scene.instances.remove(b)
    del scene.instances[0]
    assert list(scene.instances) == [c]
    scene.instances[1:] = [a, b]
    scene.instances.reverse()
    assert list(scene.instances) == [b, a, c]
    del scene.instances[:2]
    scene.instances = scene.instances
    assert list(scene.instances) == [c]
    with pytest.raises(IndexError):
        scene.instances[1]
    with pytest.raises((TypeError, RuntimeError)):
        scene.instances.append("not an instance")


def test_modifying_list_while_iterating():
    obj = mini.Object([make_mesh()])
    for i, mesh in enumerate(obj.meshes):
        if i < 1000:
            obj.meshes.append(mesh)
    assert len(obj.meshes) == 1001


def test_list_outlives_scene():
    instances = mini.Scene([mini.Instance(mini.Object())]).instances
    gc.collect()
    assert instances[0].object is not None


def test_identity():
    obj = mini.Object()
    scene = mini.Scene([mini.Instance(obj), mini.Instance(obj)])
    assert {inst.object for inst in scene.instances} == {obj}


# -------------------------------------------------------------- materials


@pytest.mark.parametrize("cls", MATERIALS)
def test_material_roundtrip(cls, tmp_path):
    """every parameter needs to survive save and load, in its right place"""
    mat = cls()
    for i, name in enumerate(cls._fields):
        if name == "alpha_mode":
            value = cls.AlphaMode.MASK
        elif name.endswith("texture"):
            value = mini.Texture(np.full((1, 1), i, dtype=np.float32))
        elif isinstance(getattr(mat, name), np.ndarray):
            value = [i, i + 0.25, i + 0.5]
        else:
            value = i
        setattr(mat, name, value)

    mini.Scene([mini.Instance(mini.Object([make_mesh(material=mat)]))]).save(tmp_path / "x.mini")
    loaded = mini.load(tmp_path / "x.mini").instances[0].object.meshes[0].material
    assert type(loaded) is cls
    for i, name in enumerate(cls._fields):
        value = getattr(loaded, name)
        if name == "alpha_mode":
            assert value == cls.AlphaMode.MASK
        elif name.endswith("texture"):
            assert value.pixels.item() == i
        elif isinstance(value, np.ndarray):
            assert value.tolist() == [i, i + 0.25, i + 0.5]
        else:
            assert value == i


@pytest.mark.parametrize("cls", MATERIALS)
def test_material_defaults_roundtrip(cls, tmp_path):
    mini.Scene([mini.Instance(mini.Object([make_mesh(material=cls())]))]).save(tmp_path / "x.mini")
    loaded = mini.load(tmp_path / "x.mini").instances[0].object.meshes[0].material
    assert repr(loaded) == repr(cls())


def test_material_api():
    mat = mini.DisneyMaterial(base_color=(1, 0.5, 0), roughness=0.25)
    assert repr(mat).startswith(
        "DisneyMaterial(emission=(0, 0, 0), base_color=(1, 0.5, 0), metallic=0, roughness=0.25")
    mat.emission = 2
    assert mat.emission.tolist() == [2, 2, 2]
    other = copy.copy(mat)
    other.roughness = 1
    assert type(other) is mini.DisneyMaterial and mat.roughness == 0.25
    with pytest.raises(ValueError, match="read-only"):
        mat.base_color[0] = 0
    with pytest.raises(TypeError, match="no_such"):
        mini.DisneyMaterial(no_such=1)
    with pytest.raises(AttributeError):
        mat.no_such = 1
    with pytest.raises(ValueError):
        mat.base_color = 1, 2


# --------------------------------------------------------------- textures


@pytest.mark.parametrize("shape,dtype,fmt", [
    ((2, 3, 4), np.uint8, "RGBA_UINT8"),
    ((2, 3, 4), np.float32, "FLOAT4"),
    ((2, 3), np.float32, "FLOAT1"),
])
def test_texture(shape, dtype, fmt):
    pixels = np.arange(np.prod(shape)).reshape(shape).astype(dtype)
    tex = mini.Texture(pixels, filter_mode=mini.Texture.FilterMode.NEAREST)
    assert tex.size == (3, 2) and tex.format.name == fmt
    assert tex.filter_mode == mini.Texture.FilterMode.NEAREST
    assert tex.pixels.dtype == dtype
    np.testing.assert_array_equal(tex.pixels, pixels)
    assert tex.data.tobytes() == pixels.tobytes()
    tex.pixels[0, 0] = 9
    assert np.shares_memory(tex.pixels, tex.data)
    old = tex.pixels
    tex.pixels = np.zeros((50, 50), np.float32)
    assert (old[0, 0] == 9).all()
    with pytest.raises(ValueError):
        tex.pixels = np.zeros((2, 3, 3), np.uint8)
    tex.size = 51, 50
    with pytest.raises(ValueError, match="does not match"):
        tex.pixels


def test_ptex():
    tex = mini.Texture()
    tex.format = mini.Texture.Format.EMBEDDED_PTEX
    tex.data = b"ptex"
    assert tex.data.tobytes() == b"ptex" and tex.size == (0, 0)
    with pytest.raises(ValueError):
        tex.pixels


# --------------------------------------------------------- lights, scenes


def test_lights():
    light = mini.QuadLight(corner=(0, 0, 0), edge0=(2, 0, 0), edge1=(0, 3, 0), emission=5)
    assert light.area == 6 and light.normal.tolist() == [0, 0, 1]
    with pytest.raises(AttributeError):
        light.emission = 1
    with pytest.raises(ValueError, match="degenerate"):
        mini.QuadLight(0, (1, 0, 0), (2, 0, 0), 1)
    with pytest.raises(TypeError):
        mini.EnvMapLight(None)


def test_scene_roundtrip(tmp_path):
    tex = mini.Texture(np.random.default_rng(0).random((4, 8, 4), dtype=np.float32))
    mesh = make_mesh(normals=np.ones((4, 3)), texcoords=np.random.rand(4, 2),
                     material=mini.DisneyMaterial(color_texture=tex, alpha_texture=tex))
    obj = mini.Object([mesh])
    scene = mini.Scene([mini.Instance(obj), None, mini.Instance(obj, translate(1, 2, 3))])
    scene.quad_lights.append(mini.QuadLight(1, (1, 0, 0), (0, 1, 0), 3))
    scene.dir_lights = [mini.DirLight(direction=(0, 0, -1), radiance=(1, 2, 3))]
    scene.env_map_light = mini.EnvMapLight(tex, translate(4, 5, 6))
    path = tmp_path / "scene.mini"
    scene.save(path)

    for loaded in mini.load(path), mini.Scene.load(str(path)):
        a, none, b = loaded.instances
        assert none is None and a.object is b.object
        np.testing.assert_array_equal(b.xfm, translate(1, 2, 3))
        (m,) = a.object.meshes
        for name in "vertices", "indices", "normals", "texcoords":
            np.testing.assert_array_equal(getattr(m, name), getattr(mesh, name))
        assert m.material.color_texture is m.material.alpha_texture
        np.testing.assert_array_equal(m.material.color_texture.pixels, tex.pixels)
        assert loaded.quad_lights[0].emission.tolist() == [3, 3, 3]
        assert loaded.dir_lights[0].radiance.tolist() == [1, 2, 3]
        np.testing.assert_array_equal(loaded.env_map_light.transform, translate(4, 5, 6))
        np.testing.assert_array_equal(loaded.env_map_light.texture.pixels, tex.pixels)
        np.testing.assert_array_equal(loaded.bounds(), scene.bounds())


def test_serialized_scene():
    tex = mini.Texture(np.zeros((1, 1), np.float32))
    mesh = make_mesh(material=mini.DisneyMaterial(color_texture=tex))
    a, b = mini.Object([mesh]), mini.Object([mesh, None])
    scene = mini.Scene([mini.Instance(a), mini.Instance(b, translate(1, 2, 3)), None, mini.Instance(a)])
    s = mini.SerializedScene(scene)
    assert s.objects == [a, b] and s.meshes == [mesh] and s.materials == [mesh.material]
    assert s.textures == [None, tex]
    assert s.instance_object_ids.tolist() == [0, 1, -1, 0]
    assert s.instance_xfms.shape == (4, 4, 4)
    np.testing.assert_array_equal(s.instance_xfms[1], translate(1, 2, 3))
    assert s.get_id(b) == 1 and s.get_id(tex) == 1 and s.get_id(mini.Object()) == -1


def test_io_errors(tmp_path):
    with pytest.raises(FileNotFoundError):
        mini.load(tmp_path / "missing.mini")
    with pytest.raises(FileNotFoundError):
        mini.load_obj(tmp_path / "missing.obj")
    with pytest.raises(FileNotFoundError):
        mini.Scene().save(tmp_path / "missing" / "x.mini")
    (tmp_path / "bad.mini").write_bytes(b"not a mini file")
    with pytest.raises(RuntimeError, match="magic"):
        mini.load(tmp_path / "bad.mini")
    with pytest.raises(ValueError, match="without an object"):
        mini.Scene([mini.Instance()]).save(tmp_path / "x.mini")


def test_load_obj(tmp_path):
    (tmp_path / "x.mtl").write_text("newmtl red\nKd 1 0 0\n")
    (tmp_path / "x.obj").write_text(
        "mtllib x.mtl\nv 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nusemtl red\nf 1 2 3 4\n")
    (mesh,) = mini.load_obj(tmp_path / "x.obj").instances[0].object.meshes
    assert mesh.vertices.shape == (4, 3) and mesh.num_prims == 2
    assert mesh.material.base_color.tolist() == [1, 0, 0]
