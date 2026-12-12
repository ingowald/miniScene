// ======================================================================== //
// Copyright 2026-2026 Ingo Wald                                            //
//                                                                          //
// Licensed under the Apache License, Version 2.0 (the "License");          //
// you may not use this file except in compliance with the License.         //
// You may obtain a copy of the License at                                  //
//                                                                          //
//     http://www.apache.org/licenses/LICENSE-2.0                           //
//                                                                          //
// Unless required by applicable law or agreed to in writing, software      //
// distributed under the License is distributed on an "AS IS" BASIS,        //
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. //
// See the License for the specific language governing permissions and      //
// limitations under the License.                                           //
// ======================================================================== //

/*! python bindings for miniScene. General rules:

    - bulk data (vertices, indices, texels, ...) is exposed as writable
      numpy arrays that directly view the underlying std::vector, no
      copies. Assigning a new array copies that array's content in.

    - small math types (vec3f, affine3f, box3f) get converted to/from
      *read-only* numpy arrays; read-only because they are copies, so
      `mat.base_color[0] = 1` is an error rather than a silent no-op

    - lists of instances, meshes, etc are live, mutable sequences that
      operate directly on the respective std::vector
*/

#include "miniScene/Scene.h"
#include "miniScene/Serialized.h"
#include "importers/importOBJ.h"

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

#include <cstring>
#include <limits>
#include <unordered_map>

namespace py = pybind11;
using namespace pybind11::literals;
using namespace mini;

static_assert(sizeof(vec2f) == 2*sizeof(float),"vec2f must be tightly packed");
static_assert(sizeof(vec3f) == 3*sizeof(float),"vec3f must be tightly packed");
static_assert(sizeof(vec3i) == 3*sizeof(int),  "vec3i must be tightly packed");

namespace {

  // ==================================================================
  // zero-copy numpy views of std::vectors
  // ==================================================================

  /*! what a numpy view of a std::vector holds on to (shared across all
      views of the same vector). Usually this just keeps the owner (and
      thus, the vector) alive; but if the vector gets re-assigned while
      there still are views, then the old storage moves in here, so
      existing views stay valid (they then simply show the old data) */
  struct ViewStorage {
    std::shared_ptr<void> owner;
    std::shared_ptr<void> retired;
    const void           *key;

    /*! all vectors that currently have views; protected by the GIL.
        Intentionally leaked, as views may outlive static destruction */
    static std::unordered_map<const void *,std::weak_ptr<ViewStorage>> &active()
    {
      static auto *map
        = new std::unordered_map<const void *,std::weak_ptr<ViewStorage>>;
      return *map;
    }
    ~ViewStorage() { if (!retired) active().erase(key); }
  };

  template<typename T>
  py::array viewOf(std::shared_ptr<void> owner,
                   std::vector<T> &vec,
                   const py::dtype &dtype,
                   const std::vector<py::ssize_t> &shape)
  {
    if (vec.empty())
      return py::array(dtype,shape);

    std::shared_ptr<ViewStorage> storage;
    auto it = ViewStorage::active().find(&vec);
    if (it != ViewStorage::active().end())
      storage = it->second.lock();
    if (!storage) {
      storage = std::make_shared<ViewStorage>();
      storage->owner = owner;
      storage->key   = &vec;
      ViewStorage::active()[&vec] = storage;
    }
    py::capsule base(new std::shared_ptr<ViewStorage>(storage),
                     [](void *p) { delete (std::shared_ptr<ViewStorage> *)p; });
    return py::array(dtype,shape,vec.data(),base);
  }

  /*! replace vector's content, without invalidating existing views */
  template<typename T>
  void assignVector(std::vector<T> &vec, std::vector<T> &&newContent)
  {
    auto it = ViewStorage::active().find(&vec);
    if (it != ViewStorage::active().end()) {
      std::shared_ptr<ViewStorage> storage = it->second.lock();
      ViewStorage::active().erase(it);
      // note moving a std::vector does not change its data() pointer
      if (storage)
        storage->retired = std::make_shared<std::vector<T>>(std::move(vec));
    }
    vec = std::move(newContent);
  }

  // ==================================================================
  // conversion from anything array-like
  // ==================================================================

  std::string shapeString(const py::array &a)
  { return py::str(a.attr("shape")).cast<std::string>(); }

  py::array asArray(py::handle h, const std::string &name)
  {
    py::array a = py::module_::import("numpy").attr("asarray")(h);
    const char kind = a.dtype().kind();
    if (a.size() && kind != 'f' && kind != 'i' && kind != 'u')
      throw py::type_error(name+": expected numeric data, got dtype "
                           +py::str(a.dtype()).cast<std::string>());
    return a;
  }

  using FloatArray = py::array_t<float,py::array::c_style|py::array::forcecast>;
  using IntArray   = py::array_t<int,  py::array::c_style|py::array::forcecast>;

  FloatArray toScalarArray(const py::array &a, const std::string &, float)
  { return FloatArray(a); }

  IntArray toScalarArray(const py::array &a, const std::string &name, int)
  {
    if (a.dtype().kind() == 'f')
      throw py::type_error(name+": expected integers, got dtype "
                           +py::str(a.dtype()).cast<std::string>());
    if (a.attr("min")().cast<py::int_>() < py::int_(0) ||
        a.attr("max")().cast<py::int_>() > py::int_(std::numeric_limits<int>::max()))
      throw py::value_error(name+": values must be non-negative, and fit into int32");
    return IntArray(a);
  }

