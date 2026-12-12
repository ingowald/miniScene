"""Python bindings for miniScene, a mini scene graph with a binary file format.

    import miniscene

    scene = miniscene.load("model.mini")
    for inst in scene.instances:
        for mesh in inst.object.meshes:
            print(inst.xfm, mesh.vertices.shape, mesh.indices.shape)
"""

from ._core import (
    ANARIMaterial,
    BlenderMaterial,
    Dielectric,
    DirLight,
    DisneyMaterial,
    EnvMapLight,
    Instance,
    Material,
    Matte,
    Mesh,
    Metal,
    MetallicPaint,
    Object,
    Plastic,
    QuadLight,
    Scene,
    SerializedScene,
    Texture,
    ThinGlass,
    Velvet,
    load,
    load_obj,
)

__all__ = [
    "ANARIMaterial",
    "BlenderMaterial",
    "Dielectric",
    "DirLight",
    "DisneyMaterial",
    "EnvMapLight",
    "Instance",
    "Material",
    "Matte",
    "Mesh",
    "Metal",
    "MetallicPaint",
    "Object",
    "Plastic",
    "QuadLight",
    "Scene",
    "SerializedScene",
    "Texture",
    "ThinGlass",
    "Velvet",
    "load",
    "load_obj",
]