  /*! assign (N,dims)-shaped array to a vector of vec_t's; None means 'empty' */
  template<typename Vec>
  void assignFrom(std::vector<Vec> &vec, py::handle h, const std::string &name)
  {
    typedef typename Vec::scalar_t Scalar;
    const int dims = sizeof(Vec)/sizeof(Scalar);

    if (h.is_none()) { assignVector(vec,{}); return; }
    py::array in = asArray(h,name);
    if (in.size() == 0) { assignVector(vec,{}); return; }
    if (in.ndim() != 2 || in.shape(1) != dims)
      throw py::value_error(name+": expected array of shape (N, "
                            +std::to_string(dims)+"), got "+shapeString(in));

    // `mesh.vertices *= 2` assigns our own view back to us - nothing to do
    if (in.data() == (const void*)vec.data()
        && (size_t)in.shape(0) == vec.size()
        && in.dtype().is(py::dtype::of<Scalar>())
        && (in.flags() & py::array::c_style))
      return;
    
    auto a = toScalarArray(in,name,Scalar());
    std::vector<Vec> content(a.shape(0));
    memcpy((void*)content.data(),a.data(),a.nbytes());
    assignVector(vec,std::move(content));
  }

  // ==================================================================
  // small math types
  // ==================================================================

  py::array readOnly(py::array a)
  { a.attr("setflags")("write"_a=false); return a; }

  py::array fromVec3f(const vec3f &v)
  { return readOnly(py::array_t<float>((py::ssize_t)3,&v.x)); }

  /*! accepts anything with 3 elements; or a scalar, for all three */
  vec3f toVec3f(py::handle h, const std::string &name)
  {
    FloatArray a(asArray(h,name));
    if (a.ndim() == 0) return vec3f(*a.data());
    if (a.ndim() != 1 || a.shape(0) != 3)
      throw py::value_error(name+": expected 3 values, got shape "+shapeString(a));
    return vec3f(a.at(0),a.at(1),a.at(2));
  }

  /*! write as row-major 4x4 matrix, for column vectors (ie, `M @ p`) */
  void writeMatrix(float *m, const affine3f &xfm)
  {
    const vec3f cols[4] = { xfm.l.vx, xfm.l.vy, xfm.l.vz, xfm.p };
    for (int c=0;c<4;c++) {
      m[0*4+c] = cols[c].x;
      m[1*4+c] = cols[c].y;
      m[2*4+c] = cols[c].z;
      m[3*4+c] = c == 3 ? 1.f : 0.f;
    }
  }

  py::array fromAffine(const affine3f &xfm)
  {
    py::array_t<float> a({4,4});
    writeMatrix(a.mutable_data(),xfm);
    return readOnly(a);
  }

  /*! accepts 4x4 or 3x4 matrix; or None, for identity */
  affine3f toAffine(py::handle h, const std::string &name)
  {
    if (h.is_none()) return affine3f();
    FloatArray a(asArray(h,name));
    if (a.ndim() != 2 || a.shape(1) != 4 || (a.shape(0) != 3 && a.shape(0) != 4))
      throw py::value_error(name+": expected 4x4 or 3x4 matrix, got shape "
                            +shapeString(a));
    if (a.shape(0) == 4 &&
        !(a.at(3,0) == 0.f && a.at(3,1) == 0.f && a.at(3,2) == 0.f && a.at(3,3) == 1.f))
      throw py::value_error(name+": not an affine transform, last row must be (0,0,0,1)"
                            " (is this matrix transposed?)");
    auto col = [&](int c) { return vec3f(a.at(0,c),a.at(1,c),a.at(2,c)); };
    return affine3f(col(0),col(1),col(2),col(3));
  }

  py::array fromBox(const box3f &box)
  {
    py::array_t<float> a({2,3});
    memcpy(a.mutable_data(0),&box.lower.x,3*sizeof(float));
    memcpy(a.mutable_data(1),&box.upper.x,3*sizeof(float));
    return readOnly(a);
  }

  // ==================================================================
  // bounds. The C++ versions do not allow for null meshes or
  // instances, both of which can legally appear in a scene
  // ==================================================================

  box3f boundsOf(const Object::SP &object)
  {
    box3f bounds;
    if (object)
      for (auto &mesh : object->meshes)
        if (mesh) bounds.extend(mesh->getBounds());
    return bounds;
  }

  box3f boundsOf(const Scene &scene)
  {
    std::map<Object::SP,box3f> objectBounds;
    box3f bounds;
    for (auto &inst : scene.instances) {
      if (!inst) continue;
      auto it = objectBounds.find(inst->object);
      if (it == objectBounds.end())
        it = objectBounds.insert({inst->object,boundsOf(inst->object)}).first;
      if (!it->second.empty())
        bounds.extend(xfmBox(inst->xfm,it->second));
    }
    return bounds;
  }

  // ==================================================================
  // mutable sequences that operate directly on a std::vector
  // ==================================================================

  template<typename T>
  struct ListView {
    std::shared_ptr<void> owner;
    std::vector<T>       *vec;

    size_t index(py::ssize_t i) const
    {
      const py::ssize_t N = (py::ssize_t)vec->size();
      if (i < 0) i += N;
      if (i < 0 || i >= N) throw py::index_error("index out of range");
      return (size_t)i;
    }
  };

  template<typename T>
  std::vector<T> toVector(const py::iterable &items)
  {
    std::vector<T> result;
    for (auto item : items) result.push_back(item.cast<T>());
    return result;
  }

  /*! only binds what is specific to std::vector; the remaining methods
      (pop, remove, index, ...) come from MutableSequence */
  template<typename T>
  void bindListView(py::module_ &m, const char *name)
  {
    typedef ListView<T> View;
    py::class_<View> cls(m,name,"Mutable sequence that directly edits the scene");
    cls
      .def("__len__",[](const View &v) { return v.vec->size(); })
      .def("__getitem__",[](const View &v, py::ssize_t i) -> T
      { return (*v.vec)[v.index(i)]; })
      .def("__getitem__",[](const View &v, const py::slice &slice) {
        py::ssize_t start, stop, step, count;
        if (!slice.compute((py::ssize_t)v.vec->size(),&start,&stop,&step,&count))
          throw py::error_already_set();
        py::list result;
        for (py::ssize_t i=0;i<count;i++)
          result.append((*v.vec)[start+i*step]);
        return result;
      })
      .def("__setitem__",[](View &v, py::ssize_t i, T item)
      { (*v.vec)[v.index(i)] = item; })
      .def("__setitem__",[](View &v, const py::slice &slice, const py::iterable &items) {
        // let python do the (non-trivial) slice assignment semantics
        py::list list = py::cast(*v.vec);
        list[slice] = py::list(items);
        *v.vec = toVector<T>(list);
      })
      .def("__delitem__",[](View &v, py::ssize_t i)
      { v.vec->erase(v.vec->begin()+v.index(i)); })
      .def("__delitem__",[](View &v, const py::slice &slice) {
        py::list list = py::cast(*v.vec);
        if (PyObject_DelItem(list.ptr(),slice.ptr())) throw py::error_already_set();
        *v.vec = toVector<T>(list);
      })
      .def("insert",[](View &v, py::ssize_t i, T item) {
        const py::ssize_t N = (py::ssize_t)v.vec->size();
        if (i < 0) i = std::max(i+N,(py::ssize_t)0);
        v.vec->insert(v.vec->begin()+std::min(i,N),item);
      },"index"_a,"value"_a)
      .def("append",[](View &v, T item) { v.vec->push_back(item); },"value"_a)
      .def("extend",[](View &v, const py::iterable &items) {
        auto add = toVector<T>(items);
        v.vec->insert(v.vec->end(),add.begin(),add.end());
      },"values"_a)
      .def("clear",[](View &v) { v.vec->clear(); })
      .def("__repr__",[](const View &v)
      { return py::repr(py::cast(*v.vec)); });

    py::object abc = py::module_::import("collections.abc").attr("MutableSequence");
    for (auto method : { "__iter__","__reversed__","__contains__","__iadd__",
                         "index","count","pop","remove","reverse" })
      cls.attr(method) = abc.attr(method);
    abc.attr("register")(cls);
  }

  template<typename Class, typename Owner, typename T>
  void defList(Class &cls, const char *name, std::vector<T> Owner::*member, const char *doc)
  {
    cls.def_property
      (name,
       [member](const std::shared_ptr<Owner> &self)
       { return ListView<T>{self,&((*self).*member)}; },
       [member](Owner &self, const py::iterable &items)
       { self.*member = toVector<T>(items); },
       doc);
  }

  template<typename Class, typename Owner, typename Vec>
  void defArray(Class &cls, const char *name, std::vector<Vec> Owner::*member, const char *doc)
  {
    typedef typename Vec::scalar_t Scalar;
    cls.def_property
      (name,
       [member](const std::shared_ptr<Owner> &self) {
         std::vector<Vec> &vec = (*self).*member;
         return viewOf(self,vec,py::dtype::of<Scalar>(),
                       { (py::ssize_t)vec.size(),
                         (py::ssize_t)(sizeof(Vec)/sizeof(Scalar)) });
       },
       [member,name](Owner &self, const py::object &value)
       { assignFrom(self.*member,value,name); },
       doc);
  }

  // ==================================================================
  // materials
  // ==================================================================

  std::string formatValue(const py::handle &value)
  {
    if (py::isinstance<py::array>(value)) {
      std::string s;
      for (auto v : value) s += (s.empty() ? "(" : ", ")+formatValue(v);
      return s+")";
    }
    if (PyNumber_Check(value.ptr()) && !PyLong_Check(value.ptr())
        && py::hasattr(value,"__float__") && !py::hasattr(value,"name"))
      return py::str("{:g}").format(value.cast<float>()).cast<std::string>();
    return py::repr(value).cast<std::string>();
  }

  /*! binds one material type, with properties, keyword constructor, and repr */
  template<typename Mat>
  struct MaterialBinder {
    typedef std::shared_ptr<Mat> SP;

    py::class_<Mat,Material,SP> cls;
    py::list fields;

    MaterialBinder(py::module_ &m, const char *name, const char *doc)
      : cls(m,name,doc)
    {
      cls.def(py::init([](const py::kwargs &values) {
        SP mat = Mat::create();
        py::object self = py::cast(mat);
        py::object fields = py::type::of<Mat>().attr("_fields");
        for (auto it : values) {
          if (!fields.contains(it.first))
            throw py::type_error("unknown material parameter '"
                                 +py::str(it.first).cast<std::string>()+"'");
          py::setattr(self,it.first,it.second);
        }
        return mat;
      }));
    }
    ~MaterialBinder() { cls.attr("_fields") = py::tuple(fields); }

    MaterialBinder &def(const char *name, float Mat::*member)
    { cls.def_readwrite(name,member); fields.append(name); return *this; }

    MaterialBinder &def(const char *name, Texture::SP Mat::*member)
    { cls.def_readwrite(name,member); fields.append(name); return *this; }

    MaterialBinder &def(const char *name, vec3f Mat::*member)
    {
      cls.def_property(name,
                       [member](const Mat &self) { return fromVec3f(self.*member); },
                       [member,name](Mat &self, const py::object &value)
                       { self.*member = toVec3f(value,name); });
      fields.append(name);
      return *this;
    }
  };

  void bindMaterials(py::module_ &m)
  {
    py::class_<Material,Material::SP>
      (m,"Material","Abstract base class for all materials")
      .def("clone",&Material::clone,"Copy of this material (textures are shared)")
      .def("__copy__",&Material::clone)
      .def("__repr__",[](const py::object &self) {
        std::string s;
        for (auto field : self.attr("_fields")) {
          py::object value = self.attr(field);
          if (value.is_none()) continue;
          s += (s.empty() ? "" : ", ")+field.cast<std::string>()
            +"="+formatValue(value);
        }
        return py::type::of(self).attr("__name__").cast<std::string>()+"("+s+")";
      });

    MaterialBinder<DisneyMaterial>(m,"DisneyMaterial","Simple Disney-style material")
      .def("emission",     &DisneyMaterial::emission)
      .def("base_color",   &DisneyMaterial::baseColor)
      .def("metallic",     &DisneyMaterial::metallic)
      .def("roughness",    &DisneyMaterial::roughness)
      .def("transmission", &DisneyMaterial::transmission)
      .def("ior",          &DisneyMaterial::ior)
      .def("color_texture",&DisneyMaterial::colorTexture)
      .def("alpha_texture",&DisneyMaterial::alphaTexture);

    MaterialBinder<BlenderMaterial>(m,"BlenderMaterial","Blender-style principled material")
      .def("base_color",            &BlenderMaterial::baseColor)
      .def("roughness",             &BlenderMaterial::roughness)
      .def("metallic",              &BlenderMaterial::metallic)
      .def("specular",              &BlenderMaterial::specular)
      .def("specular_tint",         &BlenderMaterial::specularTint)
      .def("transmission",          &BlenderMaterial::transmission)
      .def("transmission_roughness",&BlenderMaterial::transmissionRoughness)
      .def("ior",                   &BlenderMaterial::ior)
      .def("alpha",                 &BlenderMaterial::alpha)
      .def("subsurface_radius",     &BlenderMaterial::subsurfaceRadius)
      .def("subsurface_color",      &BlenderMaterial::subsurfaceColor)
      .def("subsurface",            &BlenderMaterial::subsurface)
      .def("anisotropic",           &BlenderMaterial::anisotropic)
      .def("anisotropic_rotation",  &BlenderMaterial::anisotropicRotation)
      .def("sheen",                 &BlenderMaterial::sheen)
      .def("sheen_tint",            &BlenderMaterial::sheenTint)
      .def("clearcoat",             &BlenderMaterial::clearcoat)
      .def("clearcoat_roughness",   &BlenderMaterial::clearcoatRoughness)
      .def("base_color_texture",    &BlenderMaterial::baseColorTexture)
      .def("alpha_texture",         &BlenderMaterial::alphaTexture);

    MaterialBinder<ANARIMaterial> anari(m,"ANARIMaterial","ANARI 'physicallyBased' material");
    py::enum_<ANARIMaterial::AlphaMode>(anari.cls,"AlphaMode")
      .value("BLEND", ANARIMaterial::AM_BLEND)
      .value("MASK",  ANARIMaterial::AM_MASK)
      .value("OPAQUE",ANARIMaterial::AM_OPAQUE);
    anari.cls.def_property
      ("alpha_mode",
       [](const ANARIMaterial &self) { return (ANARIMaterial::AlphaMode)self.alphaMode; },
       [](ANARIMaterial &self, ANARIMaterial::AlphaMode mode) { self.alphaMode = mode; });
    anari.fields.append("alpha_mode");
    anari
      .def("base_color",                   &ANARIMaterial::baseColor)
      .def("base_color_texture",           &ANARIMaterial::baseColor_texture)
      .def("opacity",                      &ANARIMaterial::opacity)
      .def("opacity_texture",              &ANARIMaterial::opacity_texture)
      .def("metallic",                     &ANARIMaterial::metallic)
      .def("metallic_texture",             &ANARIMaterial::metallic_texture)
      .def("roughness",                    &ANARIMaterial::roughness)
      .def("roughness_texture",            &ANARIMaterial::roughness_texture)
      .def("normal_texture",               &ANARIMaterial::normal_texture)
      .def("emissive",                     &ANARIMaterial::emissive)
      .def("emissive_texture",             &ANARIMaterial::emissive_texture)
      .def("occlusion_texture",            &ANARIMaterial::occlusion_texture)
      .def("alpha_cutoff",                 &ANARIMaterial::alphaCutoff)
      .def("specular",                     &ANARIMaterial::specular)
      .def("specular_texture",             &ANARIMaterial::specular_texture)
      .def("specular_color",               &ANARIMaterial::specularColor)
      .def("specular_color_texture",       &ANARIMaterial::specularColor_texture)
      .def("clearcoat",                    &ANARIMaterial::clearcoat)
      .def("clearcoat_texture",            &ANARIMaterial::clearcoat_texture)
      .def("clearcoat_roughness",          &ANARIMaterial::clearcoatRoughness)
      .def("clearcoat_roughness_texture",  &ANARIMaterial::clearcoatRoughness_texture)
      .def("clearcoat_normal_texture",     &ANARIMaterial::clearcoatNormal_texture)
      .def("transmission",                 &ANARIMaterial::transmission)
      .def("transmission_texture",         &ANARIMaterial::transmission_texture)
      .def("ior",                          &ANARIMaterial::ior)
      .def("ior_texture",                  &ANARIMaterial::ior_texture)
      .def("thickness",                    &ANARIMaterial::thickness)
      .def("thickness_texture",            &ANARIMaterial::thickness_texture)
      .def("attenuation_distance",         &ANARIMaterial::attenuationDistance)
      .def("attenuation_color",            &ANARIMaterial::attenuationColor)
      .def("attenuation_color_texture",    &ANARIMaterial::attenuationColor_texture)
      .def("sheen_color",                  &ANARIMaterial::sheenColor)
      .def("sheen_color_texture",          &ANARIMaterial::sheenColor_texture)
      .def("sheen_roughness",              &ANARIMaterial::sheenRoughness)
      .def("sheen_roughness_texture",      &ANARIMaterial::sheenRoughness_texture)
      .def("iridescence",                  &ANARIMaterial::iridescence)
      .def("iridescence_texture",          &ANARIMaterial::iridescence_texture)
      .def("iridescence_ior",              &ANARIMaterial::iridescenceIor)
      .def("iridescence_ior_texture",      &ANARIMaterial::iridescenceIor_texture)
      .def("iridescence_thickness",        &ANARIMaterial::iridescenceThickness)
      .def("iridescence_thickness_texture",&ANARIMaterial::iridescenceThickness_texture);

    MaterialBinder<Plastic>(m,"Plastic","Embree-style plastic")
      .def("ks",           &Plastic::Ks)
      .def("eta",          &Plastic::eta)
      .def("pigment_color",&Plastic::pigmentColor)
      .def("roughness",    &Plastic::roughness);

    MaterialBinder<Metal>(m,"Metal","Embree-style metal")
      .def("eta",      &Metal::eta)
      .def("k",        &Metal::k)
      .def("roughness",&Metal::roughness);

    MaterialBinder<Velvet>(m,"Velvet","Embree-style velvet")
      .def("reflectance",                &Velvet::reflectance)
      .def("horizon_scattering_color",   &Velvet::horizonScatteringColor)
      .def("horizon_scattering_fall_off",&Velvet::horizonScatteringFallOff)
      .def("back_scattering",            &Velvet::backScattering);

    MaterialBinder<Dielectric>(m,"Dielectric","Embree-style dielectric")
      .def("eta_inside",  &Dielectric::etaInside)
      .def("eta_outside", &Dielectric::etaOutside)
      .def("transmission",&Dielectric::transmission);

    MaterialBinder<ThinGlass>(m,"ThinGlass","Embree-style thin glass")
      .def("eta",         &ThinGlass::eta)
      .def("thickness",   &ThinGlass::thickness)
      .def("transmission",&ThinGlass::transmission);

    MaterialBinder<MetallicPaint>(m,"MetallicPaint","Embree-style metallic paint")
      .def("eta",           &MetallicPaint::eta)
      .def("glitter_color", &MetallicPaint::glitterColor)
      .def("glitter_spread",&MetallicPaint::glitterSpread)
      .def("shade_color",   &MetallicPaint::shadeColor);

    MaterialBinder<Matte>(m,"Matte","Embree-style matte (diffuse) material")
      .def("reflectance",&Matte::reflectance);
  }

  // ==================================================================
  // textures
  // ==================================================================

  py::array getPixels(const Texture::SP &self)
  {
    const py::ssize_t w = self->size.x, h = self->size.y;
    std::vector<py::ssize_t> shape;
    py::dtype dtype = py::dtype::of<float>();
    switch (self->format) {
    case Texture::FLOAT4:     shape = { h,w,4 }; break;
    case Texture::FLOAT1:     shape = { h,w };   break;
    case Texture::RGBA_UINT8: shape = { h,w,4 }; dtype = py::dtype::of<uint8_t>(); break;
    default:
      throw py::value_error("texture format has no pixels; use `data` for raw content");
    }
    size_t numBytes = dtype.itemsize();
    for (auto dim : shape) numBytes *= (size_t)dim;
    if (w < 0 || h < 0 || numBytes != self->data.size())
      throw py::value_error("texture `data` does not match its `size` and `format`");
    return viewOf(self,self->data,dtype,shape);
  }

  void setPixels(Texture &self, const py::object &value)
  {
    py::array a = asArray(value,"pixels");
    const bool isByte = a.dtype().kind() == 'u' && a.itemsize() == 1;
    Texture::Format format;
    if (a.ndim() == 3 && a.shape(2) == 4 && isByte)
      format = Texture::RGBA_UINT8;
    else if (a.ndim() == 3 && a.shape(2) == 4 && a.dtype().kind() == 'f')
      format = Texture::FLOAT4;
    else if (a.ndim() == 2 && a.dtype().kind() == 'f')
      format = Texture::FLOAT1;
    else
      throw py::value_error("pixels: expected uint8 (H, W, 4), float (H, W, 4),"
                            " or float (H, W) array; got "
                            +py::str(a.dtype()).cast<std::string>()
                            +" "+shapeString(a));
    if (a.shape(0) > std::numeric_limits<int>::max() ||
        a.shape(1) > std::numeric_limits<int>::max())
      throw py::value_error("pixels: image too large");
    if (isByte)
      a = py::array_t<uint8_t,py::array::c_style|py::array::forcecast>(a);
    else
      a = FloatArray(a);
    const uint8_t *bytes = (const uint8_t *)a.data();
    assignVector(self.data,std::vector<uint8_t>(bytes,bytes+a.nbytes()));
    self.size   = vec2i((int)a.shape(1),(int)a.shape(0));
    self.format = format;
  }

  void setData(Texture &self, const py::object &value)
  {
    // accept bytes as well as arrays
    py::array_t<uint8_t,py::array::c_style> a;
    if (PyObject_CheckBuffer(value.ptr()))
      a = py::module_::import("numpy").attr("frombuffer")
        (py::module_::import("numpy").attr("ascontiguousarray")(value)
         .attr("tobytes")(),"dtype"_a="uint8");
    else
      throw py::type_error("data: expected bytes or array");
    assignVector(self.data,std::vector<uint8_t>(a.data(),a.data()+a.size()));
  }

  void bindTexture(py::module_ &m)
  {
    py::class_<Texture,Texture::SP>
      cls(m,"Texture","Image texture; or raw data, for embedded ptex");
    py::enum_<Texture::Format>(cls,"Format")
      .value("UNDEFINED",    Texture::UNDEFINED)
      .value("EMBEDDED_PTEX",Texture::EMBEDDED_PTEX)
      .value("FLOAT4",       Texture::FLOAT4)
      .value("FLOAT1",       Texture::FLOAT1)
      .value("RGBA_UINT8",   Texture::RGBA_UINT8);
    py::enum_<Texture::FilterMode>(cls,"FilterMode")
      .value("BILINEAR",Texture::FILTER_BILINEAR)
      .value("NEAREST", Texture::FILTER_NEAREST);
    cls
      .def(py::init([](const py::object &pixels, Texture::FilterMode filterMode) {
        Texture::SP tex = Texture::create();
        if (!pixels.is_none()) setPixels(*tex,pixels);
        tex->filterMode = filterMode;
        return tex;
      }),"pixels"_a=py::none(),py::kw_only(),
           "filter_mode"_a=Texture::FILTER_BILINEAR)
      .def_property("pixels",&getPixels,&setPixels,
                    "Texels, as (height, width, 4) or (height, width) array that views the"
                    " texture's data. Assigning also sets size and format.")
      .def_property("data",[](const Texture::SP &self) {
        return viewOf(self,self->data,py::dtype::of<uint8_t>(),
                      { (py::ssize_t)self->data.size() });
      },&setData,"Raw bytes, as 1D uint8 array that views the texture's data")
      .def_property("size",[](const Texture &self)
      { return std::make_pair(self.size.x,self.size.y); },
        [](Texture &self, std::pair<int,int> size)
        { self.size = vec2i(size.first,size.second); },
        "(width, height), in pixels; (0, 0) for embedded ptex")
      .def_readwrite("format",     &Texture::format)
      .def_readwrite("filter_mode",&Texture::filterMode)
      .def("__repr__",[](const Texture &self) {
        return "Texture("+std::to_string(self.size.x)+"x"+std::to_string(self.size.y)+", "
          +py::str(py::cast(self.format).attr("name")).cast<std::string>()+")";
      });
  }

  // ==================================================================
  // geometry
  // ==================================================================

  void bindGeometry(py::module_ &m)
  {
    py::class_<Mesh,Mesh::SP> mesh(m,"Mesh","Triangle mesh with a material");
    mesh
      .def(py::init([](const py::object &vertices, const py::object &indices,
                       const py::object &normals, const py::object &texcoords,
                       const Material::SP &material) {
        Mesh::SP mesh = Mesh::create(material);
        assignFrom(mesh->vertices, vertices, "vertices");
        assignFrom(mesh->indices,  indices,  "indices");
        assignFrom(mesh->normals,  normals,  "normals");
        assignFrom(mesh->texcoords,texcoords,"texcoords");
        return mesh;
      }),"vertices"_a=py::none(),"indices"_a=py::none(),
           "normals"_a=py::none(),"texcoords"_a=py::none(),"material"_a=py::none())
      .def_property("material",[](const Mesh &self) { return self.material; },
                    py::cpp_function([](Mesh &self, const Material::SP &material)
                    { self.material = material; },
                      py::is_method(mesh),py::arg("material").none(false)),
                    "Material of this mesh; never None")
      .def_property_readonly("num_prims",&Mesh::getNumPrims,"Number of triangles")
      .def("bounds",[](const Mesh &self) { return fromBox(self.getBounds()); },
           "Bounding box, as [lower, upper]")
      .def("__repr__",[](const Mesh &self) {
        return "Mesh("+std::to_string(self.vertices.size())+" vertices, "
          +std::to_string(self.indices.size())+" triangles)";
      });
    defArray(mesh,"vertices", &Mesh::vertices, "(N, 3) float32 array of vertex positions");
    defArray(mesh,"indices",  &Mesh::indices,  "(N, 3) int32 array of triangle vertex indices");
    defArray(mesh,"normals",  &Mesh::normals,
             "(N, 3) float32 array of normals; either empty, one per vertex, or three"
             " per triangle ('face varying')");
    defArray(mesh,"texcoords",&Mesh::texcoords,
             "(N, 2) float32 array of texture coordinates; either empty, one per vertex,"
             " or three per triangle ('face varying')");
    bindListView<Mesh::SP>(m,"MeshList");

    py::class_<Object,Object::SP>
      object(m,"Object","Group of meshes that can get instantiated");
    object
      .def(py::init([](const py::iterable &meshes)
      { return Object::create(toVector<Mesh::SP>(meshes)); }),
           "meshes"_a=py::tuple())
      .def("bounds",[](const Object::SP &self) { return fromBox(boundsOf(self)); },
           "Object-space bounding box, as [lower, upper]")
      .def("__repr__",[](const Object &self)
      { return "Object("+std::to_string(self.meshes.size())+" meshes)"; });
    defList(object,"meshes",&Object::meshes,"All meshes; some may be None");

    py::class_<Instance,Instance::SP>(m,"Instance","Object with an affine transform")
      .def(py::init([](const Object::SP &object, const py::object &xfm)
      { return Instance::create(object,toAffine(xfm,"xfm")); }),
           "object"_a=py::none(),"xfm"_a=py::none())
      .def_readwrite("object",&Instance::object)
      .def_property("xfm",[](const Instance &self) { return fromAffine(self.xfm); },
                    [](Instance &self, const py::object &xfm)
                    { self.xfm = toAffine(xfm,"xfm"); },
                    "Object-to-world transform, as 4x4 matrix M with p_world = M @ p."
                    " Returns a read-only copy; assign a 4x4 or 3x4 matrix to change it.")
      .def("bounds",[](const Instance &self) {
        const box3f box = boundsOf(self.object);
        return fromBox(box.empty() ? box : xfmBox(self.xfm,box));
      },"World-space bounding box, as [lower, upper]")
      .def("__repr__",[](const Instance &self)
      { return "Instance("+py::repr(py::cast(self.object)).cast<std::string>()+")"; });
    bindListView<Instance::SP>(m,"InstanceList");
  }

  // ==================================================================
  // lights
  // ==================================================================

  void bindLights(py::module_ &m)
  {
    auto quadVec = [](vec3f QuadLight::*member)
    { return [member](const QuadLight &self) { return fromVec3f(self.*member); }; };
    py::class_<QuadLight>
      (m,"QuadLight","Quad area light. Immutable: to change a light, replace it in the list")
      .def(py::init([](const py::object &corner, const py::object &edge0,
                       const py::object &edge1, const py::object &emission,
                       const py::object &normal, const py::object &area) {
        QuadLight l;
        l.corner   = toVec3f(corner,  "corner");
        l.edge0    = toVec3f(edge0,   "edge0");
        l.edge1    = toVec3f(edge1,   "edge1");
        l.emission = toVec3f(emission,"emission");
        const vec3f n = cross(l.edge0,l.edge1);
        const float len = sqrtf(dot(n,n));
        if (normal.is_none() && !(len > 0.f))
          throw py::value_error("degenerate quad light: edge0 and edge1 are parallel");
        l.normal = normal.is_none() ? n*(1.f/len) : toVec3f(normal,"normal");
        l.area   = area.is_none()   ? len         : area.cast<float>();
        return l;
      }),"corner"_a,"edge0"_a,"edge1"_a,"emission"_a,
           "normal"_a=py::none(),"area"_a=py::none(),
           "normal and area default to what edge0 and edge1 imply")
      .def_property_readonly("corner",  quadVec(&QuadLight::corner))
      .def_property_readonly("edge0",   quadVec(&QuadLight::edge0))
      .def_property_readonly("edge1",   quadVec(&QuadLight::edge1))
      .def_property_readonly("emission",quadVec(&QuadLight::emission))
      .def_property_readonly("normal",  quadVec(&QuadLight::normal))
      .def_readonly("area",&QuadLight::area)
      .def("__repr__",[](const QuadLight &self) {
        return "QuadLight(corner="+formatValue(fromVec3f(self.corner))
          +", edge0="   +formatValue(fromVec3f(self.edge0))
          +", edge1="   +formatValue(fromVec3f(self.edge1))
          +", emission="+formatValue(fromVec3f(self.emission))+")";
      });
    bindListView<QuadLight>(m,"QuadLightList");

    py::class_<DirLight>
      (m,"DirLight","Directional light shining *into* given direction. Immutable: to change"
       " a light, replace it in the list")
      .def(py::init([](const py::object &direction, const py::object &radiance) {
        DirLight l;
        l.direction = toVec3f(direction,"direction");
        l.radiance  = toVec3f(radiance, "radiance");
        return l;
      }),"direction"_a,"radiance"_a)
      .def_property_readonly("direction",[](const DirLight &l) { return fromVec3f(l.direction); })
      .def_property_readonly("radiance", [](const DirLight &l) { return fromVec3f(l.radiance); })
      .def("__repr__",[](const DirLight &self) {
        return "DirLight(direction="+formatValue(fromVec3f(self.direction))
          +", radiance="+formatValue(fromVec3f(self.radiance))+")";
      });
    bindListView<DirLight>(m,"DirLightList");

    py::class_<EnvMapLight,EnvMapLight::SP>
      env(m,"EnvMapLight","Environment light, given by a texture");
    env
      .def(py::init([](const Texture::SP &texture, const py::object &transform) {
        EnvMapLight::SP light = EnvMapLight::create();
        light->texture   = texture;
        light->transform = toAffine(transform,"transform");
        return light;
      }),py::arg("texture").none(false),"transform"_a=py::none())
      .def_property("texture",[](const EnvMapLight &self) { return self.texture; },
                    py::cpp_function([](EnvMapLight &self, const Texture::SP &texture)
                    { self.texture = texture; },
                      py::is_method(env),py::arg("texture").none(false)))
      .def_property("transform",
                    [](const EnvMapLight &self) { return fromAffine(self.transform); },
                    [](EnvMapLight &self, const py::object &xfm)
                    { self.transform = toAffine(xfm,"transform"); },
                    "4x4 matrix; returns a read-only copy")
      .def("__repr__",[](const EnvMapLight &self)
      { return "EnvMapLight("+py::repr(py::cast(self.texture)).cast<std::string>()+")"; });
  }

  // ==================================================================
  // scene
  // ==================================================================

  /*! convert str or path-like to a file name, making sure that we can
      open this file - which gives proper python exceptions
      (FileNotFoundError etc) if not. */
  std::string checkedPath(const py::object &path, const char *mode)
  {
    py::module_::import("io").attr("open")(path,mode).attr("close")();
    return py::module_::import("os").attr("fsencode")(path).cast<std::string>();
  }

  Scene::SP loadScene(const py::object &path)
  {
    const std::string fileName = checkedPath(path,"rb");
    py::gil_scoped_release noGIL;
    return Scene::load(fileName);
  }

  Scene::SP loadObjFile(const py::object &path)
  {
    const std::string fileName = checkedPath(path,"rb");
    py::gil_scoped_release noGIL;
    return loadOBJ(fileName);
  }

  void saveScene(Scene &self, const py::object &path)
  {
    // the file format cannot represent this, and would not load again
    for (auto &inst : self.instances)
      if (inst && !inst->object)
        throw py::value_error("cannot save scene: it has an instance without an object");
    self.save(checkedPath(path,"ab"));
  }

  void bindScene(py::module_ &m)
  {
    py::class_<Scene,Scene::SP>
      scene(m,"Scene","A complete scene: instances of objects, plus light sources");
    scene
      .def(py::init([](const py::iterable &instances)
      { return Scene::create(toVector<Instance::SP>(instances)); }),
           "instances"_a=py::tuple())
      .def_static("load",&loadScene,"path"_a,"Load a .mini file")
      .def("save",&saveScene,"path"_a,"Save to a .mini file")
      .def_readwrite("env_map_light",&Scene::envMapLight,"EnvMapLight, or None")
      .def("bounds",[](const Scene &self) { return fromBox(boundsOf(self)); },
           "World-space bounding box, as [lower, upper]. Conservative (it transforms objects'"
           " boxes, not their vertices); and not cached, so can be costly.")
      .def("__repr__",[](const Scene &self) {
        return "Scene("+std::to_string(self.instances.size())+" instances, "
          +std::to_string(self.quadLights.size())+" quad lights, "
          +std::to_string(self.dirLights.size())+" dir lights, "
          +(self.envMapLight ? "with" : "no")+" env map)";
      });
    defList(scene,"instances",  &Scene::instances, "All instances; some may be None");
    defList(scene,"quad_lights",&Scene::quadLights,"All QuadLights");
    defList(scene,"dir_lights", &Scene::dirLights, "All DirLights");

    m.def("load",&loadScene,"path"_a,"Load a .mini file; same as Scene.load()");
    m.def("load_obj",&loadObjFile,"path"_a,
          "Import a wavefront .obj file (including materials and textures)");

    struct PySerializedScene : public SerializedScene {
      PySerializedScene(const Scene::SP &scene)
        : SerializedScene(scene.get()), instances(scene->instances) {}
      std::vector<Instance::SP> instances;
    };
    py::class_<PySerializedScene>
      (m,"SerializedScene",
       "Snapshot of all *unique* objects, meshes, etc in a scene, with linear integer IDs")
      .def(py::init<const Scene::SP &>(),py::arg("scene").none(false))
      .def_property_readonly("objects",  [](const PySerializedScene &s) { return s.objects.list; })
      .def_property_readonly("meshes",   [](const PySerializedScene &s) { return s.meshes.list; })
      .def_property_readonly("materials",[](const PySerializedScene &s) { return s.materials.list; })
      .def_property_readonly("textures", [](const PySerializedScene &s) { return s.textures.list; },
                             "All material textures; entry 0 is always None")
      .def_property_readonly("instance_xfms",[](const PySerializedScene &s) {
        py::array_t<float> a({(py::ssize_t)s.instances.size(),(py::ssize_t)4,(py::ssize_t)4});
        float *out = a.mutable_data();
        for (auto &inst : s.instances) {
          writeMatrix(out,inst ? inst->xfm : affine3f());
          out += 16;
        }
        return a;
      },"(N, 4, 4) array with the transforms of all instances")
      .def_property_readonly("instance_object_ids",[](PySerializedScene &s) {
        py::array_t<int> a((py::ssize_t)s.instances.size());
        int *out = a.mutable_data();
        for (auto &inst : s.instances)
          *out++ = inst && inst->object ? s.getID(inst->object) : -1;
        return a;
      },"(N,) array with each instance's index into `objects`; -1 if it has none")
      .def("get_id",[](PySerializedScene &s, const Object::SP &o)   { return s.getID(o); },
           py::arg("item").none(false),"ID of given object, mesh, etc; -1 if not in this scene")
      .def("get_id",[](PySerializedScene &s, const Mesh::SP &o)     { return s.getID(o); },
           py::arg("item").none(false))
      .def("get_id",[](PySerializedScene &s, const Material::SP &o) { return s.getID(o); },
           py::arg("item").none(false))
      .def("get_id",[](PySerializedScene &s, const Texture::SP &o)  { return s.getID(o); },
           py::arg("item").none(false));
  }

} // ::<anonymous>

PYBIND11_MODULE(_core, m)
{
  m.doc() = "miniScene python bindings";
  bindTexture(m);
  bindMaterials(m);
  bindGeometry(m);
  bindLights(m);
  bindScene(m);
}
